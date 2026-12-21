# Samsung Galaxy S10（SM-G9730 / beyond1q）Linux 7.3.8 主线移植

面向 Samsung Galaxy S10（SM-G9730，代号 `beyond1q`，SoC SM8150 / Snapdragon 855）的 Linux 7.3.8 主线移植仓库。内核基线为官方 Linux `v7.3.8`（tag `v7.3.8`），板级支持与修复提交位于 `main` 分支。

> 当前内核代码基线：`1a240b586`（`#278`，`power: supply: max77705: expose charge_behaviour control`），内核版本字符串固定为 `7.3.8-beyond1q-7.3.8`。其后仅为构建资产、构建脚本与 README 提交，不涉及内核代码改动。  
> 本仓库只适用于 **SM-G9730 / beyond1q**，不要刷入其他机型。

## 当前支持状态

- 启动链：Samsung LK `UNCOMPRESSED_IMG` 格式 64 MiB `boot.img`、内置 initramfs（`bq-elf-init` + `bq-init`）、UFS、USB NCM/ACM gadget、串口调试、pstore/ramoops
- 显示与 GPU：S6E3HA9 AMOLED DSI 面板、DCS 背光、Adreno 640（MSM/DRM）
- 触控、按键与音频：S6SY761 触控、物理按键、WCD934x + CS35L41 音频驱动
- 网络与电源：BCM4375 Wi-Fi（`brcmfmac`）、蓝牙 HCI、MAX77705 充电/电量计、温控冷却
- 用户态：可搭配外部 Ubuntu 26.04.1 LTS arm64 最小服务器 rootfs（`/data/ubuntu.squashfs` + overlay）；**本仓库只构建内核、模块和 `boot.img`，不含 rootfs**
- 尚未支持或未完成：摄像头/ISP、屏下指纹、NFC、IIO 传感器组、蜂窝基带/MPSS、GNSS、振动马达、无线充电、microSD、USB-C DP 输出、Venus 视频编解码、QCE、PMIC RTC、TEE 等

## 仓库结构

| 路径 | 说明 |
|---|---|
| `arch/arm64/configs/beyond1q.config` | 板级配置 fragment（叠加在 arm64 `defconfig` 上） |
| `arch/arm64/boot/dts/qcom/sm8150-samsung-beyond1q.dts` | 板级设备树 |
| `scripts/build-7.3.8.sh` | 一键构建脚本：Image + DTB + Wi-Fi/GPU 模块 + 64 MiB `boot.img` |
| `beyond1q/boot-assets/` | initramfs 与打包资产：静态 `init`、`busybox`、4 KiB Samsung boot header 及 init 源码 |
| `beyond1q/stock/` | Samsung 打包脚本 `wrap_samsung.py` 与原厂内存 DTB 模板 |
| `beyond1q/firmware/` | 编入 initramfs 的 BCM4375 蓝牙固件 `bcm4375B1_murata.hcd` |
| `beyond1q/README.md` | 构建资产来源、SHA256 与维护注意事项 |

## 构建环境

- Linux 构建主机（推荐 Ubuntu 22.04 / Debian 12 x86_64，或 WSL2）
- 磁盘空间：至少 10–15 GiB 可用空间
- 交叉工具链：`aarch64-linux-gnu-gcc`（本地验证基线：GCC 11.4，Ubuntu 22.04）
- 普通用户即可构建，**不需要 root / sudo 运行构建脚本**

Ubuntu / Debian 安装依赖：

```bash
sudo apt update
sudo apt install -y \
  build-essential gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu \
  bc bison flex libssl-dev libelf-dev \
  python3 device-tree-compiler kmod xz-utils
```

## 克隆与构建

```bash
git clone https://github.com/endlingzyb/SM-G9730_Linux.git linux-7.3.8
cd linux-7.3.8
./scripts/build-7.3.8.sh
```

- `JOBS` 默认 4；内存不超过 4 GiB 时保持 4 或降到 2，内存充足时可设 `JOBS=8` / `JOBS=16`。
- 已在 WSL2（Ubuntu 22.04 / GCC 11.4）以普通用户（非 root）从全新 `git clone` 完成全量构建验证：`JOBS=4` 下约 12 分钟，构建目录约 3.6 GiB，`git status` 保持干净。
- 脚本自带强制校验：内核版本必须为 `7.3.8-beyond1q-7.3.8`、initramfs init SHA256、USB gadget/pstore 必需配置、Image 不超过 Samsung LK 的 40 MiB 上限、boot.img 结构与 Samsung header SHA1。
- 常用环境变量：
  - `BQ_OUT=/path/to/out`：输出目录，默认 `./out`
  - `CROSS_COMPILE=aarch64-linux-gnu-`：交叉工具链前缀
  - `BQ_PROJECT_ROOT=/path/to/assets`：替换默认的仓库内 `./beyond1q` 资产目录

### 构建产物（默认 `out/`）

| 文件 | 说明 |
|---|---|
| `boot-7.3.8-beyond1q.img` | 64 MiB Samsung `boot` 分区镜像 |
| `Image-7.3.8-beyond1q` | 未压缩 arm64 Linux `Image` |
| `sm8150-samsung-beyond1q.dtb` | 板级 DTB |
| `ko/` | 与内核 vermagic 匹配的 18 个外置模块（6 个 Wi-Fi + 12 个 GPU/DRM） |
| `kernel-blob.bin`、`extra-module.symvers` | 打包/模块构建中间产物 |

> 不同 GCC 版本或 initramfs 时间戳会导致镜像哈希不同，属正常现象；构建脚本会在打包前重新检查尺寸与结构。

## 写入设备（仅限 SM-G9730）

> **警告**：`boot-7.3.8-beyond1q.img` 仅适用于 SM-G9730（beyond1q），刷错分区或其他机型可能变砖。操作前请准备好原厂完整救援包（boot + recovery + dtbo）。

该文件是 64 MiB 的 `boot` 分区镜像，不是整机磁盘镜像。请按设备当前分区布局写入对应的 `boot` 分区（开发机为 `/dev/sda21`），或使用 Odin 刷入对应槽位：

```bash
# 示例：务必先用 lsblk 核对目标分区，再执行
sudo dd if=out/boot-7.3.8-beyond1q.img of=/dev/sdX bs=4M conv=fsync
```

首次启动还要求设备 `/data` 分区存在可用的 rootfs（如 `/data/ubuntu.squashfs` 与 `/data/ovl-ubuntu`）；没有 rootfs 时镜像会停在 initramfs / 救援控制台。

## 常见问题

- `missing required input`：确认在仓库根目录运行，且 `beyond1q/` 资产目录完整；或显式设置 `BQ_PROJECT_ROOT`。
- `mknod: Operation not permitted`：旧版脚本曾用 `mknod` 创建设备节点而需要 root；当前脚本改用内核自带 `usr/gen_init_cpio` 生成 initramfs，不再需要 root。
- `Image ... exceeds bootloader limit`：工具链或配置变化导致 Image 超过 LK 上限；请使用 GCC 11.4 基线并确认 `arch/arm64/configs/beyond1q.config` 未被改动。
- `module vermagic mismatch`：确认 `LOCALVERSION=` 和配置中的 `CONFIG_LOCALVERSION` 未被覆盖；必要时先清理旧编译产物再构建。
- `dtc: command not found` / `aarch64-linux-gnu-gcc: command not found`：按上面的 `apt install` 安装依赖。

## 许可与声明

- Linux 内核源码按仓库根目录 `COPYING`（GPL-2.0）许可分发。
- `beyond1q/` 下的 Samsung boot header、原厂 DTB、Broadcom 固件等来自自有机型提取或生成，仅用于 SM-G9730 移植研究，版权归原权利人；对外分发前请自行确认适用许可。