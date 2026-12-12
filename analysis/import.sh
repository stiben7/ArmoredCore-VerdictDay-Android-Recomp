#!/bin/bash
# usage: analysis/import.sh path/to/EBOOT.elf
# Imports the decrypted EBOOT into a headless Ghidra project (analysis/ghidra, never committed)
# as Cell PPU (PowerPC 64 BE, Altivec, 32-bit addressing) and runs full auto-analysis.
export JAVA_HOME="${JAVA_HOME:-C:/Program Files/Android/Android Studio/jbr}"
GHIDRA=${GHIDRA:-/c/Tools/ghidra_12.2_PUBLIC}
A=$(cd "$(dirname "$0")" && pwd -W 2>/dev/null || pwd)
"$GHIDRA/support/analyzeHeadless.bat" "$A/ghidra" acvd -import "$1" -overwrite \
  -processor "PowerPC:BE:64:A2ALT-32addr" -cspec default \
  -analysisTimeoutPerFile 14400 -scriptPath "$A/scripts" -postScript ExportSummary.java "$A/out" \
  > "$A/out/import.log" 2>&1
tail -5 "$A/out/import.log"
