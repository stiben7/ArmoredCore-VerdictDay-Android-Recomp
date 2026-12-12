# Findings: BLES01898 (EU, v01.01 disc, APP_VER 01.00)

## Disc layout

- `PS3_GAME/USRDIR/EBOOT.BIN` — retail SELF, key revision 0x1C (firmware 4.46 app keys),
  self type 3 (application), PS3_SYSTEM_VER 04.46.
- `USRDIR/bind/dvdbnd5_layer0.bhd` + `dvdbnd_layer0.bdt` (5.5 GB) — FromSoftware BHD5/BDT
  archive (same family as Dark Souls' dvdbnd).
- `USRDIR/bind/script.bhd.sdat`, `script.bdt.sdat` — script archive in NPDRM SDAT
  containers (need EDAT/SDAT decryption).
- `USRDIR/movie/jp/*.pam` — PAMF movies (cellSail playback).
- `USRDIR/license/net_license*.bin.sdat` — online licence blobs (not needed offline).

## EBOOT.elf

- ELF64 big-endian, PPC64 (machine 0x15), entry OPD at 0x01D17120.
- Segment 0 (R-X) 0x00010000, 0x1C48168 bytes; segment 1 (RW) 0x01C60000, file 0x1A5B10,
  mem 0x5CC828. TLS segment at 0x01DDC424.
- `.text` 0x00010240, 0x1A5B4B4 bytes ≈ **6.9 M instructions**: 428 k `b`, 379 k `bc`,
  82 k `bcctr` (indirect: virtual calls + switch tables), 86 k scalar FP, 190 k FP
  loads/stores, 60 k Altivec ops + 82 k Altivec loads/stores, 332 `sc` (direct lv2 syscalls).
- 31 imported PRX modules, 496 functions: cellSysutil, cellSysmodule, cellGcmSys, cellNetCtl,
  sceNp, cellGame, cellSpursJq, sceNpCommerce2, sys_io, sys_fs, cellRtc, cellPngDec,
  cellSpurs, cellAudio, cellSail, cellPamf, sys_net, sceNp2, cellVoice, cellUserInfo,
  cellSync, cellHttp, cellHttpUtil, cellMic, cellSysutilAvconfExt, sceNpTrophy, cellJpgEnc,
  cellPngEnc, cellSsl, cellSysutilAvc2, sysPrxForUser.
- 24 embedded SPU ELFs (356 KB total). 18 have entry 0xC8 (SPURS job binaries, used through
  cellSpursJq); the others (entries 0x3070/0x3050/0x3090/0x10D0/0x248/0x2C40) are larger
  task/kernel-style images.
