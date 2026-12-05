#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
base="$HOME/.local/share/rea-tools"
export JAVA_HOME="${JAVA_HOME:-$base/jdk-21.0.12.1+1/Contents/Home}"
export PATH="$JAVA_HOME/bin:$PATH"
headless="${GHIDRA_HEADLESS:-$base/ghidra_12.1.4_PUBLIC/support/analyzeHeadless}"
python3 tools/prepare_roms.py
"$headless" "$PWD/ghidra" Lexicon480L -import "$PWD/roms/host-68008-v410.bin" -loader BinaryLoader -loader-baseAddr 0x20000 -processor 68000:BE:32:default -scriptPath "$PWD/tools" -preScript SeedLexicon.java -analysisTimeoutPerFile 70 -log "$PWD/analysis/host.log"
"$headless" "$PWD/ghidra" Lexicon480L -import "$PWD/roms/hsp-z80-v410.bin" -loader BinaryLoader -loader-baseAddr 0 -processor z80:LE:16:default -scriptPath "$PWD/tools" -preScript SeedLexicon.java -analysisTimeoutPerFile 45 -log "$PWD/analysis/z80.log"
