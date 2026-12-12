# Architecture plan

Same pipeline as the PSO BB Android port (Ghidra p-code → C → NDK clang), adapted to the
PS3. The game is not emulated instruction by instruction at run time: every PPU and SPU
function is translated ahead of time to C and compiled for arm64.

```
EBOOT.BIN --unself--> EBOOT.elf --Ghidra--> p-code --gen--> C (one function per guest fn)
                                                               |
       runtime (guest memory, lv2 syscalls, PRX HLE, RSX->Vulkan, SPU) + NDK clang --> APK
```

## Guest model

- **Memory**: one 4 GB host reservation; guest addresses are 32-bit (PS3 user space).
  Main memory 0x00010000+, RSX local memory mapped at 0xC0000000, stack/TLS areas as lv2
  lays them out. All guest loads/stores are big-endian → byte-swapped on arm64 (`rev`).
- **PPU**: 32 GPRs (64-bit), 32 FPRs, 32 VRs (Altivec, mapped to NEON), CR, LR, CTR, XER,
  FPSCR. Functions are reached through OPD descriptors (entry, TOC); `bl` becomes a C call,
  `bctr`/`bctrl` go through a sorted address → function table.
- **Threads**: `sys_ppu_thread_create` → pthreads, one `Cpu` context each. lwmutex,
  mutex, cond, event queues, semaphores implemented on host primitives.
- **SPU**: the game ships 24 SPU images (SPURS jobs and tasks, ~350 KB). They get their own
  recompiler (SPU ISA → C, 128-bit registers on NEON) and run on host threads with a
  256 KB local store each; MFC DMA = memcpy against guest memory, channels/mailboxes as
  queues. SPURS itself (kernel, job queue, taskset) is reimplemented on the host.
- **Imports**: 31 PRX modules / 496 functions resolved by FNID to native HLE
  implementations (stubs first, then real behaviour as the game needs it).

## Big pieces, in order

1. PPU recompiler: export p-code for all functions, generate C, build for arm64, run
   leaf functions differentially against a reference (Unicorn PPC or RPCS3 on PC).
2. Boot path: process init, TLS, `sys_prx_*`, `sys_fs` (BHD5/BDT archive opened through
   cellFs on the host disc folder), sysutil callbacks.
3. SPU recompiler + SPURS.
4. RSX: parse cellGcm command buffers (NV40-class methods), translate vertex/fragment
   programs (RSX microcode) to SPIR-V/GLSL, render with Vulkan (Adreno 740).
5. Audio (cellAudio → AAudio), movies (cellSail/PAMF: AVC + ATRAC3plus → MediaCodec/FFmpeg),
   input (cellPad ← Android gamepad), saves (cellSaveData → app files).
6. APK packaging, performance work (frame pacing, shader cache).

Online (sceNp*, cellHttp/Ssl, cellVoice) is out of scope: the official servers are gone.
