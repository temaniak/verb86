#!/bin/bash
set -euo pipefail

cd "$(dirname "$0")/.."
repo="$PWD"
installations="$HOME/.local/share/rea-tools"
headless="${GHIDRA_HEADLESS:-$installations/ghidra_12.1.4_PUBLIC/support/analyzeHeadless}"
if [[ ! -x "$headless" ]]; then
    headless="$(command -v analyzeHeadless || true)"
fi
project="${LEXICON_GHIDRA_PROJECT_DIR:-$repo/ghidra}"
if [[ -z "$headless" || ! -f "$project/Lexicon480L.gpr" ]]; then
    echo "Ghidra analyzeHeadless and the existing Lexicon480L project are required." >&2
    exit 1
fi
bundled_jdk="$installations/jdk-21.0.12.1+1/Contents/Home"
if [[ -z "${JAVA_HOME:-}" && -x "$bundled_jdk/bin/java" ]]; then
    export JAVA_HOME="$bundled_jdk"
fi
if [[ -n "${JAVA_HOME:-}" ]]; then
    export PATH="$JAVA_HOME/bin:$PATH"
fi

preset=6.2
runtime_plan=
live_mode=
while [[ "$#" -gt 0 ]]; do
    case "$1" in
        --preset) preset="${2:?Missing preset}"; shift 2 ;;
        --runtime-plan) runtime_plan="${2:?Missing runtime plan}"; shift 2 ;;
        --batch) runtime_plan="@batch=${2:?Missing batch plan}"; shift 2 ;;
        --prepare-live) runtime_plan="@prepare-live=${2:?Missing live preparation plan}"; shift 2 ;;
        --live) live_mode=@live; shift ;;
        --live-bounded) live_mode=@live-bounded; shift ;;
        *) break ;;
    esac
done
if [[ "$#" -gt 2 || ! "$preset" =~ ^[0-9]{1,2}\.[0-9]$ || ( -n "$live_mode" && -n "$runtime_plan" ) ]]; then
    echo "Usage: $0 [--preset bank.program] [--runtime-plan file | --batch file | --prepare-live file | --live | --live-bounded] [idle-passes [delay-delta]]" >&2
    exit 1
fi
python3 "$repo/tools/prepare_roms.py" >&2
mkdir -p "$repo/analysis/local"
output="$(mktemp -d "$repo/analysis/local/preset.XXXXXX")"
# Launcher's private Java preferences go under a writable location on this Mac.
ghidra_home="$(mktemp -d "${TMPDIR:-/tmp}/lexicon-ghidra.XXXXXX")"
trap 'rm -rf -- "$ghidra_home"' EXIT
export JAVA_TOOL_OPTIONS="${JAVA_TOOL_OPTIONS:+$JAVA_TOOL_OPTIONS }-Duser.home=$ghidra_home"

script_args=("$repo" "$output" "${1:-1}" "${2:-0}" "$preset")
if [[ -n "$live_mode" ]]; then
    printf 'L480 DIR %s\n' "$output"
    "$headless" "$project" Lexicon480L -process host-68008-v410.bin -readOnly \
        -noanalysis -scriptPath "$repo/tools" -postScript TracePreset.java "${script_args[@]}" "$live_mode" \
        -log "$output/ghidra.log"
    exit
fi
if [[ -n "$runtime_plan" ]]; then
    script_args+=("$runtime_plan")
fi
success='Lexicon 480L preset and diagnostic WCS checks passed'
if [[ "$runtime_plan" == @prepare-live=* ]]; then
    success='Lexicon 480L live factory preparation finished'
fi
if ! "$headless" "$project" Lexicon480L -process host-68008-v410.bin -readOnly \
    -noanalysis -scriptPath "$repo/tools" \
    -postScript TracePreset.java "${script_args[@]}" \
    -log "$output/ghidra.log" >"$output/console.log" 2>&1 ||
    ! rg -q "$success" "$output/console.log"; then
    tail -30 "$output/console.log" >&2
    echo "Ghidra trace failed. Logs are in $output." >&2
    exit 1
fi
printf '%s\n' "$output"
