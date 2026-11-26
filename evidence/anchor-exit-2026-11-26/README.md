# 只读 anchor 退出后的双 Guest CoW 验收 · 2026-11-26

提交 `74318ddf0ce5157bbee683241cd2505cf2450b2c` 的测试程序和运行器在两次独立的 AMD SVM/NPT 嵌套 KVM 冷启动中均通过 6 项，失败和跳过均为 0。两次的运行器退出码、客户机测试退出码和内核污染标记均为 0，串口都以正常关机结束。[首次串口](kvm-01-serial.log.gz) · [复验串口](kvm-02-serial.log.gz) · [复验 TAP](kvm.tap) · [运行记录与原始串口 SHA-256](runs.tsv)

## TAP 第 6 项的观测

| 顺序 | 两次冷启动的观测 |
| --- | --- |
| 导入 | 源在线程中将第 2 页（HVA `0x4000001000`）写为 `0xd1`，再将范围改为只读。两个分别 exec 的进程均导入成功并验证映射为 `r--p`，随后各自恢复可写、创建独立 VM 和 vCPU。 |
| 源退出 | 控制进程在两台 Guest 首次运行前等待源成功退出。两台 Guest 首次加载该页均得到 `0xd1`。 |
| 交错写入 | 第一台 Guest 写回 `0xd2` 后，第二台仍读到 `0xd1`。第二台写回 `0xd3` 后，第一台仍读到 `0xd2`。 |
| 第一写方退出 | 第一台关闭 VM 并成功退出后，第二台仍从同页读到 `0xd3`，随后写入并读回 `0xd4`。 |

第 3 项也在每次启动中观察到可写 SPTE 在导入前、导入时及源再次 Guest 写入时依次为 `1 → 0 → 1`。运行器的串口解析另经验证，缺少第 6 项、第 6 项标为跳过或名称不匹配时均返回 1。[复验 TAP](kvm.tap)

## 输入与校验

测试代码与两个运行脚本均用 `git archive` 从上述提交提取。使用工作区的 GCC 13.3.0 和 GNU make 4.3，按已准备内核的 syscall 表构建静态测试程序。本机保留的实际二进制位于 `tests/build/anchor-exit.ycWOP3yg/tools/smolvm-cow-kvm`。

复用此前验收的 `6.18.65-smolvm-cow-extended` 镜像。构建该镜像的输入提交 `b69aea0d5999acefe22b37237f61e154fc61e569` 与本次测试提交的内核补丁、UAPI、配置和内核构建脚本一致。QEMU 8.2.2 以 KVM 加速和 `-cpu host` 启动一次性客户机，使用私有 initramfs。构建持有 `heavy.lock`，KVM 运行同时持有 `heavy.lock` 和 `worker-lab.lock`。宿主全程运行 `6.8.0-151-generic`。[前次镜像验收记录](../standalone-2026-11-26/README.md)

| 输入 | SHA-256 |
| --- | --- |
| `bzImage` | `5a73a5598f746629e25cf890e57d0453edb7378c3c9cd8ce68f9c21a2191e8ba` |
| 解析后的内核 `.config` | `22c80f68b318a5e7e86b9f318acc9b15822a42163763071e53c9ff20b8b0537a` |
| 静态 `smolvm-cow-kvm` | `eefcfeaae4492d76cbff50df78f0273fed5a6a79516b40d1e06ac958867558ba` |
| `scripts/run-extended` | `d62df2de407c686cdaf11cb0c66b2449c448f44743e91454a00b0d14412d5dfb` |
| `scripts/boot-cow-test` | `8bdb54e2c33ed016e487bfe44180d739f2179e28dc030cd028a4056eb6f3a5b4` |

在本目录运行 `sha256sum -c SHA256SUMS` 可校验压缩串口、TAP 和运行记录。运行记录中的 `serial_sha256` 对应解压后的原始串口字节。[SHA256SUMS](SHA256SUMS)
