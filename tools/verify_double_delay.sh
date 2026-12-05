#!/bin/bash
set -euo pipefail

cd "$(dirname "$0")/.."
trace_dir="$(./tools/run_preset.sh 1 32)"
experiment_dir="$(python3 -m src.experimental_render "$trace_dir")"
export LEXICON_PRESET_DIRECTORY="$trace_dir"
export LEXICON_EXPERIMENT_DIRECTORY="$experiment_dir"
python3 -m unittest discover -s tests -v
python3 src/z80_loader.py
printf '%s\n' "$experiment_dir"
