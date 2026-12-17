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
- The same pattern with a mask bound (`rlwinm rI,rS,2,22,29`) or a nearby `cmplwi` on another
  register under-counted tables; the compare is now only a minimum and entries are taken while they
  point at nearby code (1054 tables, 505 unresolved `bctr`, mostly import stubs).
- CellVideoOutState: state 0 = ENABLED (2 = PREPARING), scanMode 1 = PROGRESSIVE (0 = interlace).
  The engine's resolution switch only accepts 720p as progressive; otherwise it raises a
  Dantelion2 panic ("It failed in the initialization of resolution") and writes to address 0.

## SPU and SPURS (recomp/spu_gen.py, runtime/spu_rt.c, runtime/spurs.c)

- 24 SPU ELFs are embedded in the EBOOT (file names in game/spu/ use EBOOT file offsets; guest
  address = offset + 0x10000). Tasks link at 0x3000 (entries 0x3050/0x3070/0x3090), SPURS jobs at
  0x80 with entry 0xC8 (18 of them), plus a few other images.
- Each image becomes one C function. Direct branches are gotos; indirect branches (returns, tables,
  function pointers) go through a switch over every known entry: branch targets, return addresses,
  `ila` constants and code addresses found in the image's data. A branch outside the image returns
  to the runtime with the target in `pc`.
- Registers use the same byte-reversed layout as PPU vectors; the preferred slot is `u32[3]`.
- The task library reaches the kernel through the taskset context at LS 0x2700: it loads
  `tasksetMgmtAddr` from 0x2FB8 (= 0x2700) and calls the words at +184 (taskset address), +196
  (syscall entry, here 0xA70, caught by the runtime) and +212 (task id). The exit code is stored
  at 0x2FD0 before syscall 0 (exit).
- Task start registers: r3 = the 16-byte task argument, r4 = { taskset argument, SPURS address }
  as big-endian doublewords (the task passes doubleword 0 to `cellSpursEventFlagSet`).
- `_cellSpursTaskAttributeInitialize` as called by the game is (attr, revision, sdk, elf, context,
  argument*); r9/r10 hold unrelated values.
- First tasks: spu_00 = "Core_Graphics" server (reads its control block, then waits on a lock-line
  reservation); spu_01 = copy task (256 KB main memory to RSX local memory in 16 KB DMA chunks,
  then sets event flag bit 2); spu_02 = four workers fed by a SPURS LFQueue.
- Current stop: the SPURS job queue (`_cellSpursCreateJobQueue*`, `cellSpursJobQueuePort*`) and
  `_cellSpursLFQueue*` are not implemented. RPCS3 has no HLE for the job queue (it runs Sony's
  firmware module), so its format has to come from the game's calls and the job binaries.

### SPURS LFQueue and the task-kernel module ID

- `_cellSpursLFQueueInitialize(tasksetOrSpurs, queue, buffer, size, depth, direction)` uses the CellSyncLFQueue
  layout; the owner (taskset) goes into `m_eaSignal` (+0x70). The game's zlib stream queue is PPU2SPU, 16 x 32 bytes.
  The PPU push side follows RPCS3's cellSync port; the SPU pop side is the game's own library code.
- Every SPU-side SPURS library call first checks its context: LS 0x1E8 must hold the module ID "TK"
  (SpursKernelContext.moduleId), the task's context-save address (LS 0x2798) must be non-zero, and the stack's LS
  blocks must be set in the LS pattern at 0x27A0. Without "TK" each call fails with 0x80410909, and the zlib worker
  ignores the error and completes a pop it never got, which makes the queue look full to the PPU.
- `CellUserInfoUserList` is 16 user IDs (64 bytes) and `CellUserInfoUserStat` is 0x48 bytes. Clearing more
  overwrote saved registers in the caller's stack frame.

### Debugging aids

- `ACVD_WATCH=<guest hex addr>` (Windows host build): logs every write to that word, with the host code offset,
  the guest thread's back-chain and the value after the write.
- `ACVD_DUMP=addr[,*addr]` prints 64 bytes per address in the crash report (`*` follows a pointer).
- `ACVD_SPU_TRACE=1` logs every MFC command and, for putllc, the bytes changed and the SPU link register.

### RSX flip semaphore and SPU-filled command buffers

- Label 1 (`label_addr + 0x10`) is the flip semaphore: real hardware clears its 16 bytes on every flip, and the
  engine's FIFO waits for it to be 0 (`SEMAPHORE_ACQUIRE` 0x10 == 0) before reusing a display buffer.
- Semaphore acquires must block. Timing out lets the RSX run into gaps the SPU has not filled yet.
- Dantelion2's DLGfxSpuManager: the "Core_Graphics" SPU task writes command blocks into the command buffer and
  sends the new end pointer as `data3` (its out-mailbox value) on SPU event port 4. The PPU sets
  `current = end - 256` and goes on writing.
- `cellGcmSetPrepareFlip` must call the context's own callback (`ctx->callback`, +0xC) when the context is full.
  Calling the default callback moved the engine's write pointer into another segment, which caused
  "insufficient nop hole".

## Renderer (first light)

- `runtime/rsx.c` is the state tracker: the FIFO thread in gcm.c forwards every method that it does not handle
  itself (jumps, calls, semaphores, flips) to `rsx_method`, which keeps the register file, the vertex program
  store (0x1E9C/0x0B80) and constants (0x1EFC/0x1F00), and batches BEGIN_END + DRAW_ARRAYS/DRAW_INDEX_ARRAY
  ranges into one `RsxDraw`.
- `rsx_vp.c` / `rsx_fp.c` translate RSX vertex/fragment microcode to GLSL. FP words are halfword-swapped;
  an instruction that reads a constant is followed by a 16-byte constant slot. IFE/LOOP/REP targets are
  `offset >> 2` in slot units. VP constants live in a uniform block (Adreno only guarantees 256 vertex vec4s).
- `gfx_vk.c` (Vulkan 1.3, dynamic rendering): render targets keyed by surface offset, row 0 = top like guest
  memory. Textures: DXT passed to the GPU, others decoded on the CPU; remap done by the image view. Vertex
  attributes keep their PS3 type where Vulkan has it (byte-swapped), and models in video memory stay converted
  from frame to frame in blocks of 512 vertices. SPIR-V (glslang) and the pipeline cache are saved under run/.
- Blend equation 0x8006 (ADD) has bit 0 clear: do not use low bits of it as flags.
- Env: `ACVD_GFX=0` disables, `ACVD_DUMP_FRAMES=N` writes run/frames/*.bmp, `ACVD_DUMP_SHADERS=1` keeps GLSL.
- First run: the autosave CAUTION screen and the install NOTICE render correctly (2D UI; 4 programs).
  The game then waits for the OK button: pad input is next.

## Pad input and the HDD data install

- `runtime/input.c`: port 0 from XInput + keyboard on Windows (arrows d-pad, WASD left stick, numpad 8/4/5/6
  right stick, K cross, L circle, J square, I triangle, Q/E L1/R1, 1/3 L2/R2, Enter start, Backspace select,
  Z/C L3/R3). `ACVD_PAD_SCRIPT="cross@20,start@31.5"` presses buttons (150 ms) at given seconds, for tests.
- CellPadData: button[1] = 0x70 | len/2, [2]/[3] digital, [4..7] right x/y, left x/y, [8..19] pressures;
  len 8 / 20 (press mode) / 24 (sensor mode) from cellPadSetPortSetting.
- After the install NOTICE (cross = OK on this EU build) the game copies USRDIR/bind/dvdbnd5_layer0.bhd and
  dvdbnd_layer0.bdt (5.5 GB), unchanged, to /dev_hdd0/game/BLES01898_INSTALL, then writes USRDIR/install.dat (a UTF-16
  build date) and reopens everything from there. The copy is not frame-paced: the same build took 26 s in one run and
  ~25 min in another (cause of the slow run unknown; the drives read at 400+ MB/s).
- Instant install (fs.c): writes to the installed bind/ files are dropped, the disc handle being copied from skips its
  reads, and later reads of the installed files are served from the disc. The game copies even if the files already
  exist, so an overlay alone is not enough. `ACVD_REAL_INSTALL=1` does the real copy.
- cellGame: ContentPermit must return the directory of the last DataCheck (disc after BootCheck, /dev_hdd0/game/<dir>
  for installed or just-created data, empty strings if absent) and write PARAM.SFO for created data. Always returning
  the disc made the install end in "An error occurred while saving game data" and repeat on every boot.

## System events and the sign-in dialog

- System events (sysutil_post in hle.c) are queued and delivered to the registered callbacks from the game's
  cellSysutilCheckCallback.
- cellNetCtlNetStartDialogLoadAsync posts LOADED (0x801) + FINISHED (0x802); UnloadAsync returns "cancelled"
  (0x80130190) and posts UNLOADED (0x803). In "You are not signed in", OK retries and Cancel starts offline.
- From there: FROM SOFTWARE logo, "Import Save Data", pilot Setup, Select Emblem.
- Open: full-screen menus look too dark (they are the first to use the fp16 32x32..8x8 downsample targets, so maybe
  exposure/tone mapping); Select Emblem says DLC catalog data is missing (unknown if normal without DLC);
  cellSaveDataAutoLoad2/AutoSave2 and the SPURS job queue are still unimplemented, so nothing is saved.
