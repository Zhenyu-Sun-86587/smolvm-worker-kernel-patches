# smolvm Worker kernel CoW import

This independent patch repository targets the x86-64 Linux Worker. It carries the first-stage kernel primitive from the November 26 smolvm plan. The patch series, static userspace harness and boot scripts can be used together without a platform checkout.

## Kernel source

The base is Linux **v6.18.65**, commit `4700e3adf3b24b39dd4929e9c6d62811ba3ccea8`. The SHA-256 of the upstream release archive is `c92606f956f09dc50b5a0e2af9e86763fce27ada1647de97f8d1ac8cfc95801d`. The preparation script verifies the archive and applies the patches in order. [Upstream tag](https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git/tag/?h=v6.18.65) · [Release archive](https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.65.tar.xz) · [Upstream checksums](https://cdn.kernel.org/pub/linux/kernel/v6.x/sha256sums.asc)

`CONFIG_SMOLVM_COW_IMPORT` is a downstream option for the native x86-64 ABI. The kernel exposes its ABI ID, syscall number and UAPI header digest under `/sys/kernel/smolvm_cow/abi`. Userspace verifies the marker against the kernel bundle before issuing QUERY. On an ordinary kernel the selftest reports a skip without issuing the private syscall.

IMPORT takes a pidfd and a page-aligned range. The destination process reserves the whole range at the same address as the source before the call. The caller must coordinate a held source for a consistent application snapshot. Permission checks and write isolation belong to the kernel. K1 covers a private anonymous 4 KiB-page profile. A complete VM fork also requires a held capture of CPU, devices and disks, a separate KVM instance and the existing identity and lifecycle gates.

## Building an isolated K1 kernel

Use a Linux x86-64 build environment with the standard kernel build dependencies, a C compiler with static libc, cpio, gzip, a static BusyBox and QEMU system emulation. Run in a writable build directory with the archive available locally.

```sh
repo=/path/to/linux-patches
"$repo/scripts/prepare-kernel" linux-6.18.65.tar.xz "$PWD/linux"
"$repo/scripts/build-kernel" "$PWD/linux" "$PWD/objects"
```

The compact configuration in `configs/k1-x86_64.config` is for the serial-console selftest kernel. The build defaults to two jobs. The build writes the image to `objects/arch/x86/boot/bzImage` and the resolved configuration to `objects/.config`. Shared development machines use their existing heavy-build lock for kernel compilation and boot experiments.

Build the userspace harness against the native syscall table in the prepared tree. Boot the candidate and package the exact build using the following commands.

```sh
make -C "$repo/tests" BUILD_DIR="$PWD/tools" SYSCALL_SOURCE="$PWD/linux/arch/x86/entry/syscalls/syscall_64.tbl"
"$repo/scripts/run-k1" objects/arch/x86/boot/bzImage tools/smolvm-cow-k1 k1-serial.log
"$repo/scripts/package-k1" linux objects smolvm-kernel-k1.tar.gz
```

The kernel bundle contains its resolved configuration, ABI record, UAPI header, both downstream patches, upstream base identifier, and individual SHA-256 hashes. The test runner takes the image, static selftest executable and serial-log path. It boots QEMU in software emulation with two virtual CPUs and a private initramfs. It terminates after the guest reports its test status and powers down. Use `QEMU`, `QEMU_BIOS`, `QEMU_DATA` and `BUSYBOX` to select tools outside the usual system locations.

The runner checks the numbered TAP results and plan in the serial log. A skipped sharing, pin, allocation-failure or signal test fails K1 acceptance. The runner permits an unavailable THP mapping and the explicitly deferred swap, migration and reclaim case, and reports the number skipped.

## Running standalone memory and KVM tests

The extended kernel boots in a disposable QEMU VM. The memory suite uses software emulation, two NUMA nodes and a guest-local zram swap device. The KVM suite needs a host process with access to `/dev/kvm` and nested virtualization enabled. Its runner starts QEMU with hardware acceleration and exposes the host CPU to the candidate. Inside that candidate, separately exec'd processes create their own VMs and run x86 Guest instructions.

From the same build directory, use a fresh kernel output directory for this profile. Each runner takes the static binary for its suite and writes the full guest console to the specified file.

```sh
"$repo/scripts/build-kernel" "$PWD/linux" "$PWD/objects-extended" extended
make -C "$repo/tests" BUILD_DIR="$PWD/tools-extended" SYSCALL_SOURCE="$PWD/linux/arch/x86/entry/syscalls/syscall_64.tbl"
image="$PWD/objects-extended/arch/x86/boot/bzImage"
"$repo/scripts/run-extended" mm "$image" tools-extended/smolvm-cow-k1 mm-serial.log
"$repo/scripts/run-extended" kvm "$image" tools-extended/smolvm-cow-kvm kvm-serial.log
"$repo/scripts/package-kernel" extended linux objects-extended smolvm-kernel-extended.tar.gz
```

The memory cases check what was swapped, reclaimed, migrated or rejected. The KVM cases check source and child Guest stores, a read-only anchor with two readers, a device-thread store and source exit. [Memory test details](tests/README-mm.md) · [KVM test details](tests/README-kvm.md)

The isolated Runtime bootstrap experiment uses the `worker` build profile.
It adds seccomp filtering to the extended test kernel so the target VMM can
deny the private CoW syscall after import. Build it with a separate output
directory using `scripts/build-kernel <linux> <objects-worker> worker`. This
is a serial-console test kernel for the disposable Worker fixture. Package its
image, config, ABI and checksums with
`scripts/package-kernel worker <linux> <objects-worker> <bundle.tar.gz>`.

## Verification boundary

The November 26 K1 candidate passed all required tests on two independent QEMU TCG boots. Both runs recorded 18 passes and one grouped skip for swap, migration and forced reclaim. The report includes the raw serial captures, TAP and artifact checksums. [K1 acceptance record](evidence/k1-2026-11-26/README.md)

The extended candidate passed 23 memory cases on each of two TCG boots and 5 Guest-writer cases on each of two nested AMD KVM boots. The KVM traces record the source writable SPTE before import, its invalidation during import and its restoration on a private Guest write. Read-only anchor isolation, swapped-page rejection, shared-page reclaim and completed NUMA migration have runtime evidence. [Standalone memory and KVM acceptance record](evidence/standalone-2026-11-26/README.md)

With the read-only anchor exit case added, all six KVM tests passed on each of two nested AMD KVM boots. Both Guests first accessed the imported page after the anchor exited, then wrote independently. The surviving Guest kept reading and writing after the first writer exited. [Read-only anchor exit acceptance record](evidence/anchor-exit-2026-11-26/README.md)

VMM held capture, full CPU, device and disk restore, anchor lifecycle, performance and Worker rollback have separate acceptance criteria.

## Disk-bootable Worker canary

The `canary` profile adds built-in ext4, virtio storage, networking and cgroup support to the instrumented Worker test kernel. Build the same pinned source with `scripts/build-kernel <prepared-tree> <build-dir> canary`, then run `scripts/package-canary-deb <prepared-tree> <build-dir> <new-package.deb>`. The Debian package contains versioned files under /boot and an ABI, license, config and patch manifest under /usr/lib/smolvm-kernel. Boot selection stays with the operator.

On a dedicated x86 lab host, `scripts/run-canary-rollback <canary.deb> <distribution-bzImage> <distribution-release> <static-cow-kvm> <static-worker-vmm> <new-output-dir>` installs the package into a scratch ext4 filesystem, boots the canary once via GRUB and then boots the distribution kernel from that disk. Supply matching stock modules, GRUB PC tooling, genisoimage, a static BusyBox, and QEMU with nested KVM. The final two arguments before the output directory are the standalone KVM selftest and the paired libkrun Worker harness with its cross-UID mode. [Serial logs and input hashes](evidence/canary-2026-11-27/README.md)
