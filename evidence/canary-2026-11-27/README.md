# 磁盘启动与内核回退复验

Linux v6.18.65，x86-64 AMD 嵌套 KVM。测试 Worker 为一次性 QEMU 虚拟机，同一 .deb 内的 bzImage 跑完以下检查。测试盘、GRUB 选择和 Guest 都在隔离环境内。

| 检查 | 实际结果 | 原始串口 |
|---|---|---|
| MM/C01–C04、C06 | 双 NUMA 节点 TCG 启动，23/23 通过，0 跳过。 | [memory.serial.gz](memory.serial.gz) |
| KVM/C05 | 嵌套 AMD 上 6/6 通过。只读源退出后，两个 Guest 首次读到原值并分别私写。 | [kvm.serial.gz](kvm.serial.gz) |
| GRUB 一次性启动 | 从真实 ext4 测试盘引导 6.18.65-smolvm-cow-canary，核对 sysfs ABI、全部包内哈希、cgroup v2 控制器、virtio 网卡、veth、TUN 和 vhost-vsock。跨 UID 的 VMM 探针通过，内核 taint 为 0。 | [grub-canary.serial.gz](grub-canary.serial.gz) |
| GRUB 回退 | 在同一块盘进行第二次启动，GRUB 自动恢复 6.8.0-151-generic。验证新 boot ID、原盘标记、CoW ABI 缺失，然后实跑 KVM Guest。内核 taint 为 0。 | [grub-stock.serial.gz](grub-stock.serial.gz) |

从同一构建目录独立打包两次，得到相同的 6,849,780 字节 Debian 包，SHA-256 为 `26f646cae966be123632b9ed4e862977cbc35c79ac8f54c195bbffa2b048eca1`。输入由 [SHA-256 清单](inputs.sha256) 标识。该包内置本实验所需驱动，保留故障注入和调试配置。四份串口验证的是候选内核、磁盘启动和回退。平台上的真实进程、磁盘和网络 Fork，持久读者在 stock 内核上的恢复，以及生产签名分别有自己的验收条件。Intel EPT、UEFI Secure Boot 与实际生产 Worker 切换仍待对应环境。
