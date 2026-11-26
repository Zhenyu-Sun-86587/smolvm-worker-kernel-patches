// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE

#include <inttypes.h>
#include <limits.h>
#include <linux/kvm.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include "cow_abi.h"

#define PAGE_BYTES 4096UL
#define DATA_PAGES 2U
#define DATA_BYTES (DATA_PAGES * PAGE_BYTES)
#define DATA_HVA UINT64_C(0x4000000000)
#define CODE_GPA 0x1000U
#define DATA_GPA 0x4000U
#define GUEST_PORT 0xe9U
#define WAIT_MS 10000
#define KSFT_SKIP 4
#define SPTE_EVENT "events/kvmmmu/kvm_tdp_mmu_spte_changed/"
#define SPTE_WRITABLE (1ULL << 1)

extern const unsigned char cow_guest_write[], cow_guest_read[], cow_guest_end[];

enum operation {
	AUTHORIZE, PREPARE_RAM, RESERVE_RAM, IMPORT_RAM,
	PROTECT_RO, PROTECT_RW, CHECK_RO,
	CREATE_VM, GUEST_READ, GUEST_WRITE, HOST_READ, DEVICE_WRITE, STOP,
};

struct request {
	enum operation op;
	unsigned int page;
	unsigned int value;
};

struct reply {
	int error;
	unsigned int value;
};

struct guest {
	int vm_fd;
	int vcpu_fd;
	void *code;
	struct kvm_run *run;
	size_t run_bytes;
};

struct peer {
	const char *role;
	pid_t pid;
	int fd;
	int pidfd;
};

struct device_store {
	volatile unsigned char *address;
	unsigned char value;
};

static const char *self;
static unsigned int tap_count;
static unsigned int tap_failed;

static int query_cow(long *nr, struct smolvm_cow_query_v1 *query)
{
	long status;

	if (!cow_abi_discover(nr))
		return -KSFT_SKIP;
	memset(query, 0xa5, sizeof(*query));
	status = syscall(*nr, SMOLVM_COW_OP_QUERY, query, sizeof(*query));
	if (status)
		return status < 0 ? errno : EPROTO;
	if (query->abi_version != SMOLVM_COW_ABI_VERSION ||
	    (query->features & (SMOLVM_COW_FEAT_STRICT_NO_COPY | SMOLVM_COW_FEAT_ANON_4K)) !=
		(SMOLVM_COW_FEAT_STRICT_NO_COPY | SMOLVM_COW_FEAT_ANON_4K) ||
	    query->import_size != sizeof(struct smolvm_cow_import_args_v1) ||
	    query->page_size != PAGE_BYTES || sysconf(_SC_PAGESIZE) != PAGE_BYTES)
		return EPROTO;
	for (size_t i = 0; i < sizeof(query->reserved) / sizeof(query->reserved[0]); ++i)
		if (query->reserved[i])
			return EPROTO;
	return 0;
}

static int import_ram(int donor_fd)
{
	struct smolvm_cow_import_args_v1 args = {
		.src_pidfd = donor_fd,
		.addr = DATA_HVA,
		.len = DATA_BYTES,
	};
	struct smolvm_cow_query_v1 query;
	long nr, status;
	int error = query_cow(&nr, &query);

	if (error)
		return error < 0 ? ENODEV : error;
	status = syscall(nr, SMOLVM_COW_OP_IMPORT, &args, sizeof(args));
	return status < 0 ? errno : status ? EPROTO : 0;
}

static int prepare_ram(int access)
{
	void *memory = mmap((void *)DATA_HVA, DATA_BYTES, access,
			    MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED_NOREPLACE, -1, 0);
	int error;

	if (memory == MAP_FAILED)
		return errno;
	if ((uintptr_t)memory == DATA_HVA) {
		if (access == PROT_NONE || !madvise(memory, DATA_BYTES, MADV_NOHUGEPAGE) ||
		    errno == EINVAL)
			return 0;
		error = errno;
	} else {
		error = EADDRNOTAVAIL;
	}
	munmap(memory, DATA_BYTES);
	return error;
}

static int check_ro(void)
{
	FILE *maps = fopen("/proc/self/maps", "re");
	char line[256], permissions[5];
	int error = ENODATA;

	if (!maps)
		return errno;
	while (fgets(line, sizeof(line), maps)) {
		unsigned long start, end;

		if (sscanf(line, "%lx-%lx %4s", &start, &end, permissions) != 3 || start != DATA_HVA)
			continue;
		error = end == DATA_HVA + DATA_BYTES && !strcmp(permissions, "r--p") ? 0 : EPROTO;
		break;
	}
	fclose(maps);
	return error;
}

static int set_slot(int vm_fd, unsigned int slot, uint64_t gpa, uintptr_t hva, size_t bytes)
{
	struct kvm_userspace_memory_region memory = {
		.slot = slot,
		.guest_phys_addr = gpa,
		.memory_size = bytes,
		.userspace_addr = hva,
	};

	return ioctl(vm_fd, KVM_SET_USER_MEMORY_REGION, &memory) < 0 ? errno : 0;
}

static void close_guest(struct guest *guest)
{
	if (guest->run)
		munmap(guest->run, guest->run_bytes);
	if (guest->vcpu_fd >= 0)
		close(guest->vcpu_fd);
	if (guest->vm_fd >= 0)
		close(guest->vm_fd);
	if (guest->code)
		munmap(guest->code, PAGE_BYTES);
}

static int create_guest(struct guest *guest)
{
	const size_t code_bytes = (uintptr_t)cow_guest_end - (uintptr_t)cow_guest_write;
	const uint64_t identity_gpa = UINT64_C(0xfffbc000);
	const char *stage;
	struct kvm_sregs sregs;
	int kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	int error, run_bytes;

	if (kvm < 0)
		return errno;
	stage = "KVM_CREATE_VM";
	guest->vm_fd = ioctl(kvm, KVM_CREATE_VM, 0UL);
	if (guest->vm_fd < 0)
		goto failed;
	stage = "KVM_SET_TSS_ADDR";
	if (ioctl(kvm, KVM_CHECK_EXTENSION, KVM_CAP_SET_TSS_ADDR) > 0 &&
	    ioctl(guest->vm_fd, KVM_SET_TSS_ADDR, 0xfffbd000UL) < 0)
		goto failed;
	stage = "KVM_SET_IDENTITY_MAP_ADDR";
	if (ioctl(kvm, KVM_CHECK_EXTENSION, KVM_CAP_SET_IDENTITY_MAP_ADDR) > 0 &&
	    ioctl(guest->vm_fd, KVM_SET_IDENTITY_MAP_ADDR, &identity_gpa) < 0)
		goto failed;
	stage = "mmap guest code";
	guest->code = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE,
			   MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
	if (guest->code == MAP_FAILED) {
		guest->code = NULL;
		goto failed;
	}
	memcpy(guest->code, cow_guest_write, code_bytes);
	stage = "KVM_SET_USER_MEMORY_REGION";
	error = set_slot(guest->vm_fd, 0, CODE_GPA, (uintptr_t)guest->code, PAGE_BYTES) ?:
		set_slot(guest->vm_fd, 1, DATA_GPA, DATA_HVA, DATA_BYTES);
	if (error) {
		errno = error;
		goto failed;
	}
	stage = "KVM_CREATE_VCPU";
	guest->vcpu_fd = ioctl(guest->vm_fd, KVM_CREATE_VCPU, 0UL);
	if (guest->vcpu_fd < 0)
		goto failed;
	stage = "KVM_GET_VCPU_MMAP_SIZE";
	run_bytes = ioctl(kvm, KVM_GET_VCPU_MMAP_SIZE, 0UL);
	if (run_bytes < 0)
		goto failed;
	if ((size_t)run_bytes < sizeof(*guest->run)) {
		errno = EPROTO;
		goto failed;
	}
	guest->run_bytes = (size_t)run_bytes;
	stage = "mmap kvm_run";
	guest->run = mmap(NULL, guest->run_bytes, PROT_READ | PROT_WRITE,
			  MAP_SHARED, guest->vcpu_fd, 0);
	if (guest->run == MAP_FAILED) {
		guest->run = NULL;
		goto failed;
	}
	stage = "KVM_GET_SREGS";
	if (ioctl(guest->vcpu_fd, KVM_GET_SREGS, &sregs) < 0)
		goto failed;
	sregs.cs.selector = 0;
	sregs.cs.base = 0;
	sregs.ds.selector = 0;
	sregs.ds.base = 0;
	stage = "KVM_SET_SREGS";
	if (ioctl(guest->vcpu_fd, KVM_SET_SREGS, &sregs) < 0)
		goto failed;
	close(kvm);
	return 0;
failed:
	error = errno;
	dprintf(STDOUT_FILENO, "# pid=%ld %s failed: %s\n", (long)getpid(), stage, strerror(error));
	close(kvm);
	return error;
}

static int run_guest(struct guest *guest, struct request request, unsigned int *value)
{
	const bool write = request.op == GUEST_WRITE;
	const uintptr_t reader_offset = (uintptr_t)cow_guest_read - (uintptr_t)cow_guest_write;
	struct kvm_regs regs = {
		.rip = CODE_GPA + (write ? 0 : reader_offset),
		.rflags = 2,
		.rax = request.value,
		.rbx = DATA_GPA + request.page * PAGE_BYTES,
	};
	struct kvm_run *run = guest->run;

	if (!run)
		return ENODEV;
	if (ioctl(guest->vcpu_fd, KVM_SET_REGS, &regs) < 0 ||
	    ioctl(guest->vcpu_fd, KVM_RUN, 0UL) < 0)
		return errno;
	if (run->exit_reason != KVM_EXIT_IO || run->io.port != GUEST_PORT ||
	    run->io.direction != KVM_EXIT_IO_OUT || run->io.size != 1 ||
	    run->io.count != 1 || run->io.data_offset >= guest->run_bytes) {
		dprintf(STDOUT_FILENO, "# pid=%ld expected guest OUT, KVM exit_reason=%u\n",
			(long)getpid(), run->exit_reason);
		return EPROTO;
	}
	*value = *((unsigned char *)run + run->io.data_offset);

	/* Complete the pending OUT and stop at HLT before the peer can be a donor. */
	if (ioctl(guest->vcpu_fd, KVM_RUN, 0UL) < 0)
		return errno;
	if (run->exit_reason != KVM_EXIT_HLT) {
		dprintf(STDOUT_FILENO, "# pid=%ld expected guest HLT, KVM exit_reason=%u\n",
			(long)getpid(), run->exit_reason);
		return EPROTO;
	}
	return 0;
}

static void *device_thread(void *opaque)
{
	struct device_store *store = opaque;

	*store->address = store->value;
	return NULL;
}

static int reply_to(int fd, struct reply reply)
{
	ssize_t sent = send(fd, &reply, sizeof(reply), MSG_NOSIGNAL);

	return sent == sizeof(reply) ? 0 : sent < 0 ? errno : EPROTO;
}

static int peer_main(int fd, int donor_fd, const char *role)
{
	struct guest guest = { .vm_fd = -1, .vcpu_fd = -1 };
	struct ucred controller;
	socklen_t controller_len = sizeof(controller);
	bool mapped = false;
	int error = 0;

	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &controller, &controller_len) ||
	    controller.pid != getppid())
		return 1;
	if (reply_to(fd, (struct reply){ .value = (unsigned int)getpid() }))
		return 1;
	for (;;) {
		struct request request;
		struct reply reply = { 0 };
		ssize_t size = recv(fd, &request, sizeof(request), MSG_TRUNC);
		volatile unsigned char *address;

		if (!size)
			break;
		if (size != sizeof(request) || request.page >= DATA_PAGES) {
			error = EPROTO;
			break;
		}
		if (request.op == STOP)
			break;
		address = (void *)(DATA_HVA + request.page * PAGE_BYTES);
		alarm(WAIT_MS / 1000);
		switch (request.op) {
		case AUTHORIZE:
			if (prctl(PR_SET_PTRACER, (unsigned long)request.value, 0UL, 0UL, 0UL) && errno != EINVAL)
				reply.error = errno;
			break;
		case PREPARE_RAM:
		case RESERVE_RAM:
			reply.error = prepare_ram(request.op == PREPARE_RAM ? PROT_READ | PROT_WRITE : PROT_NONE);
			mapped = !reply.error;
			break;
		case IMPORT_RAM:
			reply.error = mapped && donor_fd >= 0 && guest.vm_fd < 0 ? import_ram(donor_fd) : EINVAL;
			if (!reply.error)
				dprintf(STDOUT_FILENO, "# %s pid=%ld imported hva=%#" PRIx64 " bytes=%lu\n",
					role, (long)getpid(), DATA_HVA, DATA_BYTES);
			break;
		case PROTECT_RO:
		case PROTECT_RW: {
			int access = request.op == PROTECT_RO ? PROT_READ : PROT_READ | PROT_WRITE;

			if (!mapped || mprotect((void *)DATA_HVA, DATA_BYTES, access))
				reply.error = mapped ? errno : EINVAL;
			if (!reply.error && request.op == PROTECT_RW)
				dprintf(STDOUT_FILENO, "# %s pid=%ld mprotect read-write hva=%#" PRIx64 "\n",
					role, (long)getpid(), DATA_HVA);
			break;
		}
		case CHECK_RO:
			reply.error = check_ro();
			if (!reply.error)
				dprintf(STDOUT_FILENO, "# %s pid=%ld maps r--p hva=%#" PRIx64 "\n",
					role, (long)getpid(), DATA_HVA);
			break;
		case CREATE_VM:
			reply.error = mapped && guest.vm_fd < 0 ? create_guest(&guest) : EINVAL;
			if (!reply.error)
				dprintf(STDOUT_FILENO, "# %s pid=%ld created VM fd=%d vCPU fd=%d writable slot=1 gpa=%#x hva=%#" PRIx64 "\n",
					role, (long)getpid(), guest.vm_fd, guest.vcpu_fd, DATA_GPA, DATA_HVA);
			break;
		case GUEST_READ:
		case GUEST_WRITE:
			reply.error = run_guest(&guest, request, &reply.value);
			break;
		case HOST_READ:
			if (mapped)
				reply.value = *address;
			else
				reply.error = EINVAL;
			break;
		case DEVICE_WRITE: {
			struct device_store store = { address, request.value };
			pthread_t thread;

			if (!mapped) {
				reply.error = EINVAL;
				break;
			}
			reply.error = pthread_create(&thread, NULL, device_thread, &store);
			if (!reply.error)
				reply.error = pthread_join(thread, NULL);
			if (!reply.error)
				reply.value = *address;
			break;
		}
		default:
			reply.error = EINVAL;
		}
		alarm(0);
		error = reply_to(fd, reply);
		if (error)
			break;
	}
	close_guest(&guest);
	if (guest.vm_fd >= 0)
		dprintf(STDOUT_FILENO, "# %s pid=%ld closed VM fd=%d vCPU fd=%d\n",
			role, (long)getpid(), guest.vm_fd, guest.vcpu_fd);
	if (mapped)
		munmap((void *)DATA_HVA, DATA_BYTES);
	if (donor_fd >= 0)
		close(donor_fd);
	return error ? 1 : 0;
}

static int receive_reply(int fd, struct reply *reply)
{
	struct pollfd poller = { .fd = fd, .events = POLLIN };
	int ready = poll(&poller, 1, WAIT_MS);

	if (ready <= 0)
		return ready ? errno : ETIMEDOUT;
	return recv(fd, reply, sizeof(*reply), MSG_TRUNC) == sizeof(*reply) ? 0 : EPROTO;
}

static struct peer new_peer(const char *role)
{
	return (struct peer){ .role = role, .pid = -1, .fd = -1, .pidfd = -1 };
}

static int spawn_peer(struct peer *peer, int donor_fd)
{
	struct reply online;
	pid_t controller = getpid();
	int sockets[2], error;

	if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets))
		return errno;
	peer->pid = fork();
	if (peer->pid < 0) {
		error = errno;
		close(sockets[0]);
		close(sockets[1]);
		return error;
	}
	if (!peer->pid) {
		char control[16], donor[16];

		close(sockets[0]);
		if (prctl(PR_SET_PDEATHSIG, SIGKILL, 0UL, 0UL, 0UL) || getppid() != controller ||
		    fcntl(sockets[1], F_SETFD, 0) || (donor_fd >= 0 && fcntl(donor_fd, F_SETFD, 0)))
			_exit(126);
		snprintf(control, sizeof(control), "%d", sockets[1]);
		snprintf(donor, sizeof(donor), "%d", donor_fd);
		execlp(self, self, "--internal-peer", control, donor, peer->role, (char *)NULL);
		_exit(127);
	}
	close(sockets[1]);
	peer->fd = sockets[0];
	peer->pidfd = syscall(SYS_pidfd_open, peer->pid, 0U);
	if (peer->pidfd < 0)
		return errno;
	error = receive_reply(peer->fd, &online);
	if (error || online.error || online.value != (unsigned int)peer->pid)
		return error ?: online.error ?: EPROTO;
	printf("# %s exec pid=%ld\n", peer->role, (long)peer->pid);
	return 0;
}

static int send_command(const struct peer *peer, struct request request)
{
	ssize_t sent = send(peer->fd, &request, sizeof(request), MSG_NOSIGNAL);

	return sent == sizeof(request) ? 0 : sent < 0 ? errno : EPROTO;
}

static int stop_peer(struct peer *peer, bool graceful)
{
	int error = 0;

	if (peer->pid > 0) {
		if (graceful)
			error = send_command(peer, (struct request){ .op = STOP });
		if (!graceful || error)
			kill(peer->pid, SIGKILL);
		for (unsigned int i = 0; i < WAIT_MS / 10; ++i) {
			int status;
			pid_t done = waitpid(peer->pid, &status, WNOHANG);

			if (done == peer->pid) {
				if (graceful && !error) {
					if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
						printf("# %s pid=%ld exited status=0\n", peer->role, (long)peer->pid);
					else
						error = ECHILD;
				}
				peer->pid = -1;
				break;
			}
			if (done < 0 && errno != EINTR) {
				error = errno;
				break;
			}
			usleep(10000);
		}
		if (peer->pid > 0) {
			kill(peer->pid, SIGKILL);
			if (!error)
				error = ETIMEDOUT;
		}
	}
	if (peer->fd >= 0)
		close(peer->fd);
	if (peer->pidfd >= 0)
		close(peer->pidfd);
	peer->fd = peer->pidfd = -1;
	return error;
}

static int command(const struct peer *peer, struct request request, const char *operation,
		   struct reply *reply)
{
	int error = send_command(peer, request) ?: receive_reply(peer->fd, reply);

	if (!error)
		error = reply->error;
	if (error)
		printf("# %s pid=%ld %s failed: %s\n", peer->role, (long)peer->pid, operation, strerror(error));
	return error;
}

static int control(const struct peer *peer, enum operation operation, const char *name)
{
	struct reply reply;

	return command(peer, (struct request){ .op = operation }, name, &reply);
}

static int check_byte(const struct peer *peer, enum operation operation, unsigned int page,
		      unsigned int byte)
{
	struct reply reply;
	const char *name;

	switch (operation) {
	case GUEST_WRITE: name = "Guest store/readback"; break;
	case GUEST_READ: name = "Guest load"; break;
	case DEVICE_WRITE: name = "device-thread store/readback"; break;
	default: name = "userspace load"; break;
	}
	struct request request = {
		.op = operation, .page = page,
		.value = operation == GUEST_WRITE || operation == DEVICE_WRITE ? byte : 0,
	};
	int error = command(peer, request, name, &reply);

	if (error)
		return error;
	printf("# %s pid=%ld %s page=%u hva=%#" PRIx64 " observed=0x%02x expected=0x%02x\n",
	       peer->role, (long)peer->pid, name, page, DATA_HVA + page * PAGE_BYTES, reply.value, byte);
	return reply.value == byte ? 0 : EPROTO;
}

static int prepare_import(const struct peer *donor, const struct peer *target)
{
	struct reply reply;
	struct request auth = { .op = AUTHORIZE, .value = (unsigned int)target->pid };

	printf("# holding %s pid=%ld for import into %s pid=%ld\n",
	       donor->role, (long)donor->pid, target->role, (long)target->pid);
	return command(donor, auth, "authorize peer", &reply) ?:
	       control(target, RESERVE_RAM, "reserve range");
}

static int import_from(const struct peer *donor, const struct peer *target)
{
	return prepare_import(donor, target) ?: control(target, IMPORT_RAM, "IMPORT");
}

static int trace_write(int trace_dir, const char *file, const char *value)
{
	int fd = openat(trace_dir, file, O_WRONLY | O_CLOEXEC | O_NOFOLLOW | (value ? 0 : O_TRUNC));
	int error = 0;

	if (fd < 0)
		return errno;
	if (value) {
		size_t length = strlen(value);
		ssize_t written = write(fd, value, length);

		if (written < 0 || (size_t)written != length)
			error = written < 0 ? errno : EIO;
	}
	if (close(fd) && !error)
		error = errno;
	return error;
}

static int open_spte_trace(int *trace_dir)
{
	static const char prefix[] = "/sys/kernel/tracing/instances/";
	const char *path = getenv("SMOLVM_COW_TRACE_INSTANCE");
	const char *name;
	struct statfs fs;
	int fd, error;

	if (!path || !*path)
		return 0;
	if (strncmp(path, prefix, sizeof(prefix) - 1))
		return EINVAL;
	name = path + sizeof(prefix) - 1;
	if (!*name || strchr(name, '/') || !strcmp(name, ".") || !strcmp(name, ".."))
		return EINVAL;
	fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return errno;
	error = fstatfs(fd, &fs) ? errno : fs.f_type != TRACEFS_MAGIC ? EINVAL : 0;
	if (error) {
		close(fd);
		return error;
	}
	*trace_dir = fd;
	return trace_write(fd, "tracing_on", "0\n") ?: trace_write(fd, SPTE_EVENT "enable", "1\n");
}

static int close_spte_trace(int trace_dir)
{
	int stop, disable, clear;

	if (trace_dir < 0)
		return 0;
	stop = trace_write(trace_dir, "tracing_on", "0\n");
	disable = trace_write(trace_dir, SPTE_EVENT "enable", "0\n");
	clear = trace_write(trace_dir, "trace", NULL);
	close(trace_dir);
	return stop ?: disable ?: clear;
}

static int begin_spte_window(int trace_dir, const struct peer *peer)
{
	char filter[96];

	if (trace_dir < 0)
		return 0;
	snprintf(filter, sizeof(filter), "gfn == %lu && level == 1 && common_pid == %ld\n",
		 DATA_GPA / PAGE_BYTES, (long)peer->pid);
	return trace_write(trace_dir, "trace", NULL) ?: trace_write(trace_dir, SPTE_EVENT "filter", filter) ?:
	       trace_write(trace_dir, "tracing_on", "1\n");
}

static int read_spte_window(FILE *trace, bool expected_writable)
{
	static const char event[] = " kvm_tdp_mmu_spte_changed: ";
	char line[512];
	bool matched = false, writable = !expected_writable;
	unsigned int lines = 0;

	while (fgets(line, sizeof(line), trace)) {
		unsigned long long gfn, old, new;
		unsigned long kept, written;
		int address_space, level;
		const char *fields;
		bool previously_writable;

		if (++lines > 512 ||
		    (sscanf(line, "# entries-in-buffer/entries-written: %lu/%lu", &kept, &written) == 2 &&
		     kept != written))
			return EOVERFLOW;
		fields = strstr(line, event);
		if (!fields)
			continue;
		if (sscanf(fields + sizeof(event) - 1, "as id %d gfn %llx level %d old_spte %llx new_spte %llx",
			   &address_space, &gfn, &level, &old, &new) != 5)
			return EPROTO;
		if (address_space != 0 || gfn != DATA_GPA / PAGE_BYTES || level != 1)
			continue;
		previously_writable = (old & SPTE_WRITABLE) != 0;
		writable = (new & SPTE_WRITABLE) != 0;
		if (previously_writable != expected_writable && writable == expected_writable)
			matched = true;
	}
	if (ferror(trace))
		return errno ?: EIO;
	return matched && writable == expected_writable ? 0 : ENODATA;
}

static int end_spte_window(int trace_dir, const char *phase, bool writable)
{
	FILE *trace;
	int fd, error;

	if (trace_dir < 0)
		return 0;
	error = trace_write(trace_dir, "tracing_on", "0\n");
	if (error)
		return error;
	fd = openat(trace_dir, "trace", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return errno;
	trace = fdopen(fd, "r");
	if (!trace) {
		error = errno;
		close(fd);
		return error;
	}
	error = read_spte_window(trace, writable);
	fclose(trace);
	if (error)
		printf("# KVM SPTE %s could not prove writable=%d: %s\n", phase, writable, strerror(error));
	else
		printf("# KVM SPTE %s writable=%d\n", phase, writable);
	return error;
}

static int smoke_case(void)
{
	struct peer peer = new_peer("smoke");
	int error = spawn_peer(&peer, -1) ?: control(&peer, PREPARE_RAM, "map RAM") ?:
		    control(&peer, CREATE_VM, "create VM") ?:
		    check_byte(&peer, GUEST_WRITE, 0, 0x19) ?: check_byte(&peer, GUEST_READ, 0, 0x19);
	int cleanup = stop_peer(&peer, !error);

	return error ?: cleanup;
}

static int live_case(void)
{
	struct peer donor = new_peer("live-donor"), child = new_peer("live-child");
	int trace_dir = -1;
	int error = open_spte_trace(&trace_dir);

	if (error)
		printf("# KVM SPTE cannot configure the trace instance: %s\n", strerror(error));
	error = error ?: spawn_peer(&donor, -1) ?: control(&donor, PREPARE_RAM, "map RAM") ?:
		control(&donor, CREATE_VM, "create VM") ?:
		begin_spte_window(trace_dir, &donor) ?: check_byte(&donor, GUEST_WRITE, 0, 0x31) ?:
		end_spte_window(trace_dir, "donor-before-import", true) ?:
		spawn_peer(&child, donor.pidfd) ?: prepare_import(&donor, &child) ?:
		begin_spte_window(trace_dir, &child) ?: control(&child, IMPORT_RAM, "IMPORT") ?:
		end_spte_window(trace_dir, "during-import", false) ?:
		begin_spte_window(trace_dir, &donor) ?: check_byte(&donor, GUEST_WRITE, 0, 0x42) ?:
		end_spte_window(trace_dir, "donor-after-import", true);
	int trace_cleanup = close_spte_trace(trace_dir);

	error = error ?: trace_cleanup ?: control(&child, CREATE_VM, "create VM") ?:
		check_byte(&child, GUEST_READ, 0, 0x31) ?: check_byte(&child, GUEST_WRITE, 0, 0x53) ?:
		check_byte(&donor, GUEST_READ, 0, 0x42);
	int child_cleanup = stop_peer(&child, !error);
	int donor_cleanup = stop_peer(&donor, !error);

	return error ?: child_cleanup ?: donor_cleanup;
}

static int readonly_case(void)
{
	struct peer anchor = new_peer("anchor"), child = new_peer("anchor-child");
	struct peer reader = new_peer("anchor-reader");
	int error = spawn_peer(&anchor, -1) ?: control(&anchor, PREPARE_RAM, "map RAM") ?:
		    check_byte(&anchor, DEVICE_WRITE, 0, 0x65) ?:
		    control(&anchor, PROTECT_RO, "protect anchor read-only") ?:
		    control(&anchor, CHECK_RO, "check anchor read-only") ?:
		    spawn_peer(&child, anchor.pidfd) ?: import_from(&anchor, &child) ?:
		    control(&child, CHECK_RO, "check imported read-only range") ?:
		    spawn_peer(&reader, anchor.pidfd) ?: import_from(&anchor, &reader) ?:
		    control(&reader, CHECK_RO, "check reader's imported read-only range") ?:
		    control(&child, PROTECT_RW, "make imported memory writable") ?:
		    control(&child, CREATE_VM, "create VM") ?: check_byte(&child, GUEST_READ, 0, 0x65) ?:
		    check_byte(&child, GUEST_WRITE, 0, 0x76) ?:
		    check_byte(&anchor, HOST_READ, 0, 0x65) ?: check_byte(&reader, HOST_READ, 0, 0x65) ?:
		    control(&reader, PROTECT_RW, "make reader's memory writable") ?:
		    control(&reader, CREATE_VM, "create reader VM") ?: check_byte(&reader, GUEST_READ, 0, 0x65);
	int reader_cleanup = stop_peer(&reader, !error);
	int child_cleanup = stop_peer(&child, !error);
	int anchor_cleanup = stop_peer(&anchor, !error);

	return error ?: reader_cleanup ?: child_cleanup ?: anchor_cleanup;
}

static int lineage_case(void)
{
	struct peer source = new_peer("lineage-source"), child = new_peer("lineage-child");
	struct peer grandchild = new_peer("lineage-grandchild");
	int error = spawn_peer(&source, -1) ?: control(&source, PREPARE_RAM, "map RAM") ?:
		    control(&source, CREATE_VM, "create VM") ?:
		    check_byte(&source, GUEST_WRITE, 0, 0x87) ?: check_byte(&source, GUEST_WRITE, 1, 0x88) ?:
		    spawn_peer(&child, source.pidfd) ?: import_from(&source, &child) ?:
		    control(&child, CREATE_VM, "create VM") ?:
		    check_byte(&source, DEVICE_WRITE, 1, 0x98) ?: check_byte(&source, GUEST_READ, 1, 0x98) ?:
		    stop_peer(&source, true) ?:
		    check_byte(&child, GUEST_READ, 1, 0x88) ?: check_byte(&child, GUEST_WRITE, 0, 0xa7) ?:
		    spawn_peer(&grandchild, child.pidfd) ?: import_from(&child, &grandchild) ?:
		    control(&grandchild, CREATE_VM, "create VM") ?:
		    check_byte(&child, GUEST_WRITE, 0, 0xb7) ?:
		    check_byte(&grandchild, GUEST_READ, 0, 0xa7) ?: check_byte(&grandchild, GUEST_READ, 1, 0x88) ?:
		    check_byte(&grandchild, GUEST_WRITE, 0, 0xc7) ?: check_byte(&child, GUEST_READ, 0, 0xb7);
	int grandchild_cleanup = stop_peer(&grandchild, !error);
	int child_cleanup = stop_peer(&child, !error);
	int source_cleanup = stop_peer(&source, !error);

	return error ?: grandchild_cleanup ?: child_cleanup ?: source_cleanup;
}

static int readonly_exit_case(void)
{
	const unsigned int page = 1, original = 0xd1;
	struct peer anchor = new_peer("exit-anchor"), writer = new_peer("exit-writer");
	struct peer survivor = new_peer("exit-survivor");
	int error = spawn_peer(&anchor, -1) ?: control(&anchor, PREPARE_RAM, "map RAM") ?:
		    check_byte(&anchor, DEVICE_WRITE, page, original) ?:
		    control(&anchor, PROTECT_RO, "protect anchor read-only") ?:
		    control(&anchor, CHECK_RO, "check anchor read-only") ?:
		    spawn_peer(&writer, anchor.pidfd) ?: import_from(&anchor, &writer) ?:
		    control(&writer, CHECK_RO, "check imported read-only range") ?:
		    spawn_peer(&survivor, anchor.pidfd) ?: import_from(&anchor, &survivor) ?:
		    control(&survivor, CHECK_RO, "check imported read-only range");

	error = error ?: control(&writer, PROTECT_RW, "make imported memory writable") ?:
		control(&writer, CREATE_VM, "create VM") ?:
		control(&survivor, PROTECT_RW, "make imported memory writable") ?:
		control(&survivor, CREATE_VM, "create VM");
	/* Reap the anchor before either vCPU's first run. */
	error = error ?: stop_peer(&anchor, true) ?:
		check_byte(&writer, GUEST_READ, page, original) ?:
		check_byte(&survivor, GUEST_READ, page, original) ?:
		check_byte(&writer, GUEST_WRITE, page, 0xd2) ?:
		check_byte(&survivor, GUEST_READ, page, original) ?:
		check_byte(&survivor, GUEST_WRITE, page, 0xd3) ?:
		check_byte(&writer, GUEST_READ, page, 0xd2);
	error = error ?: stop_peer(&writer, true) ?:
		check_byte(&survivor, GUEST_READ, page, 0xd3) ?:
		check_byte(&survivor, GUEST_WRITE, page, 0xd4);
	int survivor_cleanup = stop_peer(&survivor, !error);
	int writer_cleanup = stop_peer(&writer, !error);
	int anchor_cleanup = stop_peer(&anchor, !error);

	return error ?: survivor_cleanup ?: writer_cleanup ?: anchor_cleanup;
}

static void tap(const char *name, int error, const char *skip)
{
	printf("%s %u - %s", error ? "not ok" : "ok", ++tap_count, name);
	if (error)
		printf(" # %s", strerror(error));
	else if (skip)
		printf(" # SKIP %s", skip);
	putchar('\n');
	tap_failed += error != 0;
}

static int read_fd(const char *text, int minimum)
{
	char *end;
	long fd;

	errno = 0;
	fd = strtol(text, &end, 10);
	return errno || end == text || *end || fd < minimum || fd > INT_MAX ? -2 : (int)fd;
}

int main(int argc, char **argv)
{
	static const char *const smoke_name = "KVM smoke creates an independent VM, vCPU and writable memslot";
	static const char *const query_name = "QUERY matches the discovered strict 4 KiB CoW ABI";
	static const char *const live_name = "live donor keeps its VM and writable memslot across isolated Guest writes";
	static const char *const readonly_name = "read-only anchor and second reader preserve data after child KVM write";
	static const char *const lineage_name = "device-thread store, source exit and grandchild import preserve isolation";
	static const char *const readonly_exit_name = "read-only anchor exit preserves both cold Guest imports and independent writes";
	struct smolvm_cow_query_v1 query;
	const char *skip = NULL;
	long nr;
	int error, kvm, version;
	bool smoke_only = argc == 2 && !strcmp(argv[1], "--smoke");

	if (argc == 5 && !strcmp(argv[1], "--internal-peer")) {
		int fd = read_fd(argv[2], 0);
		int donor_fd = read_fd(argv[3], -1);

		return fd < 0 || donor_fd < -1 || fd == donor_fd ? 1 : peer_main(fd, donor_fd, argv[4]);
	}
	if (argc != 1 && !smoke_only) {
		fprintf(stderr, "Usage: %s [--smoke]\n", argv[0]);
		return 2;
	}
	self = argv[0];
	setvbuf(stdout, NULL, _IOLBF, 0);
	puts("TAP version 13");
	kvm = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (kvm < 0) {
		error = errno;
		if (error == ENOENT || error == ENODEV || error == ENXIO || error == EPERM || error == EACCES) {
			printf("1..0 # SKIP /dev/kvm unavailable: %s\n", strerror(error));
			return KSFT_SKIP;
		}
		tap(smoke_name, error, NULL);
		puts("1..1");
		return 1;
	}
	version = ioctl(kvm, KVM_GET_API_VERSION, 0UL);
	error = version == KVM_API_VERSION ? 0 : version < 0 ? errno : EPROTO;
	close(kvm);
	if (!error) {
		printf("# KVM API version=%d\n", version);
		error = smoke_case();
	}
	tap(smoke_name, error, NULL);
	if (error || smoke_only) {
		puts("1..1");
		return error ? 1 : 0;
	}

	error = query_cow(&nr, &query);
	if (error == -KSFT_SKIP)
		skip = "no matching genuine CoW ABI in sysfs";
	else if (error)
		skip = "CoW QUERY failed";
	else
		printf("# QUERY abi=%s nr=%ld features=%#x page_size=%u\n", SMOLVM_COW_ABI_ID,
		       nr, query.features, query.page_size);
	tap(query_name, error > 0 ? error : 0, error == -KSFT_SKIP ? skip : NULL);
	tap(live_name, skip ? 0 : live_case(), skip);
	tap(readonly_name, skip ? 0 : readonly_case(), skip);
	tap(lineage_name, skip ? 0 : lineage_case(), skip);
	tap(readonly_exit_name, skip ? 0 : readonly_exit_case(), skip);
	printf("1..%u\n", tap_count);
	return tap_failed ? 1 : skip ? KSFT_SKIP : 0;
}
