// SPDX-License-Identifier: GPL-2.0-only
#ifndef SMOLVM_TEST_COW_ABI_H
#define SMOLVM_TEST_COW_ABI_H

#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <linux/smolvm_cow.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statfs.h>
#include <unistd.h>

#define ABI_PATH "/sys/kernel/smolvm_cow/abi"

static inline bool cow_abi_discover(long *nr)
{
	static const char prefix[] = "abi_id=" SMOLVM_COW_ABI_ID "\nsyscall_nr=";
	static const char suffix[] = "\nlayout_sha256=" COW_UAPI_SHA "\n";
	struct statfs fs;
	char marker[256], *end, *number;
	ssize_t size;
	int fd;
	long syscall_nr;
	bool ok = false;

	fd = open(ABI_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return false;
	if (fstatfs(fd, &fs) || fs.f_type != SYSFS_MAGIC)
		goto done;
	size = read(fd, marker, sizeof(marker) - 1);
	if (size <= 0 || size == (ssize_t)(sizeof(marker) - 1))
		goto done;
	marker[size] = '\0';
	if (strncmp(marker, prefix, sizeof(prefix) - 1))
		goto done;
	number = marker + sizeof(prefix) - 1;
	if (*number < '1' || *number > '9')
		goto done;
	errno = 0;
	syscall_nr = strtol(number, &end, 10);
	ok = !errno && syscall_nr == COW_EXPECTED_NR && !strcmp(end, suffix);
	if (ok)
		*nr = syscall_nr;
done:
	close(fd);
	return ok;
}

#endif
