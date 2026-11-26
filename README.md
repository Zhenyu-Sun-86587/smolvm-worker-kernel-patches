# smolvm Worker kernel CoW import

This independent patch repository targets the x86-64 Linux Worker. It carries the first-stage kernel primitive from the November 26 smolvm plan. The standard kernel and existing Native runtime remain usable independently.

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

The compact configuration in `configs/k1-x86_64.config` is for the serial-console selftest kernel. The build defaults to two jobs. The image is `objects/arch/x86/boot/bzImage`; the resolved configuration is `objects/.config`. Shared development machines use their existing heavy-build lock for kernel compilation and boot experiments.

`scripts/run-k1` takes the image, static selftest executable and serial-log path. It boots QEMU in software emulation with two virtual CPUs and a private initramfs. It terminates after the guest reports its test status and powers down. Use `QEMU`, `QEMU_BIOS`, `QEMU_DATA` and `BUSYBOX` to select tools outside the usual system locations.

## Verification boundary

The serial log records whether the patched kernel actually booted and which page-isolation tests ran. Nested KVM guest write isolation, VMM held-capture integration, anchors, durable restore, performance and Worker rollback have separate acceptance criteria. Worker installation and bootloader changes are outside the build and selftest scripts.
