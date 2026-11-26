# 独立内核 CoW 内存与 KVM 验收 · 2026-11-26

候选提交 `b8e0395f524e6dfb0767f95da13759f1db69eaba` 在同一个 `6.18.65-smolvm-cow-extended` 镜像上完成了四次冷启动。两次内存测试各通过 23 项，两次 KVM 测试各通过 5 项。新测试程序还在此前验收的 K1 镜像上完成了一次回归。五次运行的内核污染标记、客户机退出码和宿主运行器退出码均为 0，完整串口均以 ACPI S5 关机结束。[运行时间、返回码和原始串口 SHA-256](runs.tsv)

| 测试 | 每次 PASS / FAIL / SKIP | 完整串口 |
| --- | --- | --- |
| 扩展内存，QEMU TCG，2 个 NUMA 节点 | 23 / 0 / 0 | [首次](mm-01-serial.log.gz) · [冷启动复验](mm-02-serial.log.gz) |
| 独立 Guest 写入，QEMU KVM，AMD SVM/NPT | 5 / 0 / 0 | [首次](kvm-01-serial.log.gz) · [冷启动复验](kvm-02-serial.log.gz) |
| 原 K1 镜像，默认测试模式 | 18 / 0 / 1 | [回归串口](k1-regression-serial.log.gz) |

K1 默认模式跳过的第 19 项是合并列出的 swap、迁移及回收。扩展内存模式分别引入 zram、两个 NUMA 节点和专用 memory cgroup，实际触发并检查了下表第 19 至 23 项。两次运行中每项结果相同。TAP 文件保留逐项断言和用户态诊断，压缩串口保留原始字节及内核输出。[内存 TAP](mm.tap) · [KVM TAP](kvm.tap)

## 两个独立进程的内存测试

| TAP | 两次结果 | 实际观测 |
| --- | --- | --- |
| 1 | PASS | 通过真实 sysfs 发现 ABI 后，QUERY 返回 v1、严格匿名 4 KiB 能力和正确的布局。 |
| 2 | PASS | QUERY 少一个字节返回 `EINVAL`，用户缓冲区保持哨兵值。 |
| 3 | PASS | QUERY 多一个字节返回 `E2BIG`，用户缓冲区保持哨兵值。 |
| 4 | PASS | 两个分别 exec 的进程在同一地址 `0x4000000000` 导入 4 页，双方 smaps 各记 16 KiB 共享。 |
| 5 | PASS | 源和目标交错写入，双方分别读回自己的值。 |
| 6 | PASS | 源解除映射并退出，目标首次读冷页得到原值，旧 pidfd 返回 `ESRCH`。 |
| 7 | PASS | 已占用目标、同一 mm、部分区间、无效 flags 及坏指针均按合同拒绝，原目标内容保留。 |
| 8 | PASS | 单独置位四个 IMPORT 保留字段均返回 `EINVAL`。每次原占位区都为空，随后有效导入成功。 |
| 9 | PASS | 源设为不可转储，降权且无能力的请求进程得到 `EACCES`。 |
| 10 | PASS | 两个进程在不同区间同时反向请求，双方在超时前完成导入并读回原值。 |
| 11 | PASS | io_uring 固定源末页时返回 `EBUSY`，目标为空，解除固定后原占位区重试成功。 |
| 12 | PASS | 任务级 `fail-nth=2` 实际返回 `ENOMEM`，源内容正确，原占位区为空且重试成功。 |
| 13 | PASS | 目标页表增加 24 KiB 后收到信号，跟踪到 IMPORT 返回 `-EINTR`。源继续读写成功，新的 exec 进程重新导入成功。 |
| 14 | PASS | `rw-s` 映射返回 `EOPNOTSUPP`，目标为空。 |
| 15 | PASS | 对 smaps 实测为 2 MiB 的透明大页返回 `EOPNOTSUPP`，目标为空。 |
| 16 | PASS | 四页初始驻留位为 `1,0,1,0`，对共享零页与空洞的写入各自隔离。 |
| 17 | PASS | 两个独立 mm 交替完成八轮递归导入，每轮核对继承值与私写值。 |
| 18 | PASS | 从只读源导入后直接写触发 `SEGV_ACCERR`，目标经 `mprotect(RW)` 私写成功，源保持原值。 |
| 19 | PASS | 源末页实测 `Swap=4 KiB`，严格导入返回 `EOPNOTSUPP`。目标四个 PTE 均为空，源换回后在同一占位区重试成功。 |
| 20 | PASS | 双方已各自私写的页均被换出。换回后分别保留 `0xa1`、`0xb1`，随后再写仍隔离。 |
| 21 | PASS | 同一共享页在双方进程的 NUMA 查询都从节点 0 变为 1。迁移后两端仍记为共享，随后可各自写入。 |
| 22 | PASS | 已设置 `MADV_NOHUGEPAGE` 的源 VMA 中仍有一个 64 KiB 匿名复合页，实际读到 1 个 head、15 个连续 tail。严格导入返回 `EOPNOTSUPP`，原占位区随后成功导入普通页。 |
| 23 | PASS | 共享状态下在专用 cgroup 请求 16 KiB 回收。第 1 次即观测到两端同一非零 swap 槽 `0x60`，`memory.swap.current` 从 0 增至 16384 字节。两端换回后交错写入，源退出后目标仍保留私写值。 |

## 嵌套 KVM 写入测试

QEMU 以 `pc,accel=kvm` 和 `-cpu host` 启动一次性候选 Worker。其串口记录了 AMD 嵌套虚拟化与嵌套分页启用。在 Worker 内，各自 exec 的进程自行创建 VM、vCPU 和内存槽，运行真实 x86 Guest 的读写指令，并通过 `KVM_EXIT_IO` 返回结果。[KVM TAP 与逐字节观测](kvm.tap)

| TAP | 两次结果 | 实际观测 |
| --- | --- | --- |
| 1 | PASS | KVM API 版本为 12。独立 VM 和 vCPU 在可写内存槽上执行 Guest 写入、读回 `0x19`。 |
| 2 | PASS | 运行内核的 ABI 与已编译头文件匹配，QUERY 返回能力位 `0x3` 和页大小 4096。 |
| 3 | PASS | 源 Guest 先写 `0x31`，导入后原 vCPU 在原内存槽写 `0x42`。子 Guest 读到 `0x31` 并写为 `0x53`，源仍读到 `0x42`。 |
| 4 | PASS | 只读 anchor 导出给两个进程。第一个子进程恢复可写后由 Guest 写入 `0x76`，anchor 和另一个读者均读到原值 `0x65`。 |
| 5 | PASS | 源进程的设备线程写为 `0x98` 并退出，子 Guest 冷读仍是 `0x88`。再次导入后，子和孙 Guest 分别保留 `0xb7`、`0xc7`。 |

第 3 项在候选内核的私有 tracefs 实例中采集 `kvmmmu:kvm_tdp_mmu_spte_changed`。三个时间窗口依次只跟踪源写入、目标执行 IMPORT、源再次写入，按进程 PID、数据页 GFN 4 和页表层级 1 过滤。内核事件实际记录写位依次发生 `0→1`、`1→0`、`0→1`。第二个窗口结束前只有源 VM 注册了该页的内存槽。两次冷启动均同时满足这三次状态转换与 Guest 的字节断言。[首次完整串口](kvm-01-serial.log.gz) · [复验完整串口](kvm-02-serial.log.gz)

## 镜像与复现

Linux stable 基线为 `v6.18.65`，提交 `4700e3adf3b24b39dd4929e9c6d62811ba3ccea8`，源码归档 SHA-256 为 `c92606f956f09dc50b5a0e2af9e86763fce27ada1647de97f8d1ac8cfc95801d`。两份 downstream 补丁、UAPI 与已验收 K1 相同。复用校验过的已打补丁源码，使用空的输出目录、固定的 Git 工作树和 `-j3` 构建。编译时提交 `b69aea0d5999acefe22b37237f61e154fc61e569` 与测试候选的补丁、UAPI、配置及构建脚本逐字节相同。

干净构建的 GNU make 对生成的 `.vmlinux.export.c` 报过一次 19 毫秒文件时钟偏差。首次构建正常结束，又在相同输入上重新运行完整构建命令，返回 0，无编译警告，前后 bzImage 和配置各自的 SHA-256 相同。[干净构建日志](build.log.gz) · [构建复核日志](build-recheck.log)

| 交付内容 | SHA-256 |
| --- | --- |
| 实际启动的 bzImage | `5a73a5598f746629e25cf890e57d0453edb7378c3c9cd8ce68f9c21a2191e8ba` |
| 解析后的内核配置 | `22c80f68b318a5e7e86b9f318acc9b15822a42163763071e53c9ff20b8b0537a` |
| 静态内存测试程序 | `669ca8d4aec34dbd8f93ddc7027e679223131fa0183347ca81425edf96375f99` |
| 静态 KVM 测试程序 | `7748e966fb76cfa54a9394c0a9cb0294131b40f73036b811e6c8be6f46f1b499` |
| smolvm-kernel-extended.tar.gz | `2d90139c9c42bc9573e9a885f5a47c26be7c2077a935aa1c69ddc0b8aa206262` |

包内十项 SHA-256 均通过，包内 bzImage 和配置与测试输入逐字节相同。四次扩展启动及一次 K1 回归的 sysfs 均报告 `smolvm_cow_v1`、编号 500、UAPI 摘要 `03e38c51fd9ac381993e22a9e9116060a0d867f39da57de3b717a2c6fa3a37a2`。[内核包校验](package-verification.log) · [构建和启动命令](../../README.md)

本机使用 QEMU 8.2.2、GCC 13.3.0、GNU ld 2.42、make 4.3 和静态 BusyBox 1.36.1。内存测试配置为 2 vCPU、512 MiB，客户机内启用 256 MiB zram。KVM 测试为 2 vCPU、384 MiB。需要访问 `/dev/kvm` 的外层 QEMU 由 UID/GID 1000 的普通用户进程运行，仅该进程附加 kvm 组，`CapEff=0`、`NoNewPrivs=1`。开发机使用原内核 `6.8.0-151-generic`。两个最终测试程序在该常规内核上检测到 ABI 缺失，均返回 4，宿主侧 syscall 跟踪中编号 500 的调用次数均为零。[宿主 KVM 探测](host-kvm-probe.log) · [QEMU 加速状态](outer-kvm-qmp.log) · [常规内核发现测试](stock-discovery.log)

## 验收边界

真实 NUMA 迁移前后两端的页位置及隔离已经运行验证。迁移正在进行时那一瞬间的特殊页表条目仅经源码核对。严格导入会跳过空 PTE，对其余非 present PTE 返回 `EOPNOTSUPP`。正常用户态的同步 `move_pages()` 在返回前收尾，无法用这个接口稳定保留在途条目供下一次 IMPORT 观测。[严格导入补丁](../../patches/0002-smolvm-cow-mm.patch)

嵌套 KVM 的运行证据来自本机 AMD 路径。设备写入场景由测试 VMM 的真实线程执行，覆盖对已导入 RAM 的设备侧私写。完整 smolvm Fork 的 held capture、CPU 和设备状态恢复、磁盘一致性、身份及生命周期仍需在运行时接入后验收。
