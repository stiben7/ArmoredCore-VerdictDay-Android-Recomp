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

## PPU recompiler notes (recomp/ppu_gen.py)

- Functions are seeded from function descriptors (OPD pairs `(code, toc)` found anywhere in
  data: 48k), `bl` targets and the entry point: 88,016 functions, ~7.0 M instructions emitted.
- The linker uses **five TOC bases** (0x1D9CA50, 0x1DACA2C, 0x1DBCA0C, 0x1DCC8C8, 0x1DDC834);
  cross-TOC calls go through stubs `std r2,40(r1); addis r2,r2,X; addi r2,r2,Y; b target`.
- Switch tables (SDK GCC): `lwz rT,off(r2)` loads a table of s32 offsets relative to the table,
  then `lwzx; extsw; add; mtctr; bctr`, bounded by `cmplwi` (sometimes on a copy of the index,
  or only by an `rlwinm` mask). 814 tables resolved; ~250 remaining `bctr` sites fall back to
  an indirect call and will report their address if hit. ~475 `bctr` are import stubs.
- Cell-only `lvlx` (368 uses) is handled by the runtime; Ghidra's PPC spec can't decode it.
- Code reached by backward jumps from a function's entry is emitted in address order, so the
  C function starts with `goto L_<entry>` (bug found by the differential test).
- Testing: Unicorn's PPC64 can't be used as a reference (MSR writes ignored, so no FP/VMX, and
  stores are not committed in 32-bit 970 mode). tests/ppcref.py is an independent interpreter.
  Result: 722 functions (541 random + 181 FP/VMX-heavy) match; the only difference seen is the
  NaN sign on the x86 host (PPC and arm64 both produce 0x7FC00000).

## Boot path (runtime/)

- Imports: 496 functions in 31 modules; names come from FNIDs (SHA-1 of name + suffix, first
  4 bytes little-endian). Each stub slot gets a descriptor whose code address is in 0xFF000000+,
  which the dispatcher routes to HLE.
- Startup matches lv2: r3..r10 = argc, argv (u64 pointers), envp, envc, thread id, TLS image
  address/file size/memory size; r11 = entry descriptor, r12 = malloc page size. TLS block =
  0x30-byte system area + image, r13 = block + 0x7030. The engine (FromSoftware "Dantelion2")
  reads argv[0], so it must be "/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN".
- CellFsStat is 0x34 bytes: its 64-bit fields are only 4-byte aligned (a 0x38-byte layout
  overwrote the fd stored right after it).
- Data: bind/dvdbnd5_layer0.bhd + dvdbnd_layer0.bdt (5.5 GB BHD5/BDT archive), and
  bind/script.bhd/.bdt as SDATA (NPD v3, flags 0x0100003C; decrypt to BHF3/BDF3 binders).
- Some switch tables are found through a second pointer: `lwz r30,X(r2)` in the prologue, then
  `lwz r11,d(r30)` at the switch. Following it raised resolved tables from 814 to 1012.
- Current stop: after GCM init, the main thread creates SPURS tasks and polls for them with
  30 us sleeps. SPU execution is the next requirement.
