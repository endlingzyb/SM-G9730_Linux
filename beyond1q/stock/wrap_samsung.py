#!/usr/bin/env python3
"""把 mainline Image + dtb 按三星 UNCOMPRESSED_IMG 格式封装"""
import struct, sys, os

img_path, dtb_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]
img = open(img_path, 'rb').read()
dtb = open(dtb_path, 'rb').read()

magic = b'UNCOMPRESSED_IMG'
blob = magic + struct.pack('<I', len(img)) + img + dtb

open(out_path, 'wb').write(blob)
print(f"Image   : {len(img)} bytes")
print(f"DTB     : {len(dtb)} bytes (fdt totalsize={struct.unpack_from('>I', dtb, 4)[0]})")
print(f"Blob    : {len(blob)} bytes -> {out_path}")
print(f"dtb off : {20 + len(img)}")
