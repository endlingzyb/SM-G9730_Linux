# beyond1q 构建资产

本目录是 `scripts/build-7.3.8.sh` 默认使用的 `BQ_PROJECT_ROOT`，包含从全新克隆构建 64 MiB `boot.img` 所需的最小资产，不依赖作者本机路径。

## 文件清单

| 路径 | 用途 | SHA256 |
|---|---|---|
| `boot-assets/busybox` | 写入 initramfs 的 `/bin/busybox`（静态 ARM64） | `9a74284aa12e360761a45405ee691c7040d74e743efad17f32b425c7c65aa6c5` |
| `boot-assets/beyond1q-init/rootfs/init` | 写入 initramfs 的 `/bq-init`（USB gadget、挂载 `/data`、squashfs + overlay、switch_root） | `d3022f612fb061a83fcd54a430d646d35577978bc858e7077aea301af7e2842e` |
| `boot-assets/beyond1q-init/init.c`、`font8x16.h` | `/bq-init` 的源码归档，便于修改后重新编译 | — |
| `boot-assets/samsung_boot_header.bin` | Samsung boot header 模板前 4096 字节（`ANDROID!` 头，`build-7.3.8.sh` 填入 cmdline/长度/SHA1） | `ab19223b96525f626c77614256f2b219e2c200e0f0ee40728aaae81be274f00a` |
| `stock/kernel_dtb_stock_mem.bin` | Samsung `UNCOMPRESSED_IMG` 封包尾部使用的原厂内存 DTB 模板 | `6dc25f1304c43db825fd017bbd0b76a1d3555bfcb345d7d48a95b142ad30f8ee` |
| `stock/wrap_samsung.py` | 生成 `UNCOMPRESSED_IMG` kernel blob 的脚本 | `d41f2e530c7221ba34bef2319782fe70e365c4a0a90ada15b0e97d6807516f73` |
| `firmware/bcm4375B1_murata.hcd` | 编入 initramfs 的 `/lib/firmware/brcm/BCM.hcd`（BCM4375 蓝牙固件） | `de4cc527614c1192a5cd96343663f5b358a44d4a0c857e57155d6a4ab473aaa9` |

## 维护注意

- `scripts/build-7.3.8.sh` 固定校验 `boot-assets/beyond1q-init/rootfs/init` 的 SHA256；更新该二进制时必须同步修改脚本里的 `BQ_BOOT_INIT_SHA256`。
- `busybox` 和 `beyond1q-init/rootfs/init` 必须保持可执行权限（Git 文件模式 `100755`）。
- 根目录 `.gitignore` 的内核规则默认忽略 `*.bin`；本目录的 `.gitignore` 已为构建输入添加例外，新增 `.bin` 资产时注意不要被忽略。
- 这些二进制资产来自自有机型提取或构建生成，仅用于 SM-G9730 移植研究；版权归原权利人。