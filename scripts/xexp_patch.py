#!/usr/bin/env python3
"""Apply the supported GTA IV USA Title Update 8 (0.0.8.5) XEXP to a base XEX.

The output is a self-contained, uncompressed XEX2 file that rexglue codegen
reads directly. This avoids depending on a prebuilt patched executable.

Usage:
  python3 scripts/xexp_patch.py --base default.xex --xexp default.xexp \
      --out default_v8.xex --lib build/liblzxdelta.so [--data-dir PATH]

The AES/LZX algorithms match upstream XexModule::ApplyPatch and the
rexglue-sdk-main gta4 installer. Only the user's own game files are read.
"""
import argparse
import ctypes
import hashlib
import os
import struct
import sys

HEADER_FILE_FORMAT = 0x3FF
HEADER_DELTA = 0x5FF
HEADER_EXECUTION_INFO = 0x40006
REQUIRED_TARGET_VERSION = 0x00000805
GTA4_TITLE_ID = 0x545407F2
BASE_SHA256 = "586f29cdf8c6c06115ec007d2aa3ee4f39c0c22a5a508209138a6df0efa0ac37"
XEXP_SHA256 = "480aee5e2b42707791e7571bb8407c5bb3f6c7534f07f9beb426db4cfc648fd3"


def parse_xex_header(d):
    magic, flags, header_size, reserved, sec_off, count = struct.unpack_from(">4sIIIII", d, 0)
    if magic != b"XEX2":
        raise ValueError("not an XEX2 executable")
    if header_size > len(d) or count > (header_size - 24) // 8:
        raise ValueError("invalid XEX2 header table")
    opts = {}
    for i in range(count):
        k, v = struct.unpack_from(">II", d, 24 + 8 * i)
        opts[k] = v
    return dict(header_size=header_size, sec_off=sec_off, count=count, opts=opts, flags=flags)


def opt_offset(hdr, key):
    try:
        return hdr["opts"][key]
    except KeyError:
        raise ValueError(f"XEX2 is missing optional header {key:#x}")


def parse_file_format(d, off):
    info_size, encryption, compression = struct.unpack_from(">IHH", d, off)
    window_size = None
    first_block = None
    if compression in (1, 2, 3):
        window_size, block_size = struct.unpack_from(">II", d, off + 8)
        first_hash = bytes(d[off + 16:off + 16 + 20])
        first_block = (block_size, first_hash)
    return dict(info_size=info_size, encryption=encryption, compression=compression,
                window_size=window_size, first_block=first_block)


def validate_base(d):
    digest = hashlib.sha256(d).hexdigest()
    if digest != BASE_SHA256:
        raise ValueError(
            "default.xex is not the supported GTA IV USA retail 1.00 executable "
            f"(sha256 {digest})")
    h = parse_xex_header(d)
    ex = opt_offset(h, HEADER_EXECUTION_INFO)
    _media, version, _base_version, title_id = struct.unpack_from(">IIII", d, ex)
    if title_id != GTA4_TITLE_ID:
        raise ValueError(f"unexpected title id {title_id:#x}")
    if version != 0x00000005:
        raise ValueError(f"unexpected base version {version:#x}")
    return h


def validate_xexp(patch):
    digest = hashlib.sha256(patch).hexdigest()
    if digest != XEXP_SHA256:
        raise ValueError(
            "default.xexp is not the supported GTA IV v8 (0.0.8.5) title update "
            f"(sha256 {digest})")
    ph = parse_xex_header(patch)
    ff = parse_file_format(patch, opt_offset(ph, HEADER_FILE_FORMAT))
    delta_off = opt_offset(ph, HEADER_DELTA)
    if ff["compression"] != 3:
        raise ValueError("not a delta-compressed XEXP")
    _size, target_version, source_version = struct.unpack_from(">III", patch, delta_off)
    if target_version != REQUIRED_TARGET_VERSION:
        raise ValueError(f"unexpected target version {target_version:#x}; need 0.0.8.5")
    if source_version != 0x00000005:
        raise ValueError(f"unexpected source version {source_version:#x}; need base 0.0.0.5")
    return ph, ff, delta_off


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base", required=True)
    ap.add_argument("--xexp", required=True)
    ap.add_argument("--out", required=True, help="output patched XEX2 path")
    ap.add_argument("--lib", required=True, help="path to liblzxdelta.so built by setup")
    ap.add_argument("--data-dir", help="directory containing gta4_xbox_data.py")
    ap.add_argument("--save-hdr", help="optional path for the patched header")
    ap.add_argument("--save-img", help="optional path for the patched image")
    ap.add_argument("--key-out", help="optional path for the extracted RPF key")
    a = ap.parse_args()

    if a.data_dir:
        sys.path.insert(0, os.path.abspath(a.data_dir))
    import gta4_xbox_data as xd

    lib = ctypes.CDLL(os.path.abspath(a.lib))
    lib.lzxdelta_apply_patch.argtypes = [
        ctypes.c_char_p, ctypes.c_size_t, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_size_t]
    lib.lzxdelta_apply_patch.restype = ctypes.c_int

    base_file = open(a.base, "rb").read()
    base_hdr = validate_base(base_file)
    base_header = bytearray(base_file[:base_hdr["header_size"]])
    base_image = bytearray(xd.xex2_image(base_file))
    orig_image_size = struct.unpack_from(">I", base_header, base_hdr["sec_off"] + 4)[0]

    patch_file = open(a.xexp, "rb").read()
    ph, ff, delta_off = validate_xexp(patch_file)
    digest_source = patch_file[delta_off + 0xC:delta_off + 0x20]
    (size_of_target_headers, dh_src_off, dh_src_size, dh_tgt_off,
     di_src_off, di_src_size, di_tgt_off) = struct.unpack_from(
         ">7I", patch_file, delta_off + 0x30)
    info_off = delta_off + 0x4C
    _old_addr, _new_addr, uncomp_len, comp_len = struct.unpack_from(">IIHH", patch_file, info_off)

    # Bind the title update to the base executable's RSA signature.
    rsa = bytes(base_header[base_hdr["sec_off"] + 8:base_hdr["sec_off"] + 8 + 0x100])
    if hashlib.sha1(rsa).digest() != digest_source:
        raise ValueError("the title update does not target this base executable")

    width = ff["window_size"]
    header_target_size = size_of_target_headers or (dh_tgt_off + dh_src_size)
    if dh_src_off:
        base_header[dh_tgt_off:dh_tgt_off + dh_src_size] = base_header[dh_src_off:dh_src_off + dh_src_size]
    if header_target_size > len(base_header):
        base_header.extend(bytes(header_target_size - len(base_header)))
    elif header_target_size < len(base_header):
        del base_header[header_target_size:]
    hdr_patch_len = comp_len + 0xC
    hdr_buf = (ctypes.c_char * len(base_header)).from_buffer(base_header)
    rc = lib.lzxdelta_apply_patch(
        ctypes.c_char_p(patch_file[info_off:info_off + hdr_patch_len]), hdr_patch_len,
        width, hdr_buf, len(base_header))
    if rc:
        raise SystemExit(f"header lzxdelta failed: {rc}")

    sec_off = struct.unpack_from(">I", base_header, 0x10)[0]
    new_image_size = struct.unpack_from(">I", base_header, sec_off + 4)[0]
    new_session_key = xd.AesDecryptor(xd.XEX2_RETAIL_KEY).decrypt_block(
        bytes(base_header[sec_off + 0x150:sec_off + 0x160]))
    patch_sec_off = ph["sec_off"]
    patch_session_key = xd.AesDecryptor(bytes(new_session_key)).decrypt_block(
        bytes(patch_file[patch_sec_off + 0x150:patch_sec_off + 0x160]))

    # The XEXP body is AES-128-CBC (zero IV) and divided into hashed blocks.
    body = patch_file[ph["header_size"]:]
    plain = xd.AesDecryptor(patch_session_key).decrypt_cbc(body, bytes(16))
    orig_image = bytearray(base_image)
    if di_src_off:
        base_image[di_tgt_off:di_tgt_off + di_src_size] = base_image[di_src_off:di_src_off + di_src_size]
    image_target_size = di_tgt_off + di_src_size
    if image_target_size < orig_image_size:
        base_image[image_target_size:orig_image_size] = bytes(orig_image_size - image_target_size)
    if new_image_size > len(base_image):
        base_image.extend(bytes(new_image_size - len(base_image)))

    block_size, block_hash = ff["first_block"]
    p = 0
    blocks = 0
    while block_size:
        blocks += 1
        block = plain[p:p + block_size]
        if len(block) != block_size:
            raise SystemExit(f"short delta block at {p:#x}")
        if hashlib.sha1(block).digest() != block_hash:
            raise SystemExit(f"delta block {blocks} hash mismatch")
        next_size, next_hash = struct.unpack_from(">I", block, 0)[0], block[4:24]
        img_buf = (ctypes.c_char * len(base_image)).from_buffer(base_image)
        rc = lib.lzxdelta_apply_patch(
            ctypes.c_char_p(block[24:]), len(block) - 24, width, img_buf, len(base_image))
        if rc:
            raise SystemExit(f"image lzxdelta block {blocks} failed: {rc}")
        p += block_size
        block_size, block_hash = next_size, next_hash
    image = bytes(base_image[:new_image_size])

    # Write the patched header and image as a valid uncompressed, unencrypted
    # XEX2 that rexglue can load directly. Only the file-format fields change.
    fmt_off = opt_offset(parse_xex_header(base_header), HEADER_FILE_FORMAT)
    struct.pack_into(">HH", base_header, fmt_off + 4, 0, 0)
    full_xex = bytes(base_header) + image
    os.makedirs(os.path.dirname(os.path.abspath(a.out)), exist_ok=True)
    with open(a.out, "wb") as f:
        f.write(full_xex)
    if a.save_hdr:
        open(a.save_hdr, "wb").write(bytes(base_header))
    if a.save_img:
        open(a.save_img, "wb").write(image)

    if a.key_out:
        marker = b".?AVsysTimeManager@rage@@"
        pos = image.find(marker)
        if pos < 0 or pos + 32 + 32 > len(image):
            raise SystemExit("could not locate the RPF AES key in the user's executable")
        key = image[pos + 32:pos + 64]
        os.makedirs(os.path.dirname(os.path.abspath(a.key_out)), exist_ok=True)
        open(a.key_out, "wb").write(key)

    print(f"xexp_patch: base v0.0.0.5 + TU8 v0.0.8.5 -> {a.out} "
          f"({len(full_xex)} bytes, {blocks} delta blocks, image {len(image)} bytes)")


if __name__ == "__main__":
    main()
