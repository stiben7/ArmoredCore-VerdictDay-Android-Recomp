#!/usr/bin/env python3
"""Decrypt a retail (disc) PS3 SELF (EBOOT.BIN) into a plain ELF.

Usage: python -I tools/unself.py EBOOT.BIN out.elf [keys/key_vault.cpp]

Keys are NOT part of this repo. The script reads the public APP key table
from a local copy of RPCS3's rpcs3/Crypto/key_vault.cpp (see README).
Only use this on a game you own.
"""
import re
import struct
import sys
import zlib

from Crypto.Cipher import AES
from Crypto.Util import Counter


def load_app_keys(path):
    src = open(path, encoding="utf-8", errors="replace").read()
    body = src[src.index("void KeyVault::LoadSelfAPPKeys()"):]
    body = body[:body.index("\n}")]
    keys = {}
    pat = re.compile(
        r'sk_APP_arr\.emplace_back\(\s*(0x[0-9A-Fa-f]+),\s*(0x[0-9A-Fa-f]+),\s*(0x[0-9A-Fa-f]+),\s*KEY_APP,'
        r'\s*"([0-9A-Fa-f]*)",\s*"([0-9A-Fa-f]*)"')
    for m in pat.finditer(body):
        keys[int(m.group(3), 16)] = (bytes.fromhex(m.group(4)), bytes.fromhex(m.group(5)))
    return keys


def ctr(key, iv, data):
    c = AES.new(key, AES.MODE_CTR, counter=Counter.new(128, initial_value=int.from_bytes(iv, "big")))
    return c.decrypt(data)


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    src, dst = sys.argv[1], sys.argv[2]
    keyfile = sys.argv[3] if len(sys.argv) > 3 else "keys/key_vault.cpp"
    d = open(src, "rb").read()

    magic, hver, rev, stype, meta_off, hsize, esize = struct.unpack(">IIHHIQQ", d[:0x20])
    assert magic == 0x53434500, "not a SELF"
    assert stype == 1, "not a SELF (type %d)" % stype
    (self_type, appinfo_off, elf_off, phdr_off, shdr_off, secinfo_off,
     ver_off, ctrl_off, ctrl_size) = struct.unpack(">9Q", d[0x20:0x68])
    authid, vendor, app_type, app_ver = struct.unpack(">QIIQ", d[appinfo_off:appinfo_off + 0x18])
    print("key revision 0x%x, self_type %d, app_type %d, authid %016x, version %016x"
          % (rev, self_type, app_type, authid, app_ver))

    keys = load_app_keys(keyfile)
    if rev not in keys:
        sys.exit("no APP key for revision 0x%x" % rev)
    erk, riv = keys[rev]

    # metadata info: AES-256-CBC
    mi_off = 0x20 + meta_off
    mi = AES.new(erk, AES.MODE_CBC, riv).decrypt(d[mi_off:mi_off + 0x40])
    mkey, miv = mi[0:16], mi[32:48]
    if mi[16:32] != bytes(16) or mi[48:64] != bytes(16):
        sys.exit("metadata info decrypt failed (wrong key?)")

    rest = ctr(mkey, miv, d[mi_off + 0x40:hsize])
    sig_len, _unk, sec_count, key_count, opt_size = struct.unpack(">QIIII", rest[:0x18])
    sections = []
    for i in range(sec_count):
        o = 0x20 + i * 0x30
        sections.append(struct.unpack(">QQIIIIIIII", rest[o:o + 0x30]))
    ko = 0x20 + sec_count * 0x30
    data_keys = [rest[ko + i * 16:ko + i * 16 + 16] for i in range(key_count)]

    # ELF64 header + program headers
    ehdr = d[elf_off:elf_off + 0x40]
    e_phoff, e_shoff = struct.unpack(">QQ", ehdr[0x20:0x30])
    e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack(">HHHH", ehdr[0x36:0x3e])
    phdrs = [struct.unpack(">IIQQQQQQ", d[phdr_off + i * 0x38:phdr_off + i * 0x38 + 0x38])
             for i in range(e_phnum)]
    size = max([0x40 + e_phnum * 0x38, e_shoff + e_shnum * e_shentsize] + [p[2] + p[5] for p in phdrs])
    out = bytearray(size)
    out[0:0x40] = ehdr
    out[e_phoff:e_phoff + e_phnum * 0x38] = d[phdr_off:phdr_off + e_phnum * 0x38]

    for (off, sz, typ, pidx, hashed, sha_idx, enc, key_idx, iv_idx, comp) in sections:
        if typ != 2:
            continue
        blob = d[off:off + sz]
        if enc == 3:
            blob = ctr(data_keys[key_idx], data_keys[iv_idx], blob)
        if comp == 2:
            blob = zlib.decompress(blob)
        p_off = phdrs[pidx][2]
        out[p_off:p_off + len(blob)] = blob
        print("  segment %d: file 0x%x size 0x%x%s%s" % (pidx, p_off, len(blob),
              " enc" if enc == 3 else "", " zlib" if comp == 2 else ""))

    if e_shnum and shdr_off:
        out[e_shoff:e_shoff + e_shnum * e_shentsize] = d[shdr_off:shdr_off + e_shnum * e_shentsize]
    open(dst, "wb").write(out)
    print("wrote %s (%d bytes), entry %s" % (dst, len(out), hex(struct.unpack(">Q", ehdr[0x18:0x20])[0])))


if __name__ == "__main__":
    main()
