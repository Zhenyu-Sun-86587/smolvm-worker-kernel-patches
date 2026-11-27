# 独立内核 CoW 开发交接 · 2026-11-26

接手范围是独立 Linux 补丁仓库和一次性 QEMU 客户机。K1 已验收，真实 KVM Guest 对导入内存的写隔离也已验收。用户当前要求暂缓 smolvm、libkrun 和平台前后端集成。开发机继续运行自己的 `6.8.0-151-generic` 内核，测试内核由 QEMU 直接引导。

## 接手基线

| 项目 | 位置或版本 |
| --- | --- |
| 同机开发仓库 | `/home/dev/workspace/deepfork-smolvm/kernel-cow-k1/linux-patches`，分支 `feat/kernel-cow-v1` |
| 验收代码 | `b8e0395f524e6dfb0767f95da13759f1db69eaba` |
| 包含完整验收记录的 Git 快照 | `2302d0bfd47afc8e36134c71a389b91b42caf11b`，也是可移交压缩包内的分支头 |
| 可移交压缩包 | 仓库上一级的 `smolvm-cow-standalone-2026-11-26.tar.gz`，含 Git bundle、内核、两个静态测试程序和五份原始串口 |
| Linux 基线 | `v6.18.65`，上游提交 `4700e3adf3b24b39dd4929e9c6d62811ba3ccea8` |

旧交接从 `5703822` 起步，自测修订 `d8cad88` 已合入，原 K1 验收提交为 `532e381`。本机仓库的 `origin` 指向旧交接的本地 bundle。接续开发时用当前本地分支，或从上表的压缩包恢复 `2302d0b`。[K1 原始验收](evidence/k1-2026-11-26/README.md)

并行开发时，用户偏好 GPT-6.2 Sol、xhigh、fast。上一轮由主线程与 3 个子代理分工，子代理分别在独立 worktree 修改，主线程负责合并并串行运行内核构建和 QEMU。

## 哪些行为已经在新机上跑通

| 套件 | 冷启动结果 | 观测 |
| --- | --- | --- |
| 扩展内存，QEMU TCG | 两次，每次 23 通过、0 失败、0 跳过 | 两个分别 exec 的进程共享后各自写入。pin、分配失败、中途信号都检查了清理。真实换出、共享页回收、NUMA 迁移、2 MiB 和 64 KiB 大页拒绝均有观测。 |
| 嵌套 KVM，AMD SVM/NPT | 两次，每次 5 通过、0 失败、0 跳过 | 源 Guest 先写 `0x31`，导入后原 vCPU 和内存槽再写 `0x42`，子仍读到 `0x31`。子写 `0x53` 后源仍为 `0x42`。同一页的 KVM 页表写位在导入前、导入时和源再次写入时依次为 `1 → 0 → 1`。 |
| 原 K1 镜像，最终测试程序默认模式 | 18 通过、0 失败、1 跳过 | 默认客户机跳过 swap、迁移和回收的合并项，对应行为在扩展内存套件实测。 |

五次正式运行的内核污染标记和退出码均为 0，均正常关机。从分发包全新克隆后，两个扩展套件又各通过一次。逐项报告还列有只读 anchor、设备线程写、源退出后的冷读及孙 Guest 私写的具体数值。[逐项报告](evidence/standalone-2026-11-26/README.md) · [内存 TAP](evidence/standalone-2026-11-26/mm.tap) · [KVM TAP](evidence/standalone-2026-11-26/kvm.tap) · [各次串口摘要](evidence/standalone-2026-11-26/runs.tsv)

## 同一台开发机直接复验

下面的 Bash 命令使用验收时固定的运行器、镜像和二进制，把本次串口写入新目录。本机普通会话若缺少 `/dev/kvm` 访问权，KVM 分支沿用验收时的进程级 `kvm` 组，QEMU 以当前 UID/GID、零能力运行。

```bash
set -eu
w=/home/dev/workspace/deepfork-smolvm/kernel-cow-k1
repo="$w/linux-patches"
build="$w/kernel-extended-build"
git -C "$repo" status --short --branch
git -C "$repo" merge-base --is-ancestor 2302d0bfd47afc8e36134c71a389b91b42caf11b HEAD
test "$(git -C "$build/test-input" rev-parse HEAD)" = b8e0395f524e6dfb0767f95da13759f1db69eaba

q="$w/kernel-k1-build/qemu"
export QEMU="$q/qemu-system-x86_64" QEMU_DATA="$q/root/usr/share/qemu"
export QEMU_BIOS="$q/root/usr/share/seabios/bios-256k.bin" BUSYBOX=/usr/bin/busybox
image="$build/objects-final/arch/x86/boot/bzImage"
tools="$build/tools-final"
runner="$build/test-input/scripts/run-extended"
logs=$(mktemp -d "$build/thread-replay.XXXXXXXX")
"$runner" mm "$image" "$tools/smolvm-cow-k1" "$logs/mm-serial.log" </dev/null

kvm_run=("$runner" kvm "$image" "$tools/smolvm-cow-kvm" "$logs/kvm-serial.log")
if [[ -r /dev/kvm && -w /dev/kvm ]]; then
    "${kvm_run[@]}" </dev/null
else
    sudo -n /usr/bin/setpriv --reuid="$(id -u)" --regid="$(id -g)" --groups=kvm \
        --bounding-set=-all --inh-caps=-all --ambient-caps=-all --no-new-privs -- \
        /usr/bin/env QEMU="$QEMU" QEMU_DATA="$QEMU_DATA" QEMU_BIOS="$QEMU_BIOS" BUSYBOX="$BUSYBOX" \
        "${kvm_run[@]}" </dev/null
fi
printf '本次串口目录 %s\n' "$logs"
```

## 只有交接包时

将本文与压缩包一起交给新 thread。在存放压缩包的目录执行下列命令，恢复出的 Git 提交应为 `2302d0b`。随后可直接运行包内 `START-HERE.md` 最后一个代码块中的两套测试。另一台机器需提供 QEMU x86、静态 BusyBox、cpio 和 gzip。KVM 套件另需可访问的 `/dev/kvm`、嵌套虚拟化和二级页表。

```bash
set -eu
archive=smolvm-cow-standalone-2026-11-26.tar.gz
printf '%s  %s\n' 05a21fc3fade6ef8472862ccb1011a3cd0df83cf2d89db1883816b3b17051ee3 "$archive" | sha256sum -c -
dest=$(mktemp -d)
tar -xzf "$archive" -C "$dest"
cd "$dest/smolvm-cow-standalone-2026-11-26"
sha256sum -c SHA256SUMS
git clone -b feat/kernel-cow-v1 ./linux-patches.bundle linux-patches
git -C linux-patches rev-parse HEAD
tar -xzf smolvm-kernel-extended.tar.gz
(cd smolvm-kernel-extended && sha256sum -c SHA256SUMS)
```

## 只读源退出与候选 Worker

最新可启动包为 `6.18.65-1+canary.a991c2bd3d6a`。它具备实际 Worker 使用的 IPv4 策略路由及 Landlock，已完成 23 项 MM、6 项真实 KVM、跨 UID VMM 和磁盘双启动验证。[摘要与串口](evidence/canary-2026-11-27-landlock/README.md)

双 Guest 冷读已通过。两个子进程均在只读源退出后首次读到同一原值，交错写入得到各自的值，先写的子进程退出后另一台 Guest 仍能读写。该用例为 KVM TAP 第 6 项。在可从磁盘启动的 canary 内核上再次执行了这 6 项和 23 项 MM 测试。独立发行版内核的 GRUB 回退也在同盘启动实测中通过。[最初的冷读证据](evidence/anchor-exit-2026-11-26/README.md) · [canary 复验](evidence/canary-2026-11-27/README.md)

修改内核补丁时，可用本机的 `$w/kernel-k1-build/linux-6.18.65.tar.xz`，用 `scripts/prepare-kernel` 准备新源码目录，再以 `extended` 配置在空输出目录构建。用户态先通过真实 sysfs 发现 `smolvm_cow_v1`、系统调用编号和 UAPI 摘要，再发 QUERY/IMPORT。常规内核上的预期退出码为 4。[从源码构建](README.md) · [ABI 补丁](patches/0001-smolvm-cow-uapi.patch) · [MM 补丁](patches/0002-smolvm-cow-mm.patch)

## 尚待验证

NUMA 迁移前后的页位置和隔离已有实测，IMPORT 恰遇在途迁移页表项时的拒绝仅经源码核对。现有 KVM 硬件证据来自 AMD，Intel EPT 需要相应机器复验。

完整产品 Fork 涉及在同一时点捕获源 VM、恢复 CPU、设备和磁盘状态，以及处理身份和持久生命周期。这些检查由独立的 smolvm、libkrun 和平台集成候选跟踪。
