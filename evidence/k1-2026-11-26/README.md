# K1 验收记录 · 2026-11-26

Linux `6.18.65-smolvm-cow-k1` 在 QEMU TCG 中完成两次独立冷启动。每次均为 **18 PASS、0 FAIL、1 SKIP**，客户机报告 `SMOLVM_COW_K1_TAINTED=0`、`SMOLVM_COW_K1_RESULT=0`，随后通过 ACPI S5 关机，宿主侧运行器返回 0。

| 运行 | UTC | C01 源 / 目标 PID | C04 中断时目标 VmPTE 增量 | 完整串口 |
| --- | --- | --- | --- | --- |
| 首次正式验收 | 12:20:57–12:21:00 | 44 / 45 | 32 KiB | [serial.log.gz](serial.log.gz) |
| 冷启动复验 | 12:21:00–12:21:03 | 44 / 46 | 24 KiB | [repeat-serial.log.gz](repeat-serial.log.gz) |

两份压缩日志解压后保留原始串口字节。首次正式验收的 TAP 单独保存，包含断言和用户态诊断。内核的故障注入调用栈可在完整串口中查看。[selftest.tap](selftest.tap)

## 逐项结果

两次正式运行的 19 项结果一致。表内的 PID 和字节观测取自首次正式验收。

| TAP | 结果 | 验证及观测 |
| --- | --- | --- |
| 1 | PASS | sysfs ABI ID、编号和头文件摘要匹配。QUERY 返回 v1、严格 CoW 和匿名 4 KiB 能力、56 字节 IMPORT 结构、4096 字节页大小，QUERY 的保留输出全零。 |
| 2 | PASS | 47 字节 QUERY 返回 `EINVAL`，哨兵缓冲区逐字节保持原值。 |
| 3 | PASS | 49 字节 QUERY 返回 `E2BIG`，哨兵缓冲区逐字节保持原值。 |
| 4 | PASS | 两个分别 exec 的进程在 `0x4000000000` 导入 4 个 4 KiB 页。写入前两端各自的 smaps 均显示 16 KiB 共享。 |
| 5 | PASS | 源将第 0 页写为 `0x41`，目标读到 `0x29`。目标将第 1 页写为 `0x42`，源读到 `0x54`。再交换写入顺序，两端仍各自保留写入值。 |
| 6 | PASS | 源解除映射并退出后，目标首次读第 3 页得到 `0xd1`，随后写入并读回 `0xa7`。持有的旧 pidfd 再次 IMPORT 返回 `ESRCH`。 |
| 7 | PASS | 已占用目标返回 `EEXIST`，原字节为 `0x51`。同一 mm、部分区间、非法 flags 均返回 `EINVAL`，坏指针返回 `EFAULT`，随后有效导入成功。 |
| 8 | PASS | 逐一设置四个 IMPORT 保留字段均得到 `EINVAL`。每次拒绝后同一占位 VMA 仍为 `---p` 且无驻留页，原占位区重试成功，四页内容与源一致。 |
| 9 | PASS | 源设为不可转储。请求进程降至 UID/GID 65534 并清除能力后，持源 pidfd 返回 `EACCES`，目标区为空，源字节正确。 |
| 10 | PASS | eventfd 同时释放两个反向 IMPORT。双方分别导入对方的区间，并在有界等待内读到 `0x83`。 |
| 11 | PASS | io_uring 注册源的最后一页用于固定缓冲区。IMPORT 返回 `EBUSY`，原占位区无驻留页。源首尾值正确，解除 pin 后同一占位区导入成功。 |
| 12 | PASS | 目标进程的 `fail-nth=2` 在 `anon_vma_fork` 消耗 failslab 注入，IMPORT 返回 `ENOMEM`。源首尾值正确，原占位区为空且重试成功。 |
| 13 | PASS | 64 MiB 导入期间，目标页表增长后对该目标发送 SIGKILL。两次退出跟踪都观测到 syscall 500 返回 `-4`（`EINTR`）。源的首、中、尾页读值正确，源可继续写，新的目标独立 exec 后重新导入且可私写。 |
| 14 | PASS | 源的 `rw-s` 共享映射返回 `EOPNOTSUPP`，目标为空，源保留原值。 |
| 15 | PASS | smaps 确认为 `AnonHugePages=2048 KiB` 的源 THP，导入返回 `EOPNOTSUPP`，目标为空。 |
| 16 | PASS | 源四页 mincore 位图为 `1,0,1,0`，smaps 的 `Anonymous=4 KiB`。目标在已读零页写 `0xb1` 后源读零，源在原空洞写 `0xb2` 后目标读零。 |
| 17 | PASS | 两个 mm 交替进行 8 轮递归导入，逐轮核对继承值和私写值 `0x61` 至 `0x68`。 |
| 18 | PASS | 从只读源导入后，目标是 `r--p`，直接写入触发 `SIGSEGV/SEGV_ACCERR`。目标经普通 `mprotect(RW)` 后写入并读回 `0x92`，源读到 `0x29`。 |
| 19 | SKIP | swap、迁移、强制回收共用一条 TAP，覆盖范围见下表。 |

| 场景 | 覆盖情况 |
| --- | --- |
| swap | SKIP。测试内核关闭了块层，客户机使用 initramfs，没有 swap 设备。 |
| 迁移 | SKIP。配置启用 `CONFIG_MIGRATION`，本次用例没有强制触发迁移条目。 |
| 内存回收 | SKIP。自测验证任务级分配失败，强制 reclaim 和回收后的重新访问待测。 |
| 只读 anchor 的 KVM 写入 | 待 K2。第 18 项验证了用户态写。真实 Guest 经 KVM 写入和已有可写 SPTE 的失效仍需独立验证。 |

## 构建与交付校验

交接包的七项 SHA-256 与 Git bundle 均校验通过。恢复分支为 `feat/kernel-cow-v1`，交接头为 `570382212cc0f46dfdd45412f5fe146d019b0c0a`，已审阅并合入 `d8cad881d7a81e272a94c0c249729755b5cff25e`。正式运行对应的代码提交为 `f409b1a7a1ace1b76747c1cd24a0020bd62d4300`。Linux 源码基线为 `v6.18.65`，上游提交 `4700e3adf3b24b39dd4929e9c6d62811ba3ccea8`。

从校验过的发行归档解包、应用两个补丁，在空的输出目录构建。首次诊断构建使用 `-j2`。该镜像跑完自测后因缺少 PCI 配置空间处理程序，ACPI 初始化失败，QEMU 停在 halt，模拟器由宿主结束。正式构建启用 `CONFIG_PCI`，使用另一个空输出目录和 `-j3`。正式串口记录了两个 CPU、ACPI S5 和正常关机。启用的调试项包括 `PROVE_LOCKING`、`LOCKDEP`、`DEBUG_VM`、`FAILSLAB` 和 `FAIL_PAGE_ALLOC`。[正式构建日志](build.log.gz)

宿主为 x86-64 Ubuntu 24.04.5，运行内核 `6.8.0-151-generic`。同一份最终静态测试在宿主上找不到 ABI 标记，退出码为 4。完整 `strace -n` 记录中没有编号 500 的调用。正式客户机使用 QEMU 8.2.2（Ubuntu 包 `1:8.2.2+ds-0ubuntu1.18`）、SeaBIOS 1.16.3、`pc,accel=tcg`、2 vCPU 和 384 MiB RAM。构建工具为 GCC 13.3.0、GNU ld 2.42、make 4.3、glibc 2.39、BusyBox 1.36.1（静态）、cpio 2.15 和 gzip 1.12。

运行中 sysfs 报告 `abi_id=smolvm_cow_v1` 和 `syscall_nr=500`，`layout_sha256` 与下表的 UAPI 摘要一致。两次运行的 release 和 ABI 均与内核包一致。解包后的 `SHA256SUMS` 十项全部通过，包内镜像和配置分别与启动所用镜像、构建配置逐字节相同。

| 文件 | SHA-256 |
| --- | --- |
| 上游源码归档 | `c92606f956f09dc50b5a0e2af9e86763fce27ada1647de97f8d1ac8cfc95801d` |
| bzImage | `ab00b978f14c0e3fd87560caac486e0ae7715d212b12f0f04d3f15164c4146f2` |
| 解析后的内核配置 | `2e4031cd06d0c4cf3c8771758518f9a858e6190bfd64a3f6df9656b68dc20140` |
| UAPI 头文件 | `03e38c51fd9ac381993e22a9e9116060a0d867f39da57de3b717a2c6fa3a37a2` |
| 静态自测 | `ff8bfda3f1cf8bb846b15e1cdfb1196550d4817a4b24ac91d9dec8cfaf5d0068` |
| smolvm-kernel-k1.tar.gz | `ecf1c61d1ba0094d203a8ca606e2b9d8f60662cc03150bbed4be28644e14b4c7` |
| 首次正式验收原始串口 | `6a61aa5414d9d6add54e9d0a6c30c6e7ab44bf741dfb667fb4595be479ad3fb8` |
| 冷启动复验原始串口 | `8a01d60f42414f9c8769c84e51ac183320b05a16060f8eaddb28c72944577eff` |

在本次工作区的 `kernel-k1-build` 目录可直接复验。其他机器从固定的源码归档构建，步骤见[仓库构建说明](../../README.md)。

```sh
set -eu
logdir=$(mktemp -d)
QEMU="$PWD/qemu/qemu-system-x86_64" \
QEMU_BIOS="$PWD/qemu/root/usr/share/seabios/bios-256k.bin" \
QEMU_DATA="$PWD/qemu/root/usr/share/qemu" BUSYBOX=/usr/bin/busybox \
  ../linux-patches/scripts/run-k1 objects/arch/x86/boot/bzImage \
  tools/smolvm-cow-k1 "$logdir/serial.log"
```
