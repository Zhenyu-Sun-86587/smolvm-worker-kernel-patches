# smolvm Worker Linux kernel patches

This repository provides the Worker host-kernel patch set for the smolvm copy-on-write import ABI on x86-64. The patches target Linux `v6.18.65` at upstream commit `4700e3adf3b24b39dd4929e9c6d62811ba3ccea8`. The source files are byte-for-byte copies from project revision `a4f76364095f63712299dd65603130c83d17ec14`.

The patches are listed in application order, followed by the matching UAPI header.

| Source | SHA-256 |
| --- | --- |
| [`patches/0001-smolvm-cow-uapi.patch`](patches/0001-smolvm-cow-uapi.patch) | `0e4a07ef3e2c438a8e9392e5ac721f2c0b6ffad9d162aeb82f245fac4b16e3e2` |
| [`patches/0002-smolvm-cow-mm.patch`](patches/0002-smolvm-cow-mm.patch) | `f565c6a189cf37cca86b6839d51ea276df507ce374fdb02ab226d8cc2b992882` |
| [`uapi/linux/smolvm_cow.h`](uapi/linux/smolvm_cow.h) | `03e38c51fd9ac381993e22a9e9116060a0d867f39da57de3b717a2c6fa3a37a2` |

These files are intended for source review of the Worker kernel changes. The caller-side Runtime, the VMM, and the Guest kernel have their own source trees.

The files retain their original license notices. The Linux kernel copyright and license texts accompany this copy. [COPYING](COPYING) · [GPL-2.0](LICENSES/preferred/GPL-2.0) · [Linux syscall note](LICENSES/exceptions/Linux-syscall-note)
