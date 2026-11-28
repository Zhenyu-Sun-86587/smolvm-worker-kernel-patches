/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_SMOLVM_COW_H
#define _UAPI_LINUX_SMOLVM_COW_H

#include <linux/types.h>

#define SMOLVM_COW_ABI_ID "smolvm_cow_v1"
#define SMOLVM_COW_ABI_VERSION 1U

#define SMOLVM_COW_OP_QUERY 0U
#define SMOLVM_COW_OP_IMPORT 1U

#define SMOLVM_COW_FEAT_STRICT_NO_COPY (1U << 0)
#define SMOLVM_COW_FEAT_ANON_4K        (1U << 1)

/*
 * Both operations take the exact sizeof their respective v1 object.
 *
 * QUERY writes this object and returns 0. The kernel zeroes reserved fields.
 * The features describe the ABI, not the suitability of any particular VMA.
 */
struct smolvm_cow_query_v1 {
	__u32 abi_version;
	__u32 features;
	__u32 import_size;
	__u32 page_size;
	__u64 reserved[4];
};

/*
 * IMPORT targets the caller's mm and uses the same page-aligned user address
 * in the source process and destination. The source process must stay held
 * throughout the import. Userspace must hold it before making this call.
 *
 * v1 never copies RAM data during import. Flags and reserved fields must be
 * zero. An ineligible mapping or page fails the operation. Success returns 0
 * without an output copy to userspace.
 */
struct smolvm_cow_import_args_v1 {
	__s32 src_pidfd;
	__u32 flags;
	__u64 addr;
	__u64 len;
	__u64 reserved[4];
};

#endif /* _UAPI_LINUX_SMOLVM_COW_H */
