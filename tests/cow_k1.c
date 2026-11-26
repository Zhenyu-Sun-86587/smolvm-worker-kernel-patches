// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <linux/capability.h>
#include <limits.h>
#include <linux/io_uring.h>
#include <linux/kernel-page-flags.h>
#include <linux/magic.h>
#include <linux/mempolicy.h>
#include <linux/smolvm_cow.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cow_abi.h"

#define PAGE_BYTES 4096UL
#define NORMAL_BYTES (4 * PAGE_BYTES)
#define HUGE_BYTES (2UL << 20)
#define MTHP_BYTES (64UL << 10)
#define SIGNAL_BYTES (64UL << 20)
#define SIGNAL_ATTEMPTS 4U
#define PTE_MIN_GROWTH_KIB 24UL
#define WAIT_MS 5000
#define KSFT_SKIP 4
#define MAX_FAULT_POINTS 16U
#define PAGEOUT_ATTEMPTS 32U
#define SHARED_RECLAIM_ATTEMPTS 4U
#define PAGEMAP_SWAP_SLOT_MASK ((UINT64_C(1) << 55) - 1)
#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

static const uintptr_t ranges[] = { UINT64_C(0x4000000000), UINT64_C(0x4000400000) };
static const unsigned char source_bytes[] = { 0x29, 0x54, 0x83, 0xd1 };

_Static_assert(sizeof(struct smolvm_cow_import_args_v1) == 56, "IMPORT layout changed");
_Static_assert(sizeof(struct smolvm_cow_query_v1) == 48, "QUERY layout changed");

static long cow_nr;
static const char *self;
static unsigned int result_no;
static unsigned int failed;

enum command {
	ALLOW_SIBLING = 1,
	UNDUMPABLE,
	DROP_CREDENTIALS,
	PREPARE_SOURCE,
	PREPARE_PLACEHOLDER,
	PREPARE_SHARED,
	PREPARE_ZERO,
	PREPARE_THP,
	PREPARE_MTHP,
	READ_BYTE,
	WRITE_BYTE,
	PROTECT_READ,
	PROTECT_READ_WRITE,
	IMPORT,
	IMPORT_REVERSE,
	IMPORT_SHORT,
	IMPORT_FLAGS,
	IMPORT_RESERVED,
	IMPORT_BAD_POINTER,
	IMPORT_FAULT,
	CHECK_EMPTY,
	CHECK_PLACEHOLDER,
	CHECK_READ_ONLY,
	PIN_OWN_PAGE,
	UNPIN_OWN_PAGE,
	CHECK_SHARING,
	UNMAP,
	EXIT,
	CHECK_PAGE_STATE,
	PAGEOUT_PAGE,
	QUERY_PAGE_NODE,
	MOVE_PAGE,
};

/* Top two bits of the /proc/PID/pagemap entry. */
enum page_state {
	PAGE_ABSENT = 0,
	PAGE_SWAPPED = 1,
	PAGE_PRESENT = 2,
};

enum range_profile {
	NORMAL_RANGE,
	THP_RANGE,
	SIGNAL_RANGE,
	MTHP_RANGE,
};

struct request {
	enum command cmd;
	unsigned int range;
	unsigned int page;
	int value;
	enum range_profile profile;
};

struct reply {
	int error;
	unsigned int value;
};

struct peer {
	pid_t pid;
	int socket;
	int pidfd;
};

static bool discover(void)
{
	return cow_abi_discover(&cow_nr);
}

static void result(const char *name, int error, const char *skip)
{
	printf("%s %u - %s", error ? "not ok" : "ok", ++result_no, name);
	if (skip)
		printf(" # SKIP %s", skip);
	else if (error)
		printf(" # %s", strerror(error));
	putchar('\n');
	failed += error != 0;
}

static int check_query_length(size_t length, int expected)
{
	struct {
		struct smolvm_cow_query_v1 query;
		unsigned char extra;
	} buffer, original;
	long status;
	int error;

	memset(&original, 0xa5, sizeof(original));
	memcpy(&buffer, &original, sizeof(buffer));
	status = syscall(cow_nr, SMOLVM_COW_OP_QUERY, &buffer, length);
	error = status < 0 ? errno : 0;
	printf("# QUERY size=%zu returned %ld, kernel result %ld, expected %d\n",
	       length, status, status < 0 ? -(long)error : status, -expected);
	if (memcmp(&buffer, &original, sizeof(buffer))) {
		puts("# QUERY modified the output buffer on error");
		return EPROTO;
	}
	return status == -1 && error == expected ? 0 : EPROTO;
}

static int send_request(int socket, struct request request, int descriptor)
{
	struct iovec iov = { &request, sizeof(request) };
	union {
		struct cmsghdr align;
		char data[CMSG_SPACE(sizeof(int))];
	} control = { 0 };
	struct msghdr message = { .msg_iov = &iov, .msg_iovlen = 1 };

	if (descriptor >= 0) {
		struct cmsghdr *header;

		message.msg_control = control.data;
		message.msg_controllen = sizeof(control.data);
		header = CMSG_FIRSTHDR(&message);
		header->cmsg_level = SOL_SOCKET;
		header->cmsg_type = SCM_RIGHTS;
		header->cmsg_len = CMSG_LEN(sizeof(descriptor));
		memcpy(CMSG_DATA(header), &descriptor, sizeof(descriptor));
	}
	if (sendmsg(socket, &message, MSG_NOSIGNAL) != sizeof(request))
		return errno ? errno : EPROTO;
	return 0;
}

static int receive_request(int socket, struct request *request, int *descriptor)
{
	struct iovec iov = { request, sizeof(*request) };
	union {
		struct cmsghdr align;
		char data[CMSG_SPACE(sizeof(int))];
	} control = { 0 };
	struct msghdr message = {
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = control.data, .msg_controllen = sizeof(control.data),
	};
	struct cmsghdr *header;
	ssize_t n = recvmsg(socket, &message, MSG_CMSG_CLOEXEC);

	*descriptor = -1;
	if (n == 0)
		return EPIPE;
	if (n != sizeof(*request) || message.msg_flags & (MSG_TRUNC | MSG_CTRUNC))
		return EPROTO;
	header = CMSG_FIRSTHDR(&message);
	if (header) {
		if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS ||
		    header->cmsg_len != CMSG_LEN(sizeof(*descriptor)))
			return EPROTO;
		memcpy(descriptor, CMSG_DATA(header), sizeof(*descriptor));
	}
	return 0;
}

static int wait_reply(struct peer *peer, struct reply *reply)
{
	struct pollfd poller = { .fd = peer->socket, .events = POLLIN };
	int ready = poll(&poller, 1, WAIT_MS);

	if (ready <= 0)
		return ready == 0 ? ETIMEDOUT : errno;
	if (recv(peer->socket, reply, sizeof(*reply), MSG_DONTWAIT) != sizeof(*reply))
		return EPROTO;
	return 0;
}

static int wait_child(struct peer *peer)
{
	int status;
	unsigned int attempt;

	if (peer->pid < 1)
		return 0;
	for (attempt = 0; attempt < WAIT_MS / 10; ++attempt) {
		pid_t done = waitpid(peer->pid, &status, WNOHANG);

		if (done == peer->pid) {
			if (WIFSTOPPED(status)) {
				if (ptrace(PTRACE_CONT, peer->pid, NULL, NULL) < 0 && errno != ESRCH)
					return errno;
				continue;
			}
			peer->pid = -1;
			return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : ECHILD;
		}
		if (done < 0 && errno != EINTR)
			return errno;
		usleep(10000);
	}
	return ETIMEDOUT;
}

static int spawn(struct peer *peer)
{
	pid_t parent = getpid();
	int pair[2];
	char fd_arg[16];

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair))
		return errno;
	peer->pid = fork();
	if (peer->pid < 0) {
		int error = errno;

		close(pair[0]);
		close(pair[1]);
		return error;
	}
	if (!peer->pid) {
		close(pair[0]);
		if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0UL, 0UL, 0UL) ||
		    getppid() != parent || fcntl(pair[1], F_SETFD, 0))
			_exit(126);
		snprintf(fd_arg, sizeof(fd_arg), "%d", pair[1]);
		execlp(self, self, "--internal-peer", fd_arg, (char *)NULL);
		_exit(127);
	}
	close(pair[1]);
	peer->socket = pair[0];
#ifdef SYS_pidfd_open
	peer->pidfd = (int)syscall(SYS_pidfd_open, peer->pid, 0U);
	if (peer->pidfd < 0)
		return errno;
#else
	return ENOSYS;
#endif
	struct reply online;
	int error = wait_reply(peer, &online);

	return error ?: online.error ?: (online.value == (unsigned int)peer->pid ? 0 : EPROTO);
}

static int dispose(struct peer *peer, bool graceful)
{
	int error = 0;

	if (peer->pid >= 1 && peer->socket >= 0 && graceful) {
		error = send_request(peer->socket, (struct request){ .cmd = EXIT }, -1);
		if (!error)
			error = wait_child(peer);
	}
	if (peer->socket >= 0) {
		close(peer->socket);
		peer->socket = -1;
	}
	if (peer->pid >= 1) {
		kill(peer->pid, SIGKILL);
		if (wait_child(peer) == ETIMEDOUT) {
			fprintf(stderr, "# Child %ld is still in the kernel after SIGKILL\n", (long)peer->pid);
			error = ETIMEDOUT;
		}
	}
	if (peer->pidfd >= 0) {
		close(peer->pidfd);
		peer->pidfd = -1;
	}
	return error;
}

static int call(struct peer *peer, struct request request, int fd, struct reply *reply)
{
	int error = send_request(peer->socket, request, fd);

	return error ?: wait_reply(peer, reply);
}

static int expect(struct peer *peer, struct request request, int fd, int expected,
		  const char *where)
{
	struct reply reply;
	int error = call(peer, request, fd, &reply);

	if (error)
		return error;
	if (reply.error != expected) {
		fprintf(stderr, "# %s returned %d, expected %d\n", where, -reply.error, -expected);
		return EPROTO;
	}
	if (expected)
		printf("# %s pid=%ld hva=%#" PRIxPTR " returned %d (%s)\n",
		       where, (long)peer->pid, ranges[request.range], -reply.error, strerror(reply.error));
	return 0;
}

static int action(struct peer *peer, enum command cmd, unsigned int range, enum range_profile profile)
{
	return expect(peer, (struct request){ .cmd = cmd, .range = range, .profile = profile },
		      -1, 0, "prepare/read/write");
}

static int import_from(struct peer *to, struct peer *from, enum command cmd,
		       unsigned int range, int expected)
{
	return expect(to, (struct request){ .cmd = cmd, .range = range },
		      from->pidfd, expected, "IMPORT");
}

static int read_byte(struct peer *peer, unsigned int range, unsigned int page,
		     unsigned char expected)
{
	struct reply reply;
	int error = call(peer, (struct request){ .cmd = READ_BYTE, .range = range, .page = page },
			 -1, &reply);

	if (error || reply.error)
		return error ?: reply.error;
	if (reply.value == expected) {
		printf("# pid=%ld read hva=%#" PRIxPTR " value=0x%02x\n",
		       (long)peer->pid, ranges[range] + page * PAGE_BYTES, reply.value);
		return 0;
	}
	fprintf(stderr, "# pid=%ld hva=%#" PRIxPTR " read 0x%02x, expected 0x%02x\n",
		(long)peer->pid, ranges[range] + page * PAGE_BYTES, reply.value, expected);
	return EPROTO;
}

static int write_byte(struct peer *peer, unsigned int range, unsigned int page, unsigned char value)
{
	int error = expect(peer, (struct request){ .cmd = WRITE_BYTE, .range = range, .page = page,
						  .value = value }, -1, 0, "write");

	if (!error)
		printf("# pid=%ld wrote hva=%#" PRIxPTR " value=0x%02x\n",
		       (long)peer->pid, ranges[range] + page * PAGE_BYTES, value);
	return error;
}

static int source_and_destination(struct peer peers[2])
{
	return action(&peers[0], PREPARE_SOURCE, 0, 0) ?:
	       action(&peers[1], PREPARE_PLACEHOLDER, 0, 0);
}

static int allow_sibling(struct peer *peer, pid_t pid)
{
	struct reply reply;
	int error = call(peer, (struct request){ .cmd = ALLOW_SIBLING, .value = pid }, -1, &reply);

	/* PR_SET_PTRACER is absent with CONFIG_SECURITY_YAMA=n. */
	return error ?: (reply.error == EINVAL ? 0 : reply.error);
}

static int setup(struct peer peers[2], bool allow)
{
	int error = spawn(&peers[0]) ?: spawn(&peers[1]);

	if (!error && allow)
		error = allow_sibling(&peers[0], peers[1].pid) ?:
			allow_sibling(&peers[1], peers[0].pid);
	return error;
}

static int check_initial_sharing(struct peer peers[2])
{
	struct request request = { .cmd = CHECK_SHARING };
	struct reply donor, target;
	int error = call(&peers[0], request, -1, &donor) ?:
		    call(&peers[1], request, -1, &target);

	if (error)
		return error;
	if (donor.error == ENOENT && target.error == ENOENT)
		return -KSFT_SKIP;
	if (donor.error || target.error)
		return donor.error ?: target.error;
	printf("# C01 smaps shared clean + dirty donor_kib=%u target_kib=%u expected_kib=%lu\n",
	       donor.value, target.value, NORMAL_BYTES / 1024);
	return donor.value == NORMAL_BYTES / 1024 && target.value == NORMAL_BYTES / 1024 ? 0 : EPROTO;
}

static int isolation(struct peer peers[2])
{
	int error = source_and_destination(peers) ?: import_from(&peers[1], &peers[0], IMPORT, 0, 0);

	if (error) {
		result("C01 initial donor and target share all data pages", 0, "IMPORT did not complete");
		return error;
	}
	printf("# C01 donor exec pid=%ld target exec pid=%ld same hva=%#" PRIxPTR " bytes=%lu\n",
	       (long)peers[0].pid, (long)peers[1].pid, ranges[0], NORMAL_BYTES);
	error = check_initial_sharing(peers);
	result("C01 initial donor and target share all data pages", error == -KSFT_SKIP ? 0 : error,
	       error == -KSFT_SKIP ? "proc smaps unavailable" : NULL);
	return read_byte(&peers[1], 0, 0, source_bytes[0]) ?:
	       read_byte(&peers[1], 0, 1, source_bytes[1]) ?:
	       write_byte(&peers[0], 0, 0, 0x41) ?: read_byte(&peers[1], 0, 0, source_bytes[0]) ?:
	       write_byte(&peers[1], 0, 1, 0x42) ?: read_byte(&peers[0], 0, 1, source_bytes[1]) ?:
	       write_byte(&peers[1], 0, 0, 0x43) ?: read_byte(&peers[0], 0, 0, 0x41) ?:
	       write_byte(&peers[0], 0, 1, 0x44) ?: read_byte(&peers[1], 0, 1, 0x42);
}

static int cold_after_exit(struct peer peers[2])
{
	int error = source_and_destination(peers) ?: import_from(&peers[1], &peers[0], IMPORT, 0, 0);

	if (error)
		return error;
	error = action(&peers[0], UNMAP, 0, 0) ?:
		send_request(peers[0].socket, (struct request){ .cmd = EXIT }, -1) ?:
		wait_child(&peers[0]);
	return error ?: read_byte(&peers[1], 0, 3, source_bytes[3]) ?:
	       write_byte(&peers[1], 0, 3, 0xa7) ?: read_byte(&peers[1], 0, 3, 0xa7) ?:
	       action(&peers[1], PREPARE_PLACEHOLDER, 1, 0) ?:
	       import_from(&peers[1], &peers[0], IMPORT, 1, ESRCH) ?:
	       action(&peers[1], CHECK_EMPTY, 1, 0);
}

static int address_checks(struct peer peers[2])
{
	return action(&peers[0], PREPARE_SOURCE, 0, 0) ?:
	       action(&peers[1], PREPARE_SOURCE, 0, 0) ?:
	       write_byte(&peers[1], 0, 0, 0x51) ?:
	       import_from(&peers[1], &peers[0], IMPORT, 0, EEXIST) ?:
	       read_byte(&peers[1], 0, 0, 0x51) ?:
	       read_byte(&peers[0], 0, 0, source_bytes[0]) ?:
	       action(&peers[1], PREPARE_PLACEHOLDER, 0, 0) ?:
	       import_from(&peers[1], &peers[1], IMPORT, 0, EINVAL) ?:
	       import_from(&peers[1], &peers[0], IMPORT_SHORT, 0, EINVAL) ?:
	       import_from(&peers[1], &peers[0], IMPORT_FLAGS, 0, EINVAL) ?:
	       import_from(&peers[1], &peers[0], IMPORT_BAD_POINTER, 0, EFAULT) ?:
	       action(&peers[1], CHECK_EMPTY, 0, 0) ?:
	       import_from(&peers[1], &peers[0], IMPORT, 0, 0) ?:
	       read_byte(&peers[1], 0, 0, source_bytes[0]);
}

static int reserved_checks(struct peer peers[2])
{
	struct smolvm_cow_import_args_v1 args;
	struct peer *donor = &peers[0], *target = &peers[1];
	unsigned int i;
	int error = source_and_destination(peers);

	for (i = 0; !error && i < ARRAY_SIZE(args.reserved); ++i) {
		error = expect(target, (struct request){ .cmd = IMPORT_RESERVED, .page = i },
			       donor->pidfd, EINVAL, "IMPORT with a nonzero reserved field") ?:
			action(target, CHECK_PLACEHOLDER, 0, NORMAL_RANGE);
		if (!error)
			printf("# IMPORT reserved[%u] returned EINVAL and left the placeholder empty\n", i);
	}
	if (!error)
		error = import_from(target, donor, IMPORT, 0, 0);
	for (i = 0; !error && i < ARRAY_SIZE(source_bytes); ++i)
		error = read_byte(donor, 0, i, source_bytes[i]) ?: read_byte(target, 0, i, source_bytes[i]);
	return error;
}

static int read_only_donor(struct peer peers[2])
{
	struct peer *donor = &peers[0], *target = &peers[1];
	int error = source_and_destination(peers) ?:
		    action(donor, PROTECT_READ, 0, NORMAL_RANGE) ?:
		    import_from(target, donor, IMPORT, 0, 0);

	if (error)
		return error;
	error = action(target, CHECK_READ_ONLY, 0, NORMAL_RANGE) ?:
		read_byte(target, 0, 0, source_bytes[0]);
	if (error)
		return error;
	printf("# C06 donor pid=%ld and target pid=%ld at hva=%#" PRIxPTR
	       ", target was r--p and a store raised SIGSEGV/SEGV_ACCERR\n",
	       (long)donor->pid, (long)target->pid, ranges[0]);
	return action(target, PROTECT_READ_WRITE, 0, NORMAL_RANGE) ?:
	       write_byte(target, 0, 0, 0x92) ?: read_byte(target, 0, 0, 0x92) ?:
	       read_byte(donor, 0, 0, source_bytes[0]);
}

static int permission_check(struct peer peers[2])
{
	return source_and_destination(peers) ?: action(&peers[0], UNDUMPABLE, 0, 0) ?:
	       action(&peers[1], DROP_CREDENTIALS, 0, 0) ?:
	       import_from(&peers[1], &peers[0], IMPORT, 0, EACCES) ?:
	       action(&peers[1], CHECK_EMPTY, 0, 0) ?:
	       read_byte(&peers[0], 0, 0, source_bytes[0]);
}

static int reciprocal(struct peer peers[2])
{
	const uint64_t release = 2;
	struct reply replies[2];
	unsigned int side;
	int gate, error;

	gate = eventfd(0, EFD_SEMAPHORE | EFD_CLOEXEC);
	if (gate < 0)
		return errno;
	error = action(&peers[0], PREPARE_SOURCE, 0, 0) ?:
		action(&peers[1], PREPARE_SOURCE, 1, 0) ?:
		action(&peers[0], PREPARE_PLACEHOLDER, 1, 0) ?:
		action(&peers[1], PREPARE_PLACEHOLDER, 0, 0);
	for (side = 0; !error && side < 2; ++side) {
		struct peer *to = &peers[side];
		struct peer *from = &peers[1 - side];

		error = send_request(to->socket, (struct request){ .cmd = ALLOW_SIBLING,
				     .value = from->pid }, from->pidfd) ?:
			wait_reply(to, &replies[side]) ?: replies[side].error;
		if (!error)
			error = call(to, (struct request){ .cmd = IMPORT_REVERSE, .range = 1 - side },
				     gate, &replies[side]) ?: replies[side].error;
	}
	if (!error && write(gate, &release, sizeof(release)) != sizeof(release))
		error = errno ?: EIO;
	close(gate);
	for (side = 0; !error && side < 2; ++side)
		error = wait_reply(&peers[side], &replies[side]) ?: replies[side].error ?:
			read_byte(&peers[side], 1 - side, 2, source_bytes[2]);
	return error;
}

static int pin_failure(struct peer peers[2])
{
	struct reply reply;
	int error = source_and_destination(peers);

	if (!error)
		error = call(&peers[0], (struct request){ .cmd = PIN_OWN_PAGE, .page = 3 }, -1, &reply);
	if (error)
		return error;
	if (reply.error == ENOSYS || reply.error == EOPNOTSUPP || reply.error == EPERM ||
	    reply.error == EACCES || reply.error == ENOMEM || reply.error == EAGAIN) {
		fprintf(stderr, "# io_uring buffer pin unavailable: %s\n", strerror(reply.error));
		return -KSFT_SKIP;
	}
	return reply.error ?: import_from(&peers[1], &peers[0], IMPORT, 0, EBUSY) ?:
	       action(&peers[1], CHECK_PLACEHOLDER, 0, 0) ?:
	       read_byte(&peers[0], 0, 0, source_bytes[0]) ?:
	       read_byte(&peers[0], 0, 3, source_bytes[3]) ?:
	       action(&peers[0], UNPIN_OWN_PAGE, 0, 0) ?:
	       import_from(&peers[1], &peers[0], IMPORT, 0, 0) ?:
	       read_byte(&peers[1], 0, 3, source_bytes[3]);
}

static int allocation_failure(struct peer peers[2])
{
	struct reply reply;
	unsigned int nth;
	int error = action(&peers[0], PREPARE_SOURCE, 0, 0);

	for (nth = 1; !error && nth <= MAX_FAULT_POINTS; ++nth) {
		error = action(&peers[1], PREPARE_PLACEHOLDER, 0, 0) ?:
			call(&peers[1], (struct request){ .cmd = IMPORT_FAULT, .value = (int)nth },
			     peers[0].pidfd, &reply);
		if (error)
			break;
		if (reply.value == UINT_MAX) {
			if (reply.error == ENOENT || reply.error == EACCES || reply.error == EPERM ||
			    reply.error == EOPNOTSUPP || reply.error == EROFS)
				return -KSFT_SKIP;
			return reply.error ?: EPROTO;
		}
		if (reply.error == ENOMEM && reply.value == 0) {
			printf("# IMPORT returned %d (ENOMEM) at scoped fail-nth %u\n", -reply.error, nth);
			return read_byte(&peers[0], 0, 0, source_bytes[0]) ?:
			       read_byte(&peers[0], 0, 3, source_bytes[3]) ?:
			       action(&peers[1], CHECK_PLACEHOLDER, 0, 0) ?:
			       import_from(&peers[1], &peers[0], IMPORT, 0, 0) ?:
			       read_byte(&peers[1], 0, 0, source_bytes[0]) ?:
			       read_byte(&peers[1], 0, 3, source_bytes[3]);
		}
		if (reply.error && !(reply.error == EFAULT && reply.value == 0))
			return reply.error;
		if (reply.value > 0)
			break;
	}
	return error ?: -KSFT_SKIP;
}

static int read_vmpte(int fd, unsigned long *kib)
{
	char buffer[4096], *line;
	ssize_t length = pread(fd, buffer, sizeof(buffer) - 1, 0);

	if (length < 1)
		return length < 0 ? errno : ENODATA;
	buffer[length] = '\0';
	line = strstr(buffer, "\nVmPTE:");
	return line && sscanf(line + 1, "VmPTE: %lu kB", kib) == 1 ? 0 : ENODATA;
}

static unsigned long elapsed_ms(const struct timespec *from, const struct timespec *to)
{
	return (unsigned long)((to->tv_sec - from->tv_sec) * 1000 +
			       (to->tv_nsec - from->tv_nsec) / 1000000);
}

static int trace_interrupted_exit(struct peer *peer, bool *proof)
{
	struct user_regs_struct regs;
	unsigned int attempt;

	*proof = false;
	for (attempt = 0; attempt < WAIT_MS / 10; ++attempt) {
		int status;
		pid_t done = waitpid(peer->pid, &status, WNOHANG | __WALL);

		if (done == peer->pid) {
			if (WIFSTOPPED(status)) {
				/*
				 * At the exit stop the untouched x86_64 registers
				 * distinguish cancellation of IMPORT from a kill
				 * after userspace has resumed or IMPORT succeeded.
				 */
				if ((status >> 16) == PTRACE_EVENT_EXIT &&
				    ptrace(PTRACE_GETREGS, peer->pid, NULL, &regs) == 0) {
					*proof = regs.orig_rax == (unsigned long long)cow_nr &&
						 (long long)regs.rax == -EINTR;
					if (*proof)
						printf("# PTRACE_EVENT_EXIT pid=%ld IMPORT syscall nr=%llu returned %lld (-EINTR)\n",
						       (long)peer->pid, regs.orig_rax, (long long)regs.rax);
				}
				if (ptrace(PTRACE_CONT, peer->pid, NULL, NULL) < 0 && errno != ESRCH)
					return errno;
			} else {
				peer->pid = -1;
				return WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL ? 0 : ECHILD;
			}
		} else if (done < 0 && errno != EINTR) {
			return errno;
		}
		usleep(10000);
	}
	return ETIMEDOUT;
}

/* An already finished IMPORT never qualifies, even if a later SIGKILL reaps it. */
static int try_interrupt(struct peer *target, struct peer *source, bool *killed, bool *proof)
{
	struct request start = { .cmd = IMPORT_REVERSE, .profile = SIGNAL_RANGE };
	struct timespec begin, now;
	struct reply reply;
	const uint64_t token = 1;
	unsigned long baseline, current;
	char status_path[64];
	int error, status_fd, gate;

	*killed = false;
	*proof = false;
	snprintf(status_path, sizeof(status_path), "/proc/%ld/status", (long)target->pid);
	status_fd = open(status_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (status_fd < 0)
		return errno;
	gate = eventfd(0, EFD_SEMAPHORE | EFD_CLOEXEC);
	if (gate < 0) {
		error = errno;
		goto close_status;
	}
	error = action(target, PREPARE_PLACEHOLDER, 0, SIGNAL_RANGE) ?:
		expect(target, (struct request){ .cmd = ALLOW_SIBLING, .value = source->pid },
		       source->pidfd, 0, "authorize signal-case peer") ?:
		call(target, start, gate, &reply) ?: reply.error ?:
		read_vmpte(status_fd, &baseline);
	if (error)
		goto close_gate;
	if (write(gate, &token, sizeof(token)) != sizeof(token) ||
	    clock_gettime(CLOCK_MONOTONIC, &begin)) {
		error = errno ?: EIO;
		goto close_gate;
	}

	do {
		struct pollfd ready = { .fd = target->socket, .events = POLLIN };
		int events = poll(&ready, 1, 0);

		if (events < 0) {
			error = errno;
			break;
		}
		if (events) {
			error = wait_reply(target, &reply) ?: reply.error;
			break;
		}
		error = read_vmpte(status_fd, &current);
		if (error)
			break;
		/* This extent has no other operation that can install its PTEs. */
		if (current >= baseline + PTE_MIN_GROWTH_KIB) {
#ifdef SYS_pidfd_send_signal
			if (syscall(SYS_pidfd_send_signal, target->pidfd, SIGKILL, NULL, 0U) < 0)
				error = errno;
			else {
				*killed = true;
				error = trace_interrupted_exit(target, proof);
				if (!error && *proof)
					printf("# interrupted IMPORT after VmPTE grew by %lu kB\n", current - baseline);
			}
#else
			error = EOPNOTSUPP;
#endif
			break;
		}
		if (clock_gettime(CLOCK_MONOTONIC, &now)) {
			error = errno;
			break;
		}
		if (elapsed_ms(&begin, &now) >= WAIT_MS) {
			error = ETIMEDOUT;
			break;
		}
	} while (true);
close_gate:
	close(gate);
close_status:
	close(status_fd);
	return error;
}

static int signal_during_import(struct peer peers[2])
{
	struct peer *source = &peers[0], *target = &peers[1];
	const unsigned int middle = SIGNAL_BYTES / PAGE_BYTES / 2 + 1;
	const unsigned int last = SIGNAL_BYTES / PAGE_BYTES - 1;
	bool attached = false, proof = false;
	unsigned int attempt;
	int error = action(source, PREPARE_SOURCE, 0, SIGNAL_RANGE);

	for (attempt = 0; !error && attempt < SIGNAL_ATTEMPTS; ++attempt) {
		bool killed;

		if (!attached) {
			if (ptrace(PTRACE_SEIZE, target->pid, NULL,
				   (void *)(uintptr_t)(PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL)) < 0)
				return errno == EPERM || errno == EINVAL || errno == ENOSYS ? -KSFT_SKIP : errno;
			attached = true;
		}
		error = try_interrupt(target, source, &killed, &proof);
		if (error)
			break;
		if (killed) {
			error = dispose(target, false) ?: spawn(target) ?: allow_sibling(source, target->pid);
			attached = false;
		}
		if (proof)
			break;
	}
	if (error == ENODATA || error == EOPNOTSUPP)
		return -KSFT_SKIP;
	if (error || !proof)
		return error ?: -KSFT_SKIP;

	return read_byte(source, 0, 0, source_bytes[0]) ?:
	       read_byte(source, 0, middle, source_bytes[middle % sizeof(source_bytes)]) ?:
	       read_byte(source, 0, last, source_bytes[last % sizeof(source_bytes)]) ?:
	       write_byte(source, 0, 0, 0xb3) ?:
	       action(target, PREPARE_PLACEHOLDER, 0, SIGNAL_RANGE) ?:
	       expect(target, (struct request){ .cmd = IMPORT, .profile = SIGNAL_RANGE },
		      source->pidfd, 0, "IMPORT into fresh destination") ?:
	       read_byte(target, 0, 0, 0xb3) ?:
	       read_byte(target, 0, last, source_bytes[last % sizeof(source_bytes)]) ?:
	       write_byte(target, 0, 1, 0xb4) ?: read_byte(source, 0, 1, source_bytes[1]);
}

static int shared_mapping(struct peer peers[2])
{
	return action(&peers[0], PREPARE_SHARED, 0, 0) ?:
	       action(&peers[1], PREPARE_PLACEHOLDER, 0, 0) ?:
	       import_from(&peers[1], &peers[0], IMPORT, 0, EOPNOTSUPP) ?:
	       action(&peers[1], CHECK_EMPTY, 0, 0) ?:
	       read_byte(&peers[0], 0, 2, source_bytes[2]);
}

static int thp_rejection(struct peer peers[2])
{
	struct reply reply;
	int error = call(&peers[0], (struct request){ .cmd = PREPARE_THP }, -1, &reply);

	if (error)
		return error;
	if (reply.error == EINVAL || reply.error == EOPNOTSUPP || reply.error == ENOSYS ||
	    reply.error == EAGAIN || reply.error == ENOMEM)
		return -KSFT_SKIP;
	if (reply.error)
		return reply.error;
	return action(&peers[1], PREPARE_PLACEHOLDER, 0, 1) ?:
	       expect(&peers[1], (struct request){ .cmd = IMPORT, .profile = THP_RANGE },
		      peers[0].pidfd, EOPNOTSUPP, "IMPORT of hugepage") ?:
	       action(&peers[1], CHECK_EMPTY, 0, 1) ?:
	       read_byte(&peers[0], 0, 2, source_bytes[2]);
}

static int mthp_rejection(struct peer peers[2])
{
	struct peer *source = &peers[0], *target = &peers[1];
	const unsigned int last = MTHP_BYTES / PAGE_BYTES - 1;
	const unsigned char expected = source_bytes[last % ARRAY_SIZE(source_bytes)];
	struct request request = { .cmd = IMPORT, .profile = MTHP_RANGE };

	return action(source, PREPARE_MTHP, 0, MTHP_RANGE) ?:
	       action(target, PREPARE_PLACEHOLDER, 0, MTHP_RANGE) ?:
	       expect(target, request, source->pidfd, EOPNOTSUPP, "IMPORT of PTE-mapped mTHP") ?:
	       action(target, CHECK_PLACEHOLDER, 0, MTHP_RANGE) ?:
	       read_byte(source, 0, last, expected) ?:
	       action(source, PREPARE_SOURCE, 0, MTHP_RANGE) ?:
	       expect(target, request, source->pidfd, 0, "retry with base pages") ?:
	       read_byte(target, 0, last, expected) ?: write_byte(target, 0, last, 0x5e) ?:
	       read_byte(source, 0, last, expected);
}

static int zero_and_hole(struct peer peers[2])
{
	return action(&peers[0], PREPARE_ZERO, 0, 0) ?:
	       action(&peers[1], PREPARE_PLACEHOLDER, 0, 0) ?:
	       import_from(&peers[1], &peers[0], IMPORT, 0, 0) ?:
	       read_byte(&peers[1], 0, 0, source_bytes[0]) ?:
	       read_byte(&peers[1], 0, 2, 0) ?: read_byte(&peers[1], 0, 3, 0) ?:
	       write_byte(&peers[1], 0, 2, 0xb1) ?: read_byte(&peers[0], 0, 2, 0) ?:
	       write_byte(&peers[0], 0, 3, 0xb2) ?: read_byte(&peers[1], 0, 3, 0);
}

static int lineage(struct peer peers[2])
{
	int error = action(&peers[0], PREPARE_SOURCE, 0, 0);
	unsigned int round;

	for (round = 0; !error && round < 8; ++round) {
		struct peer *from = &peers[round % 2];
		struct peer *to = &peers[(round + 1) % 2];
		unsigned char latest = round == 0 ? source_bytes[0] : 0x61 + round - 1;

		error = action(to, PREPARE_PLACEHOLDER, 0, 0) ?:
			import_from(to, from, IMPORT, 0, 0) ?:
			read_byte(to, 0, 0, latest) ?:
			write_byte(to, 0, 0, 0x61 + round) ?:
			read_byte(from, 0, 0, latest);
	}
	return error;
}

static int check_page_state(struct peer *peer, unsigned int page, enum page_state expected)
{
	struct reply reply;
	int error = call(peer, (struct request){ .cmd = CHECK_PAGE_STATE, .page = page }, -1, &reply);

	if (error || reply.error)
		return error ?: reply.error;
	printf("# pid=%ld page=%u pagemap present=%d swapped=%d, expected present=%d swapped=%d\n",
	       (long)peer->pid, page, !!(reply.value & PAGE_PRESENT), !!(reply.value & PAGE_SWAPPED),
	       !!(expected & PAGE_PRESENT), !!(expected & PAGE_SWAPPED));
	return reply.value == expected ? 0 : EPROTO;
}

static int pageout(struct peer *peer, unsigned int page)
{
	return expect(peer, (struct request){ .cmd = PAGEOUT_PAGE, .page = page },
		      -1, 0, "MADV_PAGEOUT followed by pagemap and smaps verification");
}

static int isolation_on_page(struct peer peers[2], unsigned int page)
{
	return read_byte(&peers[0], 0, page, source_bytes[page]) ?:
	       read_byte(&peers[1], 0, page, source_bytes[page]) ?:
	       write_byte(&peers[1], 0, page, 0xb1) ?:
	       read_byte(&peers[0], 0, page, source_bytes[page]) ?:
	       write_byte(&peers[0], 0, page, 0xa1) ?:
	       read_byte(&peers[1], 0, page, 0xb1);
}

static int swap_rejection(struct peer peers[2])
{
	const unsigned int last = NORMAL_BYTES / PAGE_BYTES - 1;
	unsigned int page;
	int error = source_and_destination(peers) ?:
		    check_page_state(&peers[0], last, PAGE_PRESENT) ?: pageout(&peers[0], last) ?:
		    check_page_state(&peers[0], 0, PAGE_PRESENT) ?:
		    import_from(&peers[1], &peers[0], IMPORT, 0, EOPNOTSUPP) ?:
		    action(&peers[1], CHECK_PLACEHOLDER, 0, NORMAL_RANGE) ?:
		    check_page_state(&peers[0], last, PAGE_SWAPPED);

	for (page = 0; !error && page <= last; ++page)
		error = check_page_state(&peers[1], page, PAGE_ABSENT) ?:
			read_byte(&peers[0], 0, page, source_bytes[page]);
	return error ?: check_page_state(&peers[0], last, PAGE_PRESENT) ?:
	       import_from(&peers[1], &peers[0], IMPORT, 0, 0) ?: isolation_on_page(peers, last);
}

static int reclaim_after_import(struct peer peers[2])
{
	const unsigned int page = 1;
	int error = source_and_destination(peers) ?:
		    import_from(&peers[1], &peers[0], IMPORT, 0, 0) ?: isolation_on_page(peers, page);

	/* MADV_PAGEOUT leaves multiply mapped folios alone. Reclaim both CoW copies. */
	error = error ?: pageout(&peers[0], page) ?: pageout(&peers[1], page) ?:
		check_page_state(&peers[0], page, PAGE_SWAPPED) ?:
		check_page_state(&peers[1], page, PAGE_SWAPPED) ?:
		read_byte(&peers[0], 0, page, 0xa1) ?: read_byte(&peers[1], 0, page, 0xb1);
	return error ?: check_page_state(&peers[0], page, PAGE_PRESENT) ?:
	       check_page_state(&peers[1], page, PAGE_PRESENT) ?:
	       write_byte(&peers[1], 0, page, 0xc1) ?: read_byte(&peers[0], 0, page, 0xa1) ?:
	       write_byte(&peers[0], 0, page, 0xd1) ?: read_byte(&peers[1], 0, page, 0xc1);
}

static int query_page_node(struct peer *peer, unsigned int page, unsigned int *node)
{
	struct reply reply;
	int error = call(peer, (struct request){ .cmd = QUERY_PAGE_NODE, .page = page }, -1, &reply);

	if (error || reply.error)
		return error ?: reply.error;
	*node = reply.value;
	printf("# pid=%ld page=%u actual NUMA node=%u\n", (long)peer->pid, page, *node);
	return 0;
}

static int migration_after_import(struct peer peers[2])
{
	const unsigned int page = 2;
	unsigned int source_node, target_node, destination;
	int error = source_and_destination(peers) ?:
		    import_from(&peers[1], &peers[0], IMPORT, 0, 0) ?: check_initial_sharing(peers) ?:
		    query_page_node(&peers[0], page, &source_node) ?:
		    query_page_node(&peers[1], page, &target_node);

	if (error)
		return error == -KSFT_SKIP ? ENOENT : error;
	if (source_node != target_node || source_node > 1)
		return EPROTO;
	destination = 1 - source_node;
	error = expect(&peers[0], (struct request){ .cmd = MOVE_PAGE, .page = page, .value = destination },
		       -1, 0, "move_pages of an imported CoW folio") ?:
		query_page_node(&peers[0], page, &source_node) ?:
		query_page_node(&peers[1], page, &target_node);
	if (error)
		return error;
	if (source_node != destination || target_node != destination)
		return EPROTO;
	puts("# C06 sampled NUMA nodes before and after move_pages; transient migration-entry rejection was untested");
	error = check_initial_sharing(peers);
	return error == -KSFT_SKIP ? ENOENT : error ?: isolation_on_page(peers, page);
}

static int inspect_smaps(uintptr_t address, size_t length, const char *first,
			 const char *second, unsigned int *amount)
{
	FILE *maps = fopen("/proc/self/smaps", "re");
	char line[320], field[32];
	unsigned int value;
	bool in_range = false;
	int error = ENODATA;

	if (!maps)
		return errno;
	*amount = 0;
	while (fgets(line, sizeof(line), maps)) {
		unsigned long start, stop;

		if (sscanf(line, "%lx-%lx", &start, &stop) == 2) {
			if (in_range)
				break;
			in_range = start == address && stop == address + length;
			continue;
		}
		if (!in_range || sscanf(line, "%31[^:]: %u kB", field, &value) != 2)
			continue;
		if (first && !strcmp(field, first)) {
			*amount += value;
			first = NULL;
		} else if (second && !strcmp(field, second)) {
			*amount += value;
			second = NULL;
		}
		if (!first && !second) {
			error = 0;
			break;
		}
	}
	if (ferror(maps))
		error = errno ?: EIO;
	fclose(maps);
	return error;
}

static int read_pagemap_entry(int pagemap, uintptr_t address, uint64_t *entry)
{
	off_t offset = address / PAGE_BYTES * sizeof(*entry);
	ssize_t size = pread(pagemap, entry, sizeof(*entry), offset);

	return size == (ssize_t)sizeof(*entry) ? 0 : size < 0 ? errno : EIO;
}

static int read_page_state(int pagemap, uintptr_t address, unsigned int *state)
{
	uint64_t entry = 0;
	int error = read_pagemap_entry(pagemap, address, &entry);

	*state = entry >> 62;
	return error;
}

static int pageout_local(uintptr_t base, size_t length, uintptr_t address, int pagemap)
{
	const struct timespec delay = { .tv_nsec = 25000000 };
	unsigned int attempt, swap_kib, state = PAGE_ABSENT;
	unsigned char residency;
	int error;

	for (attempt = 0; attempt < PAGEOUT_ATTEMPTS; ++attempt) {
		if (madvise((void *)address, PAGE_BYTES, MADV_PAGEOUT))
			return errno;
		error = read_page_state(pagemap, address, &state);
		if (error)
			return error;
		if (state == PAGE_SWAPPED) {
			/* smaps counts real swap here, while pagemap also flags migration entries. */
			error = inspect_smaps(base, length, "Swap", NULL, &swap_kib);
			if (error)
				return error;
			if (swap_kib == PAGE_BYTES / 1024)
				break;
		}
		nanosleep(&delay, NULL);
	}
	if (attempt == PAGEOUT_ATTEMPTS)
		return ENODATA;
	if (mincore((void *)address, PAGE_BYTES, &residency))
		return errno;
	dprintf(STDOUT_FILENO, "# pid=%ld hva=%#" PRIxPTR
		" MADV_PAGEOUT pagemap present=0 swapped=1 smaps Swap=%u KiB mincore=%d\n",
		(long)getpid(), address, swap_kib, residency & 1);
	return 0;
}

static int move_local_page(uintptr_t address, const int *requested_node, unsigned int *actual_node)
{
	void *page = (void *)address;
	int status = -EIO;
	long result = syscall(SYS_move_pages, 0, 1UL, &page, requested_node, &status,
			      requested_node ? MPOL_MF_MOVE_ALL : 0);

	if (result < 0)
		return errno;
	if (result || status < 0) {
		dprintf(STDERR_FILENO, "# move_pages pid=%ld hva=%#" PRIxPTR " returned %ld status=%d\n",
			(long)getpid(), address, result, status);
		return result ? EBUSY : -status;
	}
	*actual_node = status;
	return requested_node && *requested_node != status ? EPROTO : 0;
}

static int register_own_pin(uintptr_t address)
{
#if defined(SYS_io_uring_setup) && defined(SYS_io_uring_register)
	struct io_uring_params params = { 0 };
	struct iovec segment = { .iov_base = (void *)address, .iov_len = PAGE_BYTES };
	int ring = (int)syscall(SYS_io_uring_setup, 2U, &params);

	if (ring < 0)
		return -errno;
	if (syscall(SYS_io_uring_register, ring, IORING_REGISTER_BUFFERS, &segment, 1U) < 0) {
		int error = errno;

		close(ring);
		return -error;
	}
	return ring;
#else
	(void)address;
	return -ENOSYS;
#endif
}

static int prep_mapping(uintptr_t address, size_t length, enum command cmd)
{
	const bool placeholder = cmd == PREPARE_PLACEHOLDER;
	const bool huge = cmd == PREPARE_THP || cmd == PREPARE_MTHP;
	const int protection = placeholder ? PROT_NONE : PROT_READ | PROT_WRITE;
	const int flags = MAP_ANONYMOUS | MAP_FIXED_NOREPLACE |
			  (cmd == PREPARE_SHARED ? MAP_SHARED : MAP_PRIVATE);
	volatile unsigned char *map = mmap((void *)address, length, protection, flags, -1, 0);
	unsigned int page;

	if (map == MAP_FAILED)
		return errno;
	if ((uintptr_t)map != address) {
		munmap((void *)map, length);
		return EADDRNOTAVAIL;
	}
	if (placeholder)
		return 0;
	int hint = huge ? MADV_HUGEPAGE : MADV_NOHUGEPAGE;
	int error;

	if (madvise((void *)map, length, hint) && (huge || errno != EINVAL))
		goto unmap;
	for (page = 0; page < (cmd == PREPARE_ZERO ? 1 : length / PAGE_BYTES); ++page)
		map[page * PAGE_BYTES] = source_bytes[page % sizeof(source_bytes)];
	if (cmd == PREPARE_ZERO)
		(void)map[2 * PAGE_BYTES];
	if (cmd == PREPARE_THP && madvise((void *)map, length, MADV_COLLAPSE))
		goto unmap;
	/* Require the strict VMA policy before testing the installed folio type. */
	if (cmd == PREPARE_MTHP && madvise((void *)map, length, MADV_NOHUGEPAGE))
		goto unmap;
	return 0;
unmap:
	error = errno;
	munmap((void *)map, length);
	return error;
}

static int drop_credentials(void)
{
	struct __user_cap_header_struct header = { .version = _LINUX_CAPABILITY_VERSION_3 };
	struct __user_cap_data_struct caps[_LINUX_CAPABILITY_U32S_3] = { 0 };

	/* Only this requester loses credentials. The source is our own sibling. */
	if (geteuid() == 0) {
		if (setgroups(0, NULL) || setresgid(65534, 65534, 65534) ||
		    setresuid(65534, 65534, 65534))
			return errno;
	}
	return syscall(SYS_capset, &header, caps) < 0 ? errno : 0;
}

static size_t request_bytes(enum range_profile profile)
{
	switch (profile) {
	case THP_RANGE:
		return HUGE_BYTES;
	case SIGNAL_RANGE:
		return SIGNAL_BYTES;
	case MTHP_RANGE:
		return MTHP_BYTES;
	case NORMAL_RANGE:
		return NORMAL_BYTES;
	default:
		return 0;
	}
}

static int do_import(struct request request, int source_fd)
{
	size_t length = request_bytes(request.profile);
	struct smolvm_cow_import_args_v1 args = {
		.src_pidfd = source_fd,
		.addr = ranges[request.range],
		.len = request.cmd == IMPORT_SHORT ? length - PAGE_BYTES : length,
		.flags = request.cmd == IMPORT_FLAGS ? 1U : 0U,
	};
	void *argument = request.cmd == IMPORT_BAD_POINTER ? NULL : &args;
	long status;

	if (request.cmd == IMPORT_RESERVED) {
		if (request.page >= ARRAY_SIZE(args.reserved))
			return ERANGE;
		args.reserved[request.page] = UINT64_C(1) << 63;
	}
	status = syscall(cow_nr, SMOLVM_COW_OP_IMPORT, argument, sizeof(args));

	return status < 0 ? errno : status == 0 ? 0 : EPROTO;
}

static struct reply inject_allocation(struct request request, int source)
{
	struct reply reply = { .value = UINT_MAX };
	struct statfs fs;
	char control[32], *end;
	unsigned long remaining;
	int fail_nth, len, outcome;
	ssize_t read_size;

	fail_nth = open("/proc/self/fail-nth", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fail_nth < 0) {
		reply.error = errno;
		return reply;
	}
	if (fstatfs(fail_nth, &fs) || fs.f_type != PROC_SUPER_MAGIC) {
		reply.error = EOPNOTSUPP;
		goto close_control;
	}

	len = snprintf(control, sizeof(control), "%d", request.value);
	if (write(fail_nth, control, (size_t)len) != len) {
		reply.error = errno ?: EIO;
		goto close_control;
	}
	/* Keep IMPORT as the only syscall between arming and reading the counter. */
	outcome = do_import(request, source);
	read_size = pread(fail_nth, control, sizeof(control) - 1, 0);
	if (write(fail_nth, "0", 1) != 1 || read_size < 1) {
		reply.error = errno ?: EIO;
		goto close_control;
	}
	control[read_size] = '\0';
	errno = 0;
	remaining = strtoul(control, &end, 10);
	if (errno || end == control || (*end != '\n' && *end) || remaining >= UINT_MAX) {
		reply.error = EPROTO;
		goto close_control;
	}
	reply.error = outcome;
	reply.value = (unsigned int)remaining;
close_control:
	close(fail_nth);
	return reply;
}

static int check_mapping(uintptr_t address, size_t length, const char *expected)
{
	FILE *maps = fopen("/proc/self/maps", "re");
	char line[320], protections[5];
	int error = ENODATA;

	if (!maps)
		return errno;
	while (fgets(line, sizeof(line), maps)) {
		unsigned long start, end;

		if (sscanf(line, "%lx-%lx %4s", &start, &end, protections) != 3 || start != address)
			continue;
		error = end == address + length && !strcmp(protections, expected) ? 0 : EPROTO;
		if (error)
			fprintf(stderr, "# Expected mapping %#" PRIxPTR "+%zu %s, got %s",
				address, length, expected, line);
		break;
	}
	fclose(maps);
	return error;
}

static int check_zero_layout(uintptr_t address, size_t length)
{
	unsigned char resident[NORMAL_BYTES / PAGE_BYTES];
	unsigned int anonymous;
	int error;

	if (length != NORMAL_BYTES)
		return EINVAL;
	if (mincore((void *)address, length, resident))
		return errno;
	dprintf(STDOUT_FILENO, "# C06 source hva=%#" PRIxPTR " mincore pages 0-3=%u,%u,%u,%u\n",
		address, resident[0] & 1U, resident[1] & 1U, resident[2] & 1U, resident[3] & 1U);
	if (!(resident[0] & 1) || (resident[1] & 1) || !(resident[2] & 1) || (resident[3] & 1))
		return EPROTO;
	error = inspect_smaps(address, length, "Anonymous", NULL, &anonymous);
	if (error == ENOENT) {
		dprintf(STDOUT_FILENO, "# C06 source smaps unavailable for anonymous RSS\n");
		return 0;
	}
	if (error)
		return error;
	dprintf(STDOUT_FILENO, "# C06 source hva=%#" PRIxPTR " smaps Anonymous=%u KiB\n", address, anonymous);
	return anonymous == PAGE_BYTES / 1024 ? 0 : EPROTO;
}

static int read_page_records(const char *path, uint64_t index, uint64_t *records, size_t count)
{
	size_t bytes = count * sizeof(*records);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;
	int error;

	if (fd < 0)
		return errno;
	do {
		n = pread(fd, records, bytes, (off_t)(index * sizeof(*records)));
	} while (n < 0 && errno == EINTR);
	error = n < 0 ? errno : n == (ssize_t)bytes ? 0 : EIO;
	close(fd);
	return error;
}

static int check_mthp(uintptr_t address, size_t length)
{
	uint64_t entries[MTHP_BYTES / PAGE_BYTES], flags[MTHP_BYTES / PAGE_BYTES];
	const uint64_t pfn_mask = (UINT64_C(1) << 55) - 1;
	const uint64_t head = UINT64_C(1) << KPF_COMPOUND_HEAD;
	const uint64_t tail = UINT64_C(1) << KPF_COMPOUND_TAIL;
	const uint64_t anon_thp = (UINT64_C(1) << KPF_ANON) | (UINT64_C(1) << KPF_THP);
	uint64_t first;
	size_t i;
	int error;

	if (length != MTHP_BYTES)
		return EINVAL;
	error = read_page_records("/proc/self/pagemap", address / PAGE_BYTES, entries, ARRAY_SIZE(entries));
	if (error)
		return error;
	first = entries[0] & pfn_mask;
	if (!first)
		return ENODATA;
	for (i = 0; i < ARRAY_SIZE(entries); i++) {
		if (!(entries[i] & (UINT64_C(1) << 63)) || (entries[i] & pfn_mask) != first + i)
			return ENODATA;
	}
	/* Only inspect frames verified above to back this process's own small VMA. */
	error = read_page_records("/proc/kpageflags", first, flags, ARRAY_SIZE(flags));
	if (error)
		return error;
	for (i = 0; i < ARRAY_SIZE(flags); i++) {
		uint64_t expected = anon_thp | (i == 0 ? head : tail);

		if ((flags[i] & (anon_thp | head | tail)) != expected)
			return ENODATA;
	}
	dprintf(STDOUT_FILENO, "# C06 MADV_NOHUGEPAGE source retains a %zu KiB anonymous THP, one head and %zu contiguous tails\n",
		length / 1024, ARRAY_SIZE(flags) - 1);
	return 0;
}

static int check_source_layout(uintptr_t address, size_t length, enum command cmd)
{
	unsigned int huge;
	int error;

	switch (cmd) {
	case PREPARE_MTHP:
		return check_mthp(address, length);
	case PREPARE_SHARED:
		error = check_mapping(address, length, "rw-s");
		if (!error)
			dprintf(STDOUT_FILENO, "# C06 source mapping hva=%#" PRIxPTR " bytes=%zu rw-s\n",
				address, length);
		return error;
	case PREPARE_THP:
		error = inspect_smaps(address, length, "AnonHugePages", NULL, &huge);
		if (error == ENOENT) {
			dprintf(STDOUT_FILENO, "# C06 source MADV_COLLAPSE succeeded, smaps unavailable\n");
			return 0;
		}
		if (error)
			return error;
		dprintf(STDOUT_FILENO, "# C06 source hva=%#" PRIxPTR " smaps AnonHugePages=%u KiB\n", address, huge);
		return huge == length / 1024 ? 0 : EAGAIN;
	case PREPARE_ZERO:
		return check_zero_layout(address, length);
	default:
		return 0;
	}
}

static int check_untouched(uintptr_t address, size_t length)
{
	unsigned char residency[SIGNAL_BYTES / PAGE_BYTES];
	int error = check_mapping(address, length, "---p");
	size_t i;

	if (error)
		return error;
	/* Inspect the existing VMA without faulting in pages or replacing it. */
	if (mincore((void *)address, length, residency))
		return errno;
	for (i = 0; i < length / PAGE_BYTES; ++i) {
		if (residency[i] & 1) {
			fprintf(stderr, "# Placeholder page %zu at %#" PRIxPTR " is resident\n", i, address);
			return EPROTO;
		}
	}
	return 0;
}

static sigjmp_buf write_fault;

static void probe_write_fault(int signal, siginfo_t *info, void *context)
{
	(void)context;
	siglongjmp(write_fault, signal == SIGSEGV && info->si_code == SEGV_ACCERR ? 1 : 2);
}

static int check_read_only(uintptr_t address, size_t length)
{
	struct sigaction handler = { .sa_sigaction = probe_write_fault, .sa_flags = SA_SIGINFO };
	struct sigaction previous;
	volatile unsigned char *map = (void *)address;
	int error = check_mapping(address, length, "r--p");

	if (error)
		return error;
	if (sigemptyset(&handler.sa_mask) || sigaction(SIGSEGV, NULL, &previous))
		return errno;
	switch (sigsetjmp(write_fault, 1)) {
	case 0:
		if (sigaction(SIGSEGV, &handler, NULL))
			return errno;
		*map = 0;
		error = EPROTO;
		break;
	case 1:
		error = 0;
		break;
	default:
		error = EPROTO;
		break;
	}
	if (sigaction(SIGSEGV, &previous, NULL))
		return errno;
	return error;
}

static int check_empty(uintptr_t address, size_t length)
{
	volatile const unsigned char *map = (void *)address;
	int error = check_mapping(address, length, "---p");
	size_t i;

	if (error)
		return error;
	if (mprotect((void *)address, length, PROT_READ))
		return errno;
	for (i = 0; i < length; ++i)
		if (map[i] != 0)
			return EPROTO;
	if (munmap((void *)address, length))
		return errno;
	return prep_mapping(address, length, PREPARE_PLACEHOLDER);
}

static int peer_main(int socket)
{
	struct ucred owner;
	socklen_t owner_len = sizeof(owner);
	size_t mapped[2] = { 0, 0 };
	int pin = -1, sibling = -1;
	struct reply online = { .value = (unsigned int)getpid() };

	if (getsockopt(socket, SOL_SOCKET, SO_PEERCRED, &owner, &owner_len) ||
	    owner.pid != getppid() || !discover())
		return 1;
	if (send(socket, &online, sizeof(online), MSG_NOSIGNAL) != sizeof(online))
		return 1;
	for (;;) {
		struct request request;
		struct reply reply = { 0 };
		int fd, error = receive_request(socket, &request, &fd);
		size_t length;
		uintptr_t address;
		volatile unsigned char *page;

		if (error == EPIPE)
			break;
		if (error || request.range >= 2)
			return 1;
		if (request.cmd == EXIT)
			break;
		address = ranges[request.range];
		length = request_bytes(request.cmd == PREPARE_THP ? THP_RANGE : request.profile);
		if (!length)
			return 1;
		if ((request.cmd == READ_BYTE || request.cmd == WRITE_BYTE || request.cmd == PIN_OWN_PAGE ||
		     request.cmd == CHECK_PAGE_STATE || request.cmd == PAGEOUT_PAGE ||
		     request.cmd == QUERY_PAGE_NODE || request.cmd == MOVE_PAGE) &&
		    request.page >= mapped[request.range] / PAGE_BYTES)
			return 1;
		page = (void *)(address + request.page * PAGE_BYTES);
		switch (request.cmd) {
		case ALLOW_SIBLING:
			if (fd >= 0) {
				if (sibling >= 0)
					close(sibling);
				sibling = fd;
				fd = -1;
			}
			if (prctl(PR_SET_PTRACER, (unsigned long)request.value, 0UL, 0UL, 0UL))
				reply.error = errno;
			if (reply.error == EINVAL)
				reply.error = 0;
			break;
		case UNDUMPABLE:
			if (prctl(PR_SET_DUMPABLE, 0UL, 0UL, 0UL, 0UL))
				reply.error = errno;
			break;
		case DROP_CREDENTIALS:
			reply.error = drop_credentials();
			break;
		case PREPARE_SOURCE:
		case PREPARE_PLACEHOLDER:
		case PREPARE_SHARED:
		case PREPARE_ZERO:
		case PREPARE_THP:
		case PREPARE_MTHP:
			if (mapped[request.range] && munmap((void *)address, mapped[request.range])) {
				reply.error = errno;
				break;
			}
			reply.error = prep_mapping(address, length, request.cmd);
			mapped[request.range] = reply.error ? 0 : length;
			if (!reply.error)
				reply.error = check_source_layout(address, length, request.cmd);
			break;
		case READ_BYTE:
			reply.value = *page;
			break;
		case WRITE_BYTE:
			*page = (unsigned char)request.value;
			break;
		case PROTECT_READ:
		case PROTECT_READ_WRITE: {
			int access = request.cmd == PROTECT_READ ? PROT_READ : PROT_READ | PROT_WRITE;

			if (mprotect((void *)address, length, access))
				reply.error = errno;
			break;
		}
		case IMPORT:
		case IMPORT_SHORT:
		case IMPORT_FLAGS:
		case IMPORT_RESERVED:
		case IMPORT_BAD_POINTER:
			reply.error = do_import(request, fd);
			break;
		case IMPORT_FAULT:
			reply = inject_allocation(request, fd);
			break;
		case IMPORT_REVERSE: {
			uint64_t start;

			if (fd < 0 || sibling < 0 ||
			    send(socket, &reply, sizeof(reply), MSG_NOSIGNAL) != sizeof(reply) ||
			    read(fd, &start, sizeof(start)) != sizeof(start))
				return 1;
			reply.error = do_import(request, sibling);
			break;
		}
		case CHECK_PLACEHOLDER:
			reply.error = check_untouched(address, length);
			break;
		case CHECK_READ_ONLY:
			reply.error = check_read_only(address, length);
			break;
		case CHECK_EMPTY:
			reply.error = check_empty(address, length);
			break;
		case PIN_OWN_PAGE:
			pin = register_own_pin((uintptr_t)page);
			if (pin < 0)
				reply.error = -pin;
			break;
		case UNPIN_OWN_PAGE:
#if defined(SYS_io_uring_register)
			if (pin < 0)
				reply.error = EBADF;
			else if (syscall(SYS_io_uring_register, pin, IORING_UNREGISTER_BUFFERS, NULL, 0U) < 0)
				reply.error = errno;
			else {
				close(pin);
				pin = -1;
			}
#else
			reply.error = ENOSYS;
#endif
			break;
		case CHECK_SHARING:
			reply.error = inspect_smaps(address, length, "Shared_Clean", "Shared_Dirty", &reply.value);
			break;
		case CHECK_PAGE_STATE:
		case PAGEOUT_PAGE: {
			int pagemap = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);

			if (pagemap < 0) {
				reply.error = errno;
				break;
			}
			if (request.cmd == PAGEOUT_PAGE)
				reply.error = pageout_local(address, length, (uintptr_t)page, pagemap);
			else
				reply.error = read_page_state(pagemap, (uintptr_t)page, &reply.value);
			close(pagemap);
			break;
		}
		case QUERY_PAGE_NODE:
		case MOVE_PAGE:
			reply.error = move_local_page((uintptr_t)page,
						      request.cmd == MOVE_PAGE ? &request.value : NULL,
						      &reply.value);
			break;
		case UNMAP:
			if (munmap((void *)address, mapped[request.range]))
				reply.error = errno;
			else
				mapped[request.range] = 0;
			break;
		default:
			return 1;
		}
		if (fd >= 0)
			close(fd);
		if (send(socket, &reply, sizeof(reply), MSG_NOSIGNAL) != sizeof(reply))
			return 1;
	}
	if (pin >= 0)
		close(pin);
	if (sibling >= 0)
		close(sibling);
	return 0;
}

static int finish_peers(struct peer peers[2], int error)
{
	bool graceful = error == 0 || error == -KSFT_SKIP;
	int cleanup_a = dispose(&peers[0], graceful);
	int cleanup_b = dispose(&peers[1], graceful);

	return cleanup_a ?: cleanup_b ?: error;
}

static void run_case(const char *name, int (*test)(struct peer[2]), bool allow, const char *skip)
{
	struct peer peers[2] = {
		{ .pid = -1, .socket = -1, .pidfd = -1 },
		{ .pid = -1, .socket = -1, .pidfd = -1 },
	};
	int error = setup(peers, allow);

	if (!error)
		error = test(peers);
	error = finish_peers(peers, error);
	result(name, error == -KSFT_SKIP ? 0 : error, error == -KSFT_SKIP ? skip : NULL);
}

static int write_cgroup(int group, const char *file, const char *value)
{
	int fd = openat(group, file, O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	size_t length = strlen(value);
	ssize_t written;
	int error;

	if (fd < 0)
		return errno;
	written = write(fd, value, length);
	error = written == (ssize_t)length ? 0 : written < 0 ? errno : EIO;
	close(fd);
	return error;
}

static int read_swap_current(int group, uint64_t *usage)
{
	int fd = openat(group, "memory.swap.current", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	FILE *file;
	int error = 0;

	if (fd < 0)
		return errno;
	file = fdopen(fd, "r");
	if (!file) {
		error = errno;
		close(fd);
		return error;
	}
	if (fscanf(file, "%" SCNu64, usage) != 1)
		error = EIO;
	fclose(file);
	return error;
}

static int join_reclaim_group(int group, const struct peer *peer)
{
	char pid[24];

	snprintf(pid, sizeof(pid), "%ld\n", (long)peer->pid);
	return write_cgroup(group, "cgroup.procs", pid);
}

static int read_peer_pagemap(const struct peer *peer, unsigned int page, uint64_t *entry)
{
	char path[64];
	int fd, error;

	snprintf(path, sizeof(path), "/proc/%ld/pagemap", (long)peer->pid);
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return errno;
	error = read_pagemap_entry(fd, ranges[0] + page * PAGE_BYTES, entry);
	close(fd);
	return error;
}

static int swap_out_shared_page(int group, struct peer peers[2], unsigned int page)
{
	uint64_t prior = 0, usage = 0, donor = 0, target = 0;
	unsigned int attempt;
	int error = read_swap_current(group, &prior);

	if (error)
		return error;
	for (attempt = 1; attempt <= SHARED_RECLAIM_ATTEMPTS; ++attempt) {
		int reclaim = write_cgroup(group, "memory.reclaim", "16K swappiness=max\n");

		/* A partial reclaim reports EAGAIN even when it evicts the test page. */
		if (reclaim && reclaim != EAGAIN)
			return reclaim;
		error = read_peer_pagemap(&peers[0], page, &donor) ?:
			read_peer_pagemap(&peers[1], page, &target) ?:
			read_swap_current(group, &usage);
		if (error)
			return error;
		printf("# C06 memory.reclaim attempt=%u errno=%d page=%u donor present=%d swapped=%d"
		       " target present=%d swapped=%d memory.swap.current=%" PRIu64 " prior=%" PRIu64 "\n",
		       attempt, reclaim, page, (int)(donor >> 63), (int)((donor >> 62) & 1),
		       (int)(target >> 63), (int)((target >> 62) & 1), usage, prior);
		if (donor >> 62 != PAGE_SWAPPED || target >> 62 != PAGE_SWAPPED ||
		    usage < prior || usage - prior < PAGE_BYTES)
			continue;
		donor &= PAGEMAP_SWAP_SLOT_MASK;
		target &= PAGEMAP_SWAP_SLOT_MASK;
		printf("# C06 reclaim donor swap slot=%#" PRIx64 " target swap slot=%#" PRIx64 "\n", donor, target);
		return donor && donor == target ? 0 : EPROTO;
	}
	return ENODATA;
}

static int shared_reclaim(int group, struct peer peers[2])
{
	const unsigned int page = 2;
	int error = join_reclaim_group(group, &peers[0]) ?: join_reclaim_group(group, &peers[1]) ?:
		    source_and_destination(peers) ?: import_from(&peers[1], &peers[0], IMPORT, 0, 0) ?:
		    check_initial_sharing(peers);

	if (error)
		return error == -KSFT_SKIP ? ENOENT : error;
	return check_page_state(&peers[0], page, PAGE_PRESENT) ?:
	       check_page_state(&peers[1], page, PAGE_PRESENT) ?:
	       swap_out_shared_page(group, peers, page) ?:
	       isolation_on_page(peers, page) ?:
	       check_page_state(&peers[0], page, PAGE_PRESENT) ?:
	       check_page_state(&peers[1], page, PAGE_PRESENT) ?:
	       dispose(&peers[0], true) ?: read_byte(&peers[1], 0, page, 0xb1);
}

static int run_shared_reclaim(void)
{
	struct peer peers[2] = {
		{ .pid = -1, .socket = -1, .pidfd = -1 },
		{ .pid = -1, .socket = -1, .pidfd = -1 },
	};
	const char *path = getenv("SMOLVM_COW_TEST_CGROUP");
	struct statfs fs;
	char name[48];
	int parent, group, error;

	if (!path || *path != '/') {
		puts("# C06 shared reclaim requires a delegated guest cgroup in SMOLVM_COW_TEST_CGROUP");
		return ENOENT;
	}
	parent = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (parent < 0)
		return errno;
	if (fstatfs(parent, &fs)) {
		error = errno;
		goto close_parent;
	}
	if (fs.f_type != CGROUP2_SUPER_MAGIC) {
		error = EINVAL;
		goto close_parent;
	}
	snprintf(name, sizeof(name), "cow-shared-reclaim-%ld", (long)getpid());
	if (mkdirat(parent, name, 0700)) {
		error = errno;
		goto close_parent;
	}
	group = openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (group < 0) {
		error = errno;
		goto remove_group;
	}
	printf("# C06 shared reclaim leaf=%s/%s memory.max=64MiB memory.swap.max=16MiB\n", path, name);
	error = write_cgroup(group, "memory.max", "67108864\n") ?:
		write_cgroup(group, "memory.swap.max", "16777216\n") ?:
		setup(peers, true) ?: shared_reclaim(group, peers);
	error = finish_peers(peers, error);
	close(group);
remove_group:
	if (unlinkat(parent, name, AT_REMOVEDIR)) {
		int cleanup = errno;

		fprintf(stderr, "# C06 could not remove reclaim leaf %s: %s\n", name, strerror(cleanup));
		error = error ?: cleanup;
	}
close_parent:
	close(parent);
	return error;
}

int main(int argc, char **argv)
{
	struct smolvm_cow_query_v1 query;
	bool extended_mm = argc == 2 && !strcmp(argv[1], "--extended-mm");
	unsigned int i;
	long status;

	if (argc == 3 && !strcmp(argv[1], "--internal-peer")) {
		char *end;
		long fd = strtol(argv[2], &end, 10);

		return *end || fd < 0 || fd > INT_MAX ? 1 : peer_main((int)fd);
	}
	if (argc != 1 && !extended_mm) {
		fprintf(stderr, "Usage: %s [--extended-mm]\n", argv[0]);
		return 2;
	}
	if (!discover()) {
		printf("TAP version 13\n1..0 # SKIP No matching smolvm CoW ABI at %s\n", ABI_PATH);
		return KSFT_SKIP;
	}
	self = argv[0];
	setvbuf(stdout, NULL, _IOLBF, 0);
	puts("TAP version 13");
	memset(&query, 0xa5, sizeof(query));
	status = syscall(cow_nr, SMOLVM_COW_OP_QUERY, &query, sizeof(query));
	if (status || query.abi_version != SMOLVM_COW_ABI_VERSION ||
	    !(query.features & SMOLVM_COW_FEAT_STRICT_NO_COPY) ||
	    !(query.features & SMOLVM_COW_FEAT_ANON_4K) ||
	    query.import_size != sizeof(struct smolvm_cow_import_args_v1) ||
	    query.page_size != PAGE_BYTES || sysconf(_SC_PAGESIZE) != PAGE_BYTES) {
		result("K1 QUERY matches the discovered strict 4 KiB ABI", status < 0 ? errno : EPROTO, NULL);
		puts("1..1");
		return 1;
	}
	for (i = 0; i < ARRAY_SIZE(query.reserved); ++i)
		if (query.reserved[i])
			break;
	if (i != ARRAY_SIZE(query.reserved)) {
		result("K1 QUERY reserved output is zero", EPROTO, NULL);
		puts("1..1");
		return 1;
	}
	result("K1 QUERY matches the discovered strict 4 KiB ABI", 0, NULL);
	result("K1 QUERY rejects a short buffer length without writes",
	       check_query_length(sizeof(query) - 1, EINVAL), NULL);
	result("K1 QUERY rejects an oversized buffer length without writes",
	       check_query_length(sizeof(query) + 1, E2BIG), NULL);
	run_case("C01 independent exec peers copy on write in both directions", isolation, true, NULL);
	run_case("C02 cold page survives source exit and its pidfd cannot be reused", cold_after_exit, true, NULL);
	run_case("C03 occupied target, same mm and invalid input are rejected without change", address_checks, true, NULL);
	run_case("C03 IMPORT rejects each nonzero reserved field and the placeholder is reusable", reserved_checks, true, NULL);
	run_case("C03 non-dumpable sibling is denied by ptrace credentials", permission_check, false, NULL);
	run_case("C03 concurrent reverse imports complete on separate ranges", reciprocal, true, NULL);
	run_case("C04 pinned source is refused and destination remains empty", pin_failure, true,
		 "own io_uring buffer registration unavailable");
	run_case("C04 scoped allocation failure leaves an empty, reusable destination", allocation_failure, true,
		 "no qualifying IMPORT allocation fault");
	run_case("C04 SIGKILL interrupts IMPORT after page-table installation starts", signal_during_import, true,
		 "did not observe EINTR at a killed IMPORT exit with page-table growth");
	run_case("C06 shared mapping is rejected without data in the destination", shared_mapping, true, NULL);
	run_case("C06 real THP mapping is rejected without data in the destination", thp_rejection, true,
		 "could not establish a THP mapping in this kernel");
	run_case("C06 shared zero page and unpopulated hole preserve independent writes", zero_and_hole, true, NULL);
	run_case("C06 repeated imports preserve isolation across anonymous lineage", lineage, true, NULL);
	run_case("C06 read-only donor import becomes privately writable via mprotect", read_only_donor, true, NULL);
	if (extended_mm) {
		run_case("C06 extended swap rejects a swapped donor and retries the same placeholder", swap_rejection, true, NULL);
		run_case("C06 extended reclaim preserves isolated CoW copies after refault", reclaim_after_import, true, NULL);
		run_case("C06 extended NUMA migration preserves a shared folio and later write isolation", migration_after_import, true, NULL);
		run_case("C06 extended PTE-mapped mTHP is rejected and the placeholder accepts base pages",
			 mthp_rejection, true, NULL);
		result("C06 extended shared reclaim preserves a CoW folio after swap and refault", run_shared_reclaim(), NULL);
	} else {
		result("C06 swap, migration and reclaim", 0, "no forced swap/migration environment supplied");
	}
	printf("1..%u\n", result_no);
	return failed ? 1 : 0;
}
