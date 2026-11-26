# Standalone kernel CoW KVM selftest

Build the static x86-64 binary using the same UAPI header and syscall
table as the candidate kernel.

```sh
make -C tests BUILD_DIR=/tmp/cow-tools SYSCALL_SOURCE=/path/to/kernel/arch/x86/entry/syscalls/syscall_64.tbl
/tmp/cow-tools/smolvm-cow-kvm
```

Run in the disposable candidate guest with genuine sysfs, procfs and a
working `/dev/kvm`. `smolvm-cow-kvm --smoke` checks `KVM_GET_API_VERSION`,
creates a VM and vCPU, and verifies a Guest store and load via `KVM_RUN`.
It can run on a kernel without the CoW ABI. The full run returns 0 when
all six TAP cases pass, 1 on failure, and 4 when KVM or the ABI is absent.

The full run discovers the CoW ABI from sysfs and checks QUERY before
IMPORT. Each peer execs the test binary. The controller holds each donor
at the end of a command, arranges authorization for exactly the importer,
and passes only that donor's pidfd. Each Guest has its own VM, vCPU, code
slot and writable data slot. The payload reports a byte via a checked
`KVM_EXIT_IO` and completes that exit in a second `KVM_RUN` ending at HLT.

- In the live donor case, the source Guest writes the data page before
  IMPORT. It writes the same page again using its existing VM, vCPU and
  slot. The child Guest reads the original value, then writes its own
  value. The donor Guest still reads the donor's second value.
- The read-only anchor case imports into two independent peers and
  checks both mappings are read-only. The child enables writes with
  `mprotect` and writes via its Guest. The anchor and second reader
  retain the original value, also checked from a separate reader Guest.
- The lifetime case checks a userspace device thread's write to a
  still-shared page, a cold read after the source VM closes and exits,
  and independent writes after a further import into a grandchild.
- The read-only anchor exit case imports into two peers and reaps the
  anchor before either Guest runs. Both Guests first load the original
  byte. Each Guest writes its own value and the other Guest's value
  persists. After the first writer closes its VM and exits, the survivor
  reads its own value and writes a new one.

TAP diagnostics report exec PIDs, VM and vCPU lifetimes, mapped
addresses, and observed and expected values. Peer requests and reaping
have finite deadlines.

To require direct SPTE coverage, mount tracefs in the disposable
candidate guest at `/sys/kernel/tracing`, create a dedicated instance,
and set `SMOLVM_COW_TRACE_INSTANCE` to its absolute path, for example
`/sys/kernel/tracing/instances/smolvm-cow`. The live donor case enables
`kvmmmu:kvm_tdp_mmu_spte_changed` in that instance. It takes three
separate trace snapshots, limited to GFN 4, level 1 and the PID acting
in each snapshot. It requires the write-bit changes `0 -> 1` on the
donor's first store, `1 -> 0` in the importer, and `0 -> 1` on the
donor's next store. The donor's VM and memslot stay open throughout.
The harness clears the instance and prints only the verified permissions.
A missing witness fails the live donor case and leaves the TAP plan at
six tests. The trace setting has no effect on `--smoke`.
