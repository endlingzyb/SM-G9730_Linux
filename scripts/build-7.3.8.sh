#!/bin/bash
# Build Linux 7.3.8 for Samsung beyond1q (SM-G9730).
#
# The boot.img header keeps ramdisk_size = 0, so the initramfs is embedded
# in the kernel Image.  The DTB is embedded with .incbin by bq_dtb.S; build
# dtbs before Image so bq_dtb.o always sees the current tree.
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT=$(pwd)
BQ_TMP=$(mktemp -d "${TMPDIR:-/tmp}/bq-build.XXXXXX")
trap 'rm -rf "$BQ_TMP"' EXIT
JOBS=${JOBS:-4}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
export ARCH=arm64
export CROSS_COMPILE
# We build past the v7.3.8 tag without CONFIG_LOCALVERSION_AUTO.  Kbuild's
# setlocalversion appends '+' whenever the make variable LOCALVERSION is unset
# and HEAD is not itself a tag; pin it empty so CONFIG_LOCALVERSION alone
# determines the release string (7.3.8-beyond1q-7.3.8).
export LOCALVERSION=

BQ_PROJECT_ROOT=${BQ_PROJECT_ROOT:-$ROOT/beyond1q}
BQ_BUSYBOX=${BQ_BUSYBOX:-$BQ_PROJECT_ROOT/boot-assets/busybox}
BQ_BOOT_INIT=${BQ_BOOT_INIT:-$BQ_PROJECT_ROOT/boot-assets/beyond1q-init/rootfs/init}
BQ_BOOT_INIT_SHA256=d3022f612fb061a83fcd54a430d646d35577978bc858e7077aea301af7e2842e
BQ_STOCK_DTB=${BQ_STOCK_DTB:-$BQ_PROJECT_ROOT/stock/kernel_dtb_stock_mem.bin}
BQ_BOOT_TEMPLATE=${BQ_BOOT_TEMPLATE:-$BQ_PROJECT_ROOT/boot-assets/samsung_boot_header.bin}
BQ_OUT=${BQ_OUT:-$ROOT/out}
BQ_WRAP=${BQ_WRAP:-$BQ_PROJECT_ROOT/stock/wrap_samsung.py}

for f in "$BQ_BUSYBOX" "$BQ_BOOT_INIT" "$BQ_STOCK_DTB" "$BQ_BOOT_TEMPLATE" "$BQ_WRAP"; do
	if [ ! -f "$f" ]; then
		echo "missing required input: $f" >&2
		exit 1
	fi
done
if [ ! -x "$BQ_BUSYBOX" ] || [ ! -x "$BQ_BOOT_INIT" ]; then
	echo "busybox/boot init must be executable" >&2
	exit 1
fi
ACTUAL_INIT_SHA=$(sha256sum "$BQ_BOOT_INIT" | awk '{print $1}')
if [ "$ACTUAL_INIT_SHA" != "$BQ_BOOT_INIT_SHA256" ]; then
	echo "boot init SHA256 mismatch: $ACTUAL_INIT_SHA" >&2
	exit 1
fi

echo "==> base config + beyond1q fragment"
BQ_FRAG=$ROOT/arch/arm64/configs/beyond1q.config
if [ -n "${BQ_MIN_IMAGE:-}" ]; then
	# Diagnostic build: strip kallsyms and drop the embedded initramfs so the
	# Image lands at the same size as the last kernel that actually ran.
	BQ_FRAG="$BQ_TMP/bq-frag-min.config"
	cp "$ROOT/arch/arm64/configs/beyond1q.config" "$BQ_FRAG"
	{
		echo '# CONFIG_KALLSYMS is not set'
		echo 'CONFIG_INITRAMFS_SOURCE=""'
	} >> "$BQ_FRAG"
	echo "minimal diagnostic fragment enabled: $BQ_FRAG"
fi
if [ -n "${BQ_NO_BAND:-}" ]; then
	# Never append to the tracked fragment: an earlier version of this branch
	# wrote the override straight into arch/arm64/configs/beyond1q.config and
	# left three duplicate "is not set" lines behind, which silently disabled
	# the splash band in every later build.
	if [ -n "${BQ_MIN_IMAGE:-}" ]; then
		echo '# CONFIG_ARM64_BQ_PAINT_BAND is not set' >> "$BQ_FRAG"
	else
		BQ_NOBAND_FRAG="$BQ_TMP/bq-frag-noband.config"
		cp "$ROOT/arch/arm64/configs/beyond1q.config" "$BQ_NOBAND_FRAG"
		echo '# CONFIG_ARM64_BQ_PAINT_BAND is not set' >> "$BQ_NOBAND_FRAG"
		BQ_FRAG=$BQ_NOBAND_FRAG
	fi
	echo "splash band disabled for this build"
fi
if [ -n "${BQ_NO_FBCON:-}" ]; then
	# Escape hatch for console-storm debugging only, not the default anymore.
	# The old comment here claimed that fbcon's stores to the splash buffer
	# stall while holding console_lock.  The actual cause was earlier in the
	# chain: cont_splash_region was System RAM, so simpledrm's
	# memremap(MEMREMAP_WC) returned NULL, no DRM device was ever registered,
	# and nothing could write the panel at all (see the region's comment in
	# the board DTS).  With the region back to no-map, fbcon binds normally;
	# what remains is only the cost of scrolling a 1440x3040x4 buffer
	# (~17 MB per line), which is why final images boot VT1 instead of VT0.
	BQ_NOFBCON_FRAG="$BQ_TMP/bq-frag-nofbcon.config"
	cp "$BQ_FRAG" "$BQ_NOFBCON_FRAG"
	echo '# CONFIG_FRAMEBUFFER_CONSOLE is not set' >> "$BQ_NOFBCON_FRAG"
	BQ_FRAG=$BQ_NOFBCON_FRAG
	echo "fbcon disabled for this build"
fi
if [ -n "${BQ_BASE_CONFIG:-}" ]; then
	echo "using minimal base config: $BQ_BASE_CONFIG"
	cp "$BQ_BASE_CONFIG" .config
else
	make defconfig
fi
scripts/kconfig/merge_config.sh -m .config "$BQ_FRAG"
make olddefconfig
# kernelrelease is a no-sync-config target: refresh auto.conf so the release
# string check sees the merged fragment on a fresh clone too.
make -s prepare

# External Wi-Fi modules in /data/wifi407/ko carry UTS_RELEASE in their
# vermagic.  CONFIG_LOCALVERSION_AUTO would append the git describe suffix
# (e.g. -00015-g<hash>-dirty), so every kernel commit or dirty build would
# make finit_module fail with ENOEXEC ("Exec format error").  Fail closed
# unless the release string is pinned to the stable fragment value.
if ! grep -qx 'CONFIG_LOCALVERSION="-beyond1q-7.3.8"' .config || grep -q '^CONFIG_LOCALVERSION_AUTO=y' .config; then
	echo "unstable kernel release config: require LOCALVERSION=-beyond1q-7.3.8 and LOCALVERSION_AUTO=n" >&2
	exit 1
fi
BQ_KREL=$(make -s kernelrelease)
if [ "$BQ_KREL" != "7.3.8-beyond1q-7.3.8" ]; then
	echo "unexpected kernel release: $BQ_KREL (expected 7.3.8-beyond1q-7.3.8)" >&2
	exit 1
fi

# /bq-init creates ncm.usb0 + acm.usb0 via configfs; fail closed if the
# fragment did not actually produce the required functions.
for opt in CONFIG_USB_CONFIGFS_NCM=y CONFIG_USB_CONFIGFS_ACM=y \
	   CONFIG_USB_F_NCM=y CONFIG_USB_F_ACM=y; do
	if ! grep -qx "$opt" .config; then
		echo "missing required gadget option: $opt" >&2
		exit 1
	fi
done

# Early-boot evidence must be readable on the host.  Compressed ramoops
# records are opaque to the host-side parser, so fail closed if the fragment
# did not produce a plain-text pstore console.
for opt in CONFIG_PSTORE_CONSOLE=y; do
	if ! grep -qx "$opt" .config; then
		echo "missing required pstore option: $opt" >&2
		exit 1
	fi
done
if grep -qx 'CONFIG_PSTORE_COMPRESS=y' .config; then
	echo "CONFIG_PSTORE_COMPRESS must be off for host-readable ramoops" >&2
	exit 1
fi

echo "==> initramfs"
# Generate the initramfs with the kernel's own gen_init_cpio helper.  The old
# mknod + cpio path required root for the /dev character nodes; a fresh clone
# must be buildable by an ordinary user.
rm -rf "$ROOT/usr/bq-initramfs"
BQ_INITRAMFS_LIST="$BQ_TMP/bq-initramfs.list"
BQ_INITRAMFS_CPIO="$ROOT/usr/bq-initramfs.cpio"
cat > "$BQ_INITRAMFS_LIST" <<EOF
dir /bin 0755 0 0
dir /dev 0755 0 0
dir /etc 0755 0 0
dir /lib 0755 0 0
dir /lib/firmware 0755 0 0
dir /lib/firmware/brcm 0755 0 0
dir /proc 0755 0 0
dir /sys 0755 0 0
dir /tmp 0755 0 0
file /bin/busybox $BQ_BUSYBOX 0755 0 0
file /bq-init $BQ_BOOT_INIT 0755 0 0
file /init $ROOT/usr/bq-elf-init 0755 0 0
file /lib/firmware/brcm/BCM.hcd $BQ_PROJECT_ROOT/firmware/bcm4375B1_murata.hcd 0644 0 0
nod /dev/console 0644 0 0 c 5 1
nod /dev/null 0644 0 0 c 1 3
nod /dev/zero 0644 0 0 c 1 5
nod /dev/random 0644 0 0 c 1 8
nod /dev/urandom 0644 0 0 c 1 9
nod /dev/tty 0644 0 0 c 5 0
nod /dev/kmsg 0644 0 0 c 1 11
EOF
for x in sh mount umount cat echo grep dmesg ls poweroff reboot sleep; do
	echo "slink /bin/$x busybox 0777 0 0" >> "$BQ_INITRAMFS_LIST"
done
HOSTCC=${HOSTCC:-gcc}
"$HOSTCC" -O2 -o "$ROOT/usr/gen_init_cpio" "$ROOT/usr/gen_init_cpio.c"
"$ROOT/usr/gen_init_cpio" "$BQ_INITRAMFS_LIST" > "$BQ_INITRAMFS_CPIO"
rm -f "$BQ_INITRAMFS_LIST"
test -s "$BQ_INITRAMFS_CPIO"

echo "==> dtc (needed by bq_dtb.S .incbin)"
DTS="$ROOT/arch/arm64/boot/dts/qcom/sm8150-samsung-beyond1q.dts"
DTB="$ROOT/arch/arm64/boot/dts/qcom/sm8150-samsung-beyond1q.dtb"
cpp -nostdinc -I "$ROOT/include" -I "$ROOT/arch/arm64/boot/dts/qcom" \
	-I "$ROOT/arch/arm64/boot/dts" -undef -D__DTS__ \
	-x assembler-with-cpp "$DTS" -o "$BQ_TMP/bq-7.3.8.pre.dts"
dtc -I dts -O dtb -o "$DTB" "$BQ_TMP/bq-7.3.8.pre.dts"
test -s "$DTB"

echo "==> Image"
make -j"$JOBS" Image

echo "==> Wi-Fi modules (vermagic must match Image)"
KREL=$BQ_KREL
echo "kernel release: $KREL"
make -j"$JOBS" modules_prepare
# M= builds take the top-level Module.symvers as the built-in symbol base.
# A stale file from an earlier tree lacks current built-in exports such as
# rfkill_*; refresh it from the vmlinux just linked.
cp -f "$ROOT/vmlinux.symvers" "$ROOT/Module.symvers"
# Force regenerated modpost/mod.c so vermagic follows the pinned release.
rm -f net/wireless/Module.symvers net/wireless/cfg80211.ko net/wireless/cfg80211.mod net/wireless/cfg80211.mod.c net/wireless/cfg80211.mod.o
make -j"$JOBS" M=net/wireless modules
rm -f drivers/net/wireless/broadcom/brcm80211/Module.symvers
for d in brcmutil brcmfmac brcmfmac/wcc brcmfmac/cyw brcmfmac/bca; do
	rm -f drivers/net/wireless/broadcom/brcm80211/$d/*.ko drivers/net/wireless/broadcom/brcm80211/$d/*.mod drivers/net/wireless/broadcom/brcm80211/$d/*.mod.c drivers/net/wireless/broadcom/brcm80211/$d/*.mod.o
done
make -j"$JOBS" M=drivers/net/wireless/broadcom/brcm80211 KBUILD_EXTRA_SYMBOLS="$ROOT/net/wireless/Module.symvers" modules
mkdir -p "$BQ_OUT/ko"
for m in \
	net/wireless/cfg80211.ko \
	drivers/net/wireless/broadcom/brcm80211/brcmutil/brcmutil.ko \
	drivers/net/wireless/broadcom/brcm80211/brcmfmac/brcmfmac.ko \
	drivers/net/wireless/broadcom/brcm80211/brcmfmac/wcc/brcmfmac-wcc.ko \
	drivers/net/wireless/broadcom/brcm80211/brcmfmac/cyw/brcmfmac-cyw.ko \
	drivers/net/wireless/broadcom/brcm80211/brcmfmac/bca/brcmfmac-bca.ko; do
	[ -s "$m" ] || { echo "missing module: $m" >&2; exit 1; }
	vm=$(modinfo -F vermagic "$m")
	case "$vm" in
		"$KREL "*) ;;
		*) echo "module vermagic mismatch: $m: $vm (expected $KREL ...)" >&2; exit 1 ;;
	esac
	cp "$m" "$BQ_OUT/ko/"
done

echo "==> GPU/DRM modules (vermagic must match Image)"
# M= builds execute make inside the module directory; fixdep's relative
# $(wildcard include/config/...) deps then point at drivers/gpu/drm/include/...,
# so config changes that alter struct layouts (e.g. task_struct fields) do
# not rebuild stale .o files.  Clean the DRM module outputs on every build to
# guarantee they match the just-built vmlinux.
make -s M=drivers/gpu/drm clean
cp -f "$ROOT/vmlinux.symvers" "$ROOT/Module.symvers"
BQ_EXTRA_SYMVERS="$BQ_OUT/extra-module.symvers"
: > "$BQ_EXTRA_SYMVERS"
build_module_ko() {
	local target="$1"
	local base="${target%.ko}"
	rm -f "$target" "$base.mod" "$base.mod.c" "$base.mod.o"
	make -j"$JOBS" "$target"
	grep -v $'\tvmlinux\t' "$ROOT/Module.symvers" >> "$BQ_EXTRA_SYMVERS" || true
	sort -u "$BQ_EXTRA_SYMVERS" -o "$BQ_EXTRA_SYMVERS"
}
for m in \
	drivers/video/backlight/backlight.ko \
	drivers/media/cec/core/cec.ko \
	drivers/soc/qcom/mdt_loader.ko \
	drivers/soc/qcom/ubwc_config.ko \
	drivers/soc/qcom/llcc-qcom.ko \
	drivers/soc/qcom/ocmem.ko; do
	build_module_ko "$m"
done
cat "$ROOT/vmlinux.symvers" "$BQ_EXTRA_SYMVERS" | sort -u > "$ROOT/Module.symvers"
rm -f "$ROOT/drivers/gpu/drm/Module.symvers"
make -j"$JOBS" M=drivers/gpu/drm KBUILD_EXTRA_SYMBOLS="$BQ_EXTRA_SYMVERS" modules
for m in \
	drivers/video/backlight/backlight.ko \
	drivers/media/cec/core/cec.ko \
	drivers/soc/qcom/mdt_loader.ko \
	drivers/soc/qcom/ubwc_config.ko \
	drivers/soc/qcom/llcc-qcom.ko \
	drivers/soc/qcom/ocmem.ko \
	drivers/gpu/drm/drm_exec.ko \
	drivers/gpu/drm/drm_gpuvm.ko \
	drivers/gpu/drm/display/drm_display_helper.ko \
	drivers/gpu/drm/scheduler/gpu-sched.ko \
	drivers/gpu/drm/panel/panel-samsung-s6e3ha9.ko \
	drivers/gpu/drm/msm/msm.ko; do
	[ -s "$m" ] || { echo "missing module: $m" >&2; exit 1; }
	vm=$(modinfo -F vermagic "$m")
	case "$vm" in
		"$KREL "*) ;;
		*) echo "module vermagic mismatch: $m: $vm (expected $KREL ...)" >&2; exit 1 ;;
	esac
	cp "$m" "$BQ_OUT/ko/"
done

IMG="$ROOT/arch/arm64/boot/Image"
test -s "$IMG"
test -s "$DTB"
IMG_SIZE=$(stat -c%s "$IMG")
DTB_SIZE=$(stat -c%s "$DTB")
# The retail LK checks the arm64 Image header image_size field (not the
# on-disk file length, which can be smaller than the loaded image span).
IMG_HDR_SIZE=$(python3 - "$IMG" <<'PY'
import struct, sys
with open(sys.argv[1], 'rb') as f:
    hdr = f.read(32)
print(struct.unpack_from('<Q', hdr, 16)[0])
PY
)
echo "Image: $IMG_SIZE bytes (header image_size=$IMG_HDR_SIZE/0x$(printf "%x" "$IMG_HDR_SIZE")); DTB: $DTB_SIZE bytes"
if [ "$IMG_SIZE" -ge $((63 * 1024 * 1024)) ]; then
	echo "Image exceeds the 63 MiB boot.img safety margin" >&2
	exit 1
fi

# The retail bootloader refuses to start an Image whose header image_size is
# above 0x2800000 (40 MiB): a 43.5 MiB blob never runs, while a 39.4 MiB blob
# does.  Keep the zip payload far below that hard ceiling.
BQ_LK_IMAGE_LIMIT=$((0x2800000))
if [ "$IMG_SIZE" -gt "$BQ_LK_IMAGE_LIMIT" ] || [ "$IMG_HDR_SIZE" -gt "$BQ_LK_IMAGE_LIMIT" ]; then
	echo "Image file=$IMG_SIZE header=$IMG_HDR_SIZE exceeds bootloader limit $BQ_LK_IMAGE_LIMIT (0x2800000)" >&2
	echo "shrink the image (compressed initramfs / fewer built-ins) before flashing" >&2
	exit 1
fi

mkdir -p "$BQ_OUT"
cp "$IMG" "$BQ_OUT/Image-7.3.8-beyond1q"
cp "$DTB" "$BQ_OUT/sm8150-samsung-beyond1q.dtb"

if [ -f "$BQ_BOOT_TEMPLATE" ]; then
	echo "==> Samsung UNCOMPRESSED_IMG wrap + 64 MiB boot.img (no flashing)"
	# Keep this byte-identical to the cmdline of the last kernel that actually
	# booted on hardware (the nopfix image): ignore_loglevel + initcall_debug
	# make earlycon print far more than the polled GENI UART can drain before
	# the tty layer exists.
	# BQ: earlycon on the polled GENI UART busy-waits with no timeout and
	# wedges printk once the log gets big enough; drop it, ramoops + fbcon
	# are the real consoles.
	# Sprint 4.0: panic=30 so any PID1 exit/systemd panic reboots back into
	# initramfs (which now keeps a real boot-fail brake) instead of hanging.
	# Sprint 4.5: standard simple-framebuffer -> simpledrm -> DRM_CLIENT_LOG
	# boot console; scale=2 turns the 8x16 VGA font into a 16x32 cell
	# (90x95 cells) on the 1440x3040 panel.  drm_log.o is linked into
	# drm_client_lib (CONFIG_DRM_CLIENT_LIB), so the live module parameter is
	# /sys/module/drm_client_lib/parameters/scale and the cmdline prefix is
	# drm_client_lib.scale, not drm_log.scale.  ABL prepends ignore_loglevel,
	# so override it with the standard printk module parameter: console_loglevel=7
	# then keeps kernel log streaming while hiding KERN_DEBUG init diagnostics.
	if ! grep -q 'drm_client_lib.*drm_log\.o' "$ROOT/drivers/gpu/drm/clients/Makefile"; then
		echo "drm_log.o is no longer linked into drm_client_lib; fix the drm_client_lib.scale cmdline prefix" >&2
		exit 1
	fi
	BQ_CMDLINE="loglevel=7 nohz=off maxcpus=8 nokaslr arm-smmu.disable_bypass=0 clk_ignore_unused pd_ignore_unused regulator_ignore_unused acpi=off printk.devkmsg=on panic=30 console=drm_log drm_client_lib.scale=2 printk.ignore_loglevel=0"
	BQ_KERNEL_BLOB="$BQ_OUT/kernel-blob.bin"
	echo "==> stock/wrap_samsung.py: UNCOMPRESSED_IMG(16) | le32(Image) | Image | stock DTB(997225)"
	python3 "$BQ_WRAP" "$IMG" "$BQ_STOCK_DTB" "$BQ_KERNEL_BLOB"
	BQ_CMDLINE="$BQ_CMDLINE" python3 - "$BQ_BOOT_TEMPLATE" "$IMG" "$BQ_STOCK_DTB" "$BQ_KERNEL_BLOB" "$BQ_OUT/boot-7.3.8-beyond1q.img" <<'PY'
import hashlib, os, struct, sys

tpl_path, img_path, dtb_path, blob_path, out_path = sys.argv[1:6]
tpl = open(tpl_path, 'rb').read()
img = open(img_path, 'rb').read()
dtb = open(dtb_path, 'rb').read()
kernel_blob = open(blob_path, 'rb').read()
cmdline = os.environ['BQ_CMDLINE'].encode()

MAGIC = b'UNCOMPRESSED_IMG'
DTB_TAIL = 997225
TOTAL = 67108864

# Samsung kernel segment generated by stock/wrap_samsung.py
assert kernel_blob[:16] == MAGIC, 'kernel-blob magic mismatch'
assert struct.unpack_from('<I', kernel_blob, 16)[0] == len(img), 'kernel-blob length mismatch'
assert len(kernel_blob) == 20 + len(img) + DTB_TAIL, 'kernel-blob total mismatch'
assert len(kernel_blob) < 63 * 1024 * 1024, 'kernel-blob exceeds 63 MiB'

header = bytearray(tpl[:4096])
assert header[:8] == b'ANDROID!', 'boot template magic mismatch'
struct.pack_into('<I', header, 8, len(kernel_blob))
struct.pack_into('<I', header, 12, 0)  # kernel_addr: load at 0x80000000 (2MiB aligned)
struct.pack_into('<I', header, 16, 0)
struct.pack_into('<I', header, 24, 0)
struct.pack_into('<I', header, 1644, 1648)
struct.pack_into('<I', header, 1648, 0)
header[64:64 + 512] = cmdline + b'\0' * (512 - len(cmdline))

# Samsung boot header v1 id at 576: SHA1(blob + le32(kernel_size) + 0 + 0)
h = hashlib.sha1()
h.update(kernel_blob)
h.update(struct.pack('<I', len(kernel_blob)))
h.update(struct.pack('<I', 0))
h.update(struct.pack('<I', 0))
header[576:616] = h.digest() + b'\0' * 20

image = bytearray(header) + kernel_blob
image += b'\0' * ((4096 - len(image) % 4096) % 4096)
image += b'SEANDROIDENFORCE'
if len(image) > TOTAL:
    raise SystemExit('boot.img too large: %d' % len(image))
seandroid_off = len(image) - 16
image += b'\0' * (TOTAL - len(image))
open(out_path, 'wb').write(image)

# Post-write hard assertions (read back the actual file)
chk = open(out_path, 'rb').read()
assert len(chk) == TOTAL
assert struct.unpack_from('<I', chk, 8)[0] == len(kernel_blob)
assert chk[4096:4112] == MAGIC
assert struct.unpack_from('<I', chk, 4112)[0] == len(img)
assert struct.unpack_from('<I', chk, 8)[0] == 20 + len(img) + DTB_TAIL
hh = hashlib.sha1()
hh.update(chk[4096:4096 + len(kernel_blob)])
hh.update(struct.pack('<I', len(kernel_blob)))
hh.update(struct.pack('<I', 0))
hh.update(struct.pack('<I', 0))
assert chk[576:596] == hh.digest(), 'boot header SHA1 mismatch'
print('kernel_size=%d' % len(kernel_blob))
print('kernel_blob magic=%r image_len=%d dtb_len=%d' %
      (kernel_blob[:16].decode(), len(img), len(dtb)))
print('boot.img=%d sha1_off576=%s seandroid_off=%d cmdline_len=%d' %
      (len(chk), hh.hexdigest(), seandroid_off, len(cmdline)))
PY
	# Independent shell-level assertions on the written boot.img.
	python3 - "$BQ_KERNEL_BLOB" "$IMG" "$BQ_OUT/boot-7.3.8-beyond1q.img" <<'PY'
import struct, sys
blob = open(sys.argv[1], 'rb').read()
img = open(sys.argv[2], 'rb').read()
boot = open(sys.argv[3], 'rb').read()
assert blob[:16] == b'UNCOMPRESSED_IMG'
assert struct.unpack_from('<I', blob, 16)[0] == len(img)
assert len(blob) == 20 + len(img) + 997225
assert struct.unpack_from('<I', boot, 8)[0] == len(blob)
assert len(boot) == 67108864
print('WRAP_ASSERT_OK kernel_size=%d boot_size=%d' % (len(blob), len(boot)))
PY
else
	echo "boot template missing, skipped boot.img: $BQ_BOOT_TEMPLATE" >&2
fi

echo "==> done"
