#!/usr/bin/env python3
"""Extract files from a PS3 firmware updater (PS3UPDAT.PUP, e.g. the one on your own game disc).

Usage: python tools/unpup.py PS3UPDAT.PUP out_folder [name filter] [keys/key_vault.h]

The game loads the firmware's SPU MP3 decoder (dev_flash/sys/external/flashMP3.pic). Neither the firmware nor the keys are
part of this repo; the package key is read from a local copy of RPCS3's rpcs3/Crypto/key_vault.h. Only use your own copy.
"""
import io
import os
import re
import struct
import sys
import tarfile
import zlib

from Crypto.Cipher import AES
from Crypto.Util import Counter


def key(src, name):
    body = re.search(name + r"\[0x[0-9A-Fa-f]+\]\s*=\s*\{([^}]*)\}", src).group(1)
    return bytes(int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]{2})", body))


def ctr(k, iv, data):
    return AES.new(k, AES.MODE_CTR, counter=Counter.new(128, initial_value=int.from_bytes(iv, "big"))).decrypt(data)


def sce_package(d, erk, riv):
    """decrypted sections of an SCE package"""
    magic, _, flags, _, meta, hsize, _ = struct.unpack(">4sIHHIQQ", d[:32])
    if magic != b"SCE\0":
        raise ValueError("not an SCE package")
    info = d[meta + 32:meta + 96]
    if not flags & 0x8000:
        info = AES.new(erk, AES.MODE_CBC, riv).decrypt(info)
    if any(info[16:32]):
        raise ValueError("wrong package key")
    head = ctr(info[:16], info[32:48], d[meta + 96:hsize])
    _, _, nsec, nkey = struct.unpack(">QIII", head[:20])
    keys = head[32 + 48 * nsec:]
    out = []
    for i in range(nsec):
        off, size, _, _, _, _, enc, ki, vi, comp = struct.unpack(">QQIIIIIIII", head[32 + 48 * i:80 + 48 * i])
        s = d[off:off + size]
        if enc == 3:
            s = ctr(keys[16 * ki:16 * ki + 16], keys[16 * vi:16 * vi + 16], s)
        if comp == 2:
            s = zlib.decompress(s)
        out.append(s)
    return out


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(1)
    want = sys.argv[3] if len(sys.argv) > 3 else ""
    src = open(sys.argv[4] if len(sys.argv) > 4 else "keys/key_vault.h", encoding="utf-8", errors="replace").read()
    erk, riv = key(src, "SCEPKG_ERK"), key(src, "SCEPKG_RIV")
    with open(sys.argv[1], "rb") as f:
        h = f.read(0x30)
        if h[:5] != b"SCEUF":
            sys.exit("not a PUP file")
        n = struct.unpack(">Q", h[0x18:0x20])[0]
        ents = [struct.unpack(">QQQQ", f.read(32)) for _ in range(n)]
        _, off, size, _ = next(e for e in ents if e[0] == 0x300)  # update_files.tar
        f.seek(off)
        upd = tarfile.open(fileobj=io.BytesIO(f.read(size)))
    count = 0
    for m in upd.getmembers():
        if not m.name.startswith("dev_flash_") or not m.isfile():
            continue
        for s in sce_package(upd.extractfile(m).read(), erk, riv):
            try:
                t = tarfile.open(fileobj=io.BytesIO(s))
            except tarfile.TarError:
                continue  # info sections
            for e in t.getmembers():
                if not e.isfile() or want not in e.name:
                    continue
                name = e.name.replace("\\", "/").lstrip("/")
                if ".." in name or ":" in name:
                    continue
                p = os.path.join(sys.argv[2], *name.split("/"))
                os.makedirs(os.path.dirname(p), exist_ok=True)
                with open(p, "wb") as o:
                    o.write(t.extractfile(e).read())
                print(name, e.size)
                count += 1
    print(count, "files")


if __name__ == "__main__":
    main()
