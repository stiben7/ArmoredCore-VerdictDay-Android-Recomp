#!/usr/bin/env python3
"""Decrypt PS3 SDATA (.sdat) files from your own disc into plain files.

The fixed SDAT/EDAT keys are read from RPCS3's key_vault.h/.cpp you downloaded into keys/
(not distributed here). Only the SDATA case (no license) is supported.

usage: python tools/unsdat.py <keys file> <in.sdat> <out>
       python tools/unsdat.py <keys file> --tree <disc root> <out root>   (all *.sdat under the disc)
"""
import os
import re
import struct
import sys

from Crypto.Cipher import AES


def load_key(text, name):
    m = re.search(name + r"\s*\[\s*0x10\s*\]\s*=\s*\{([^}]*)\}", text)
    if not m:
        raise SystemExit("key %s not found in keys file" % name)
    return bytes(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", m.group(1)))


def decrypt_sdat(keys, data):
    if data[:4] != b"NPD\0":
        raise ValueError("not an NPD file")
    version = struct.unpack_from(">I", data, 4)[0]
    digest, dev_hash = data[0x40:0x50], data[0x60:0x70]
    flags, block_size, file_size = struct.unpack_from(">IIQ", data, 0x80)
    if not flags & 0x01000000:
        raise ValueError("not SDATA (needs a license)")
    if flags & 0x01:
        raise ValueError("compressed SDATA not supported yet")
    crypt_key = bytes(a ^ b for a, b in zip(dev_hash, keys["SDAT_KEY"]))
    edat_key = keys["EDAT_KEY_1"] if version == 4 else keys["EDAT_KEY_0"]
    iv = digest if version > 1 else bytes(16)
    nblocks = (file_size + block_size - 1) // block_size
    meta_size = 0x20 if flags & 0x20 else 0x10
    ecb = AES.new(crypt_key, AES.MODE_ECB)
    out = bytearray()
    for b in range(nblocks):
        length = block_size
        if b == nblocks - 1 and file_size % block_size:
            length = file_size % block_size
        if flags & 0x20:
            off = 0x100 + b * (meta_size + block_size) + 0x20
        else:
            off = 0x100 + b * block_size + nblocks * meta_size
        enc = data[off:off + ((length + 15) & ~15)]
        bkey = (dev_hash[:12] if version > 1 else bytes(12)) + struct.pack(">i", b)
        key_result = ecb.encrypt(bkey)
        if flags & 0x08:  # encrypted key
            key_result = AES.new(edat_key, AES.MODE_CBC, bytes(16)).decrypt(key_result)
        if flags & 0x02:
            dec = enc
        else:
            dec = AES.new(key_result, AES.MODE_CBC, iv).decrypt(enc)
        out += dec[:length]
    return bytes(out)


def main():
    a = sys.argv[1:]
    text = open(a[0], encoding="utf-8", errors="replace").read()
    keys = {k: load_key(text, k) for k in ("SDAT_KEY", "EDAT_KEY_0", "EDAT_KEY_1")}
    if a[1] == "--tree":
        root, out_root = a[2], a[3]
        for dp, _, fns in os.walk(root):
            for fn in fns:
                if not fn.lower().endswith(".sdat"):
                    continue
                src = os.path.join(dp, fn)
                dst = os.path.join(out_root, os.path.relpath(src, root))
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                d = decrypt_sdat(keys, open(src, "rb").read())
                open(dst, "wb").write(d)
                print("%s -> %d bytes, starts %r" % (os.path.relpath(src, root), len(d), d[:8]))
    else:
        d = decrypt_sdat(keys, open(a[1], "rb").read())
        open(a[2], "wb").write(d)
        print("%d bytes, starts %r" % (len(d), d[:16]))


if __name__ == "__main__":
    main()
