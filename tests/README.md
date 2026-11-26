# K1 kernel CoW selftest

Build from the kernel patch repository after the canonical UAPI header is present.

```sh
make -C tests
file tests/build/smolvm-cow-k1
```

The default binary is statically linked. For an initramfs, copy it to
`/bin/cow-selftest`, mount procfs and sysfs, and execute it by its absolute path.

```sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
/bin/cow-selftest
```

No shell, coreutils, dynamic loader, or additional executables are required
after these mounts. The single binary re-executes itself for each pair of
test processes. Run as initramfs root so the permission test can remove the
requester's credentials and the kernel can admit the other peer cases.
The runner returns 0 on success, 1 on failure, and 4 when the ABI is absent
or does not match. Output is TAP 13.

The harness first reads the genuine sysfs marker
`/sys/kernel/smolvm_cow/abi`. It requires the matching ABI ID, SHA-256
of the UAPI header, and native syscall number used at build time. After
the match it uses the published syscall number to issue QUERY. A stock
kernel should report SKIP before issuing any private syscall.

The default invocation runs the portable K1 cases below. The disposable extended profile supplies swap, NUMA placement and a dedicated memory cgroup for `--extended-mm`. The separate `smolvm-cow-kvm` executable exercises Guest writers through the candidate kernel's KVM device. [Extended memory tests](README-mm.md) · [KVM tests](README-kvm.md)

| Case | Evidence |
| --- | --- |
| QUERY | The exact length returns the v1 layout and overwrites the reserved output with zeroes. One byte short returns `EINVAL` and one byte over returns `E2BIG`. Both errors leave the sentinel bytes intact. |
| C01 | Independently exec'd peers import at the same HVA and preserve writes in both directions. TAP diagnostics record both peer PIDs, the HVA, and the byte values read and written. Before either peer writes, each must report 16 KiB shared in the exact VMA, as measured by `Shared_Clean` plus `Shared_Dirty` in `smaps`. The sharing case is skipped if both peers lack `smaps`. |
| C02 | The target reads a previously untouched page after the source unmaps it and exits. The retained pidfd fails a fresh import. |
| C03 | An occupied destination, same-mm import, partial range, unknown flags, and bad pointer are rejected. Each nonzero IMPORT reserved word yields `EINVAL` and leaves the same `PROT_NONE` VMA without resident pages, as checked with `mincore`. A valid IMPORT into that placeholder then yields the original bytes in both peers. A sibling without credentials cannot import the source. A shared gate starts reciprocal requests concurrently with a bounded wait. |
| C04 | An available io_uring registered buffer pins the source's last page. The kernel refuses strict import, leaves the original PROT_NONE destination empty, and permits import after unpinning. When enabled, per-task fail-nth must yield ENOMEM while leaving the source and destination intact. A subsequent clean import must succeed. The signal case imports 64 MiB, sends SIGKILL only to the owned destination after its page tables grow, and counts only a traced IMPORT exit with EINTR. It then confirms source writes and a clean import into a fresh destination. Missed or unavailable in-flight evidence is reported as skipped. |
| C06 | Shared and established THP mappings are rejected. The source `maps` must show `rw-s` for the shared VMA. When `smaps` is available, it must show 2048 KiB `AnonHugePages` for the THP VMA. The source zero-page case writes page 0 and reads page 2, then requires `mincore` residency of `1,0,1,0` and 4 KiB `Anonymous` in `smaps` when available. Unpopulated holes, shared zero pages, and repeated anonymous imports preserve isolation. For a read-only donor, the target starts as `r--p` and a userspace store raises `SIGSEGV` with `SEGV_ACCERR`. After `mprotect(PROT_READ \| PROT_WRITE)`, the same target address takes a private write and the donor retains its original value. THP establishment is skipped when unavailable. Swap, migration, and forced reclaim are reported as skipped. |

`UAPI_DIR` can point at a coordinated header directory during parallel
development. `SYSCALL_SOURCE` can point to the actual native x86_64 syscall
table in the build tree. It defaults to the UAPI patch’s table row. `BUILD_DIR` selects the output directory. `STATIC=0` supports
a local dynamic build on toolchains without static libraries.


The allocation test arms only the import child's
[`/proc/self/fail-nth`](https://docs.kernel.org/fault-injection/fault-injection.html#proc-entries).
It reports coverage only when the kernel consumes the injection and IMPORT
returns `ENOMEM`. Use the disposable selftest guest's fault configuration
to admit normal GFP allocation sites. No global failure probability is set
by the harness.


The signal test keeps at most two exec peers alive at once. Its parent
observes the destination's `VmPTE`, sends the signal by pidfd, and verifies
the x86_64 IMPORT syscall number and `-EINTR` return at `PTRACE_EVENT_EXIT`.
TAP diagnostics record the observed registers and each matched negative
syscall result. The threshold exceeds the initial upper-level page table
allocations. A kill after syscall success does not count. It does not
distinguish individual PTE rollback stages or validate a KVM writer.
