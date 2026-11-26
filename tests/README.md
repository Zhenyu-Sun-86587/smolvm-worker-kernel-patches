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
of the UAPI header, and native syscall number used at build time. Only after the match does it use the
published syscall number to issue QUERY. A stock kernel should report
SKIP before issuing any private syscall.

| Case | Evidence |
| --- | --- |
| C01 | Independently exec'd peers import the same HVA and preserve writes in both directions. When proc smaps is available, the target reports the four initially shared dirty pages before the writes. |
| C02 | The target reads a previously untouched page after the source unmaps it and exits. The retained pidfd fails a fresh import. |
| C03 | An occupied destination, same-mm import, partial range, unknown flags, and bad pointer are rejected. A sibling without credentials cannot import the source. A shared gate starts reciprocal requests concurrently with a bounded wait. |
| C04 | An available io_uring registered buffer pins the source's last page. The kernel refuses strict import, leaves the original PROT_NONE destination empty, and permits import after unpinning. When enabled, per-task fail-nth must yield ENOMEM while leaving the source and destination intact. A subsequent clean import must succeed. The signal case imports 64 MiB, sends SIGKILL only to the owned destination after its page tables grow, and counts only a traced IMPORT exit with EINTR. It then confirms source writes and a clean import into a fresh destination. Missed or unavailable in-flight evidence is reported as skipped. |
| C06 | Shared and established THP mappings are rejected. Unpopulated holes, shared zero pages, and repeated anonymous imports preserve isolation. THP establishment is skipped when unavailable. Swap, migration, and forced reclaim are reported as skipped. |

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
the x86_64 syscall number and return value at a ptrace exit stop. The
threshold exceeds the initial upper-level page table allocations. A kill
after syscall success does not count. It does not distinguish individual
PTE rollback stages or validate a KVM writer.
