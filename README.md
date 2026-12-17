# Armored Core: Verdict Day — Android (arm64) static recompilation

An attempt to run the PS3 game **Armored Core: Verdict Day** (BLES01898, EU) natively on
arm64 Android handhelds (target: AYN Odin 2 Portal, Snapdragon 8 Gen 2, 8 GB) by
**statically recompiling** the game's Cell PPU and SPU code to C and replacing the PS3
system libraries, RSX GPU and lv2 kernel with native implementations.

> **No game files are included and none ever will be.** You need your own copy of the
> game. Everything extracted or decrypted from it (EBOOT, SPU images, Ghidra databases,
> generated code) stays on your machine; see `.gitignore`.

## Status

Playable in parts, not finished. The PC test build gets through the menus, the garage and into mission 01,
drawn with Vulkan. An Android APK builds; an earlier OpenGL build ran on the Odin 2 Portal with very slow
gameplay, and the Vulkan build has not been tried on the device yet.

| Step | State |
| --- | --- |
| Decrypt EBOOT.BIN (retail disc SELF) to ELF | done (`tools/unself.py`) |
| Map executable: segments, 31 PRX imports / 496 functions, 24 SPU programs | done (`tools/elfinfo.py`) |
| Ghidra project (Cell PPU, PowerPC 64 BE + Altivec) | done (cross-check only) |
| PPU recompiler (PPC64 + VMX + Cell ops → C) | done: all 88k functions build for arm64; 722 tested functions match a reference interpreter |
| SPU recompiler (SPU → C, all 24 images) | done: 145 instruction kinds match a reference model on 29k random cases (`tests/spu_difftest.py`) |
| SPU runtime + SPURS | tasks/tasksets, event flags, event ports, DMA and atomics; job queue and LFQueue not yet |
| ELF loader, threads, lv2 syscalls (sync objects, memory, fs, time) | done for boot (`runtime/`) |
| HLE of PRX modules | partial: sysPrxForUser, cellFs, cellGame, cellSysutil, cellGcmSys, cellAudio (clock), pads, rtc, cellSpurs (tasks) |
| SDATA decryption (script archive, licenses) | done (`tools/unsdat.py`) |
| RSX (cellGcm command buffers) → Vulkan 1.3 | menus, garage, mission 01; volume textures and inline vertex arrays missing |
| Android APK, input, keyboard | builds and runs; custom Adreno driver loading not yet tried on the device |
| Movies | not decoded |

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the plan and
[docs/FINDINGS.md](docs/FINDINGS.md) for what has been learned about the executable.

## Getting started (your own disc dump)

Requirements: Python 3.13+ with `pycryptodome` and `Pillow`, Android NDK and SDK, CMake and Ninja, MSVC Build Tools
(PC test build), optionally Ghidra 12.x. The renderer needs Vulkan 1.3.

1. Mount your ISO (or use your extracted disc folder).
2. Get the decryption key table: download RPCS3's `rpcs3/Crypto/key_vault.cpp` into `keys/`
   (not distributed here).
3. Decrypt:
   ```
   python tools/unself.py <disc>/PS3_GAME/USRDIR/EBOOT.BIN game/EBOOT.elf keys/key_vault.cpp
   python tools/elfinfo.py game/EBOOT.elf analysis/eboot_info.json
   ```
4. Recompile the PPU and SPU code to C and build it for arm64 (Android NDK r27+):
   ```
   python recomp/ppu_gen.py game/EBOOT.elf gen
   python recomp/spu_gen.py gen/spu $(for f in game/spu/*.elf; do n=$(basename $f .elf | cut -d_ -f2); echo "$n=$f"; done)
   ./build.sh            # -> build/libppu.a
   ```
5. Decrypt the disc's SDATA files and boot the PC test build:
   ```
   python tools/unsdat.py <RPCS3 key_vault.h> --tree <disc> run/sdata
   tests/build_host.sh
   build/acvd_host.exe game/EBOOT.elf <disc> run/hdd0 run/sdata     # ACVD_LOG=0..3 for detail
   ```
   `tools/build_deps.sh host|android` (run by the build scripts when needed) fetches and builds glslang and
   libadrenotools in `third_party/`.
6. Android app: `ICON_SRC=<disc>/PS3_GAME/ICON0.PNG ./build_apk.sh` -> `build/apk/acvd.apk`. It contains code
   generated from your game: keep it to yourself. Put `EBOOT.elf`, `disc/`, `sdata/` in the app's files folder.
   An Adreno driver package (e.g. Turnip, `.adpkg.zip`) saved there as `driver.zip` replaces the system's.
7. Optional: differential tests on the PC (needs MSVC Build Tools for the host build):
   `python tests/difftest.py game/EBOOT.elf 300 1` (PPU) and `python tests/spu_difftest.py 200` (SPU)
8. Optional: Ghidra cross-check, `bash analysis/import.sh game/EBOOT.elf` (slow).

## Legal

This project contains only original tooling and runtime code. It does not contain or
distribute Sony or FromSoftware code, keys, firmware or game assets. Armored Core is a
trademark of FromSoftware / Bandai Namco. Use only with a copy of the game you own.

Built with the help of an AI assistant, primarily Claude.
