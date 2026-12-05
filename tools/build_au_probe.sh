#!/bin/bash
set -euo pipefail

cd "$(dirname "$0")/.."
preparation="${1:?Supply the local Hall preparation report}"
host="${2:?Supply the generated host specializations}"
z80="${3:?Supply the generated Z80 specializations}"
output="${4:-analysis/local/controller-aot-v410/larc-all-v410/candidate}"
delay_preparation="${5:-analysis/local/controller-aot-v410/larc-v410/delay-lines/report.json}"
maps="${6:-analysis/local/controller-aot-v410/larc-v410/maps}"
mkdir -p "$output"
temporary="$(mktemp -d "$output/.build.XXXXXX")"
trap 'rm -rf -- "$temporary"' EXIT

bundle="$temporary/Lexicon480LProbe.component/Contents"
mkdir -p "$bundle/MacOS" "$bundle/Resources"
python3 -B -m tools.build_larc_scales "$maps" "$temporary/larc-scales.inc"
"${CXX:-clang++}" -std=c++20 -arch arm64 -O3 -flto=thin -Wall -Wextra -Werror \
    -DLEX480_PRECOMPILED_HOST -DLEX480_PRECOMPILED_Z80 -I native -I "$temporary" -bundle \
    native/au_probe.cpp native/hsp.cpp native/pcode_cpu.cpp native/live_controller.cpp "$host" "$z80" \
    -framework AudioToolbox -framework CoreFoundation -o "$bundle/MacOS/Lexicon480LProbe"
"${CXX:-clang++}" -std=c++20 -arch arm64 -O3 -Wall -Wextra -Werror -I native \
    tools/au_probe_smoke.cpp -framework AudioToolbox -framework CoreFoundation -o "$temporary/au-probe-smoke"

python3 - "$bundle" "$preparation" "$delay_preparation" <<'PY'
import json
from pathlib import Path
import plistlib
import sys

from src.experimental_prom import build_proms
from src.factory_smoke import load_diagnostics
from src.native_hsp import NativeProms

bundle = Path(sys.argv[1])
prepared = []
for manifest, preset in zip(sys.argv[2:], ("1.1", "6.2")):
    report = json.loads(Path(manifest).read_text())
    directory = Path(report["prepared"]).resolve()
    if report["preset"] != preset or not (directory / "board.state").is_file():
        raise SystemExit(f"Missing prepared factory {preset} in {manifest}")
    prepared.append(str(directory))
(bundle / "Resources/prepared-paths.txt").write_text("\n".join(prepared) + "\n")
rows, candidates = NativeProms(build_proms(load_diagnostics())).images()
(bundle / "Resources/experimental-proms.bin").write_bytes(bytes(rows) + bytes(candidates))
component = {"name": "Local DSP: 480L Hall and Delay", "type": "aufx", "subtype": "L48P", "manufacturer": "Loc4",
             "factoryFunction": "Lex480ProbeFactory", "version": 0x10300, "sandboxSafe": False}
info = {"CFBundleExecutable": "Lexicon480LProbe", "CFBundleIdentifier": "local.dsp.lex480l.hallprobe",
        "CFBundlePackageType": "BNDL", "CFBundleShortVersionString": "1.3.0", "CFBundleVersion": "5",
        "CFBundleName": "Lexicon480LProbe", "AudioComponents": [component]}
(bundle / "Info.plist").write_bytes(plistlib.dumps(info))
PY

plutil -lint "$bundle/Info.plist"
codesign --force --sign - "$temporary/Lexicon480LProbe.component"
destination="$output/Lexicon480LProbe.component"
if [[ -e "$destination" ]]; then
    mv "$destination" "$output/previous-$(date +%Y%m%d-%H%M%S).component"
fi
mv "$temporary/Lexicon480LProbe.component" "$destination"
mv "$temporary/au-probe-smoke" "$output/au-probe-smoke"
file "$destination/Contents/MacOS/Lexicon480LProbe"
