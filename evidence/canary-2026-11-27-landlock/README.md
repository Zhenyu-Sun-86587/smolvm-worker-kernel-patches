# 最终 Worker 内核的隔离机复验

Linux stable 基线为 `4700e3adf3b24b39dd4929e9c6d62811ba3ccea8`。补丁仓库 `9cde269` 生成 Debian 包 `smolvm-worker-kernel-canary_6.18.65-1+canary.a991c2bd3d6a`。两次独立打包的 SHA-256 均为 `16df7e6d4dd4f9b3c74d01f42f906da779718cd2287e9c3716a9efccf6415996`。输入、解析后的内核配置和 bzImage 的摘要见[清单](inputs.json)。

| 实验 | 实测结果 |
| --- | --- |
| 内存管理 | 双 NUMA 节点 TCG 启动同一内核，23/23 通过，taint 为 0。[串口](memory.serial.gz) |
| Guest 写隔离 | AMD 嵌套 KVM 上 6/6 通过。只读源退出后两个子 Guest 首读原值，各自写入后继续隔离。[串口](kvm.serial.gz) |
| VMM | 配对 libkrun `2ad57a8d`。跨 UID 授权、源退出、两个独立 Standby 捕获和同一请求重放通过，taint 为 0。[串口](standby-cross-uid.serial.gz) |
| 安装和回退 | 在隔离 ext4 磁盘安装该包，GRUB 单次引导新内核。检查 ABI 与包内哈希、IPv4 策略规则和已启用的 Landlock，然后运行跨 UID 探针。第二次从同一块盘自动引导 Ubuntu 6.8.0-151-generic，boot ID 改变，旧内核运行 KVM Guest 成功。[新内核](grub-canary.serial.gz) · [回退启动](grub-stock.serial.gz) |

复验入口为 `scripts/run-extended` 与 `scripts/run-canary-rollback`。候选用于 x86-64 测试 Worker，保留调试与故障注入选项。产品 Fork、Agent 会话、生产签名、Intel KVM 和物理 Worker 发布均有独立验收。
