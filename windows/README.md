# verb86 by NK Stuff

The macOS AU and the macOS/Windows VST3 share the 480L 4.10 factory bank, LARC scales, controller, HSP and JUCE editor. The source catalog contains 146 programs across 16 banks and 20 algorithms. The working bank exposes 145 presets, including 9.7 Stereo Parametric EQ and 9.9 Mono Parametric EQ. Stereo Adjust 9.2 is hidden in the LARC picker and the AU factory list. Its published Program coordinate 139 reads `Unavailable` in indexed host menus. 9.7 and 9.9 are appended at Program coordinates 144 and 145. Existing preset numbers and Program indices are preserved. External firmware is selected in the editor. The stereo engine runs at 48 kHz with one sample of pipeline latency per machine. AU and VST3 convert between the session and engine sample rates and report latency in host samples.

The source of the bank and the render loop is in `native/factory_bank.hpp` and `native/factory_playback.hpp`. The two plugin backends connect the same `native/larc_editor.cpp` to their host. VST3 exports the native IDs 0–244 and 248–281, including Program at ID 1. IDs 245–247 expose Kill Dry, LARC Action and Global Dry/Wet. JUCE provides the VST3 bypass and the standard factory program list. The LARC panel shows the pages and active faders for the selected program.

## Machines and outputs

Use the configuration button below the bank selector to choose Single, Stereo Split, Mono Split or Cascade. In a split or cascade, **MACH A/B** selects the machine for program loading and fader changes. The two programs, edits, Kill Dry switches and configuration are stored in the session. Each plug-in instance reads one ROM source for both machines. Projects from the previous release retain the existing Single behavior and published parameter IDs.

Main and Aux are stereo output buses. VST3 exposes Aux as an optional bus. AU hosts can request two output elements before initialization. With a single stereo output, the editor can monitor Main, Aux or an equal-gain fold-down in the split modes. Cascade sends the integer PCM output of A to B and aligns Aux with Main for the host's two-sample latency compensation. Mono Split feeds each selected physical input to both input channels of its assigned engine.

The internal hosts accept `--dual-machines` to check the routed audio and session recall. Point `LEX480_ROM_SELECTION_FILE` at a file containing the absolute path to the V4.10 archive. The native 68008 study is recorded in [Native Host 68008](../docs/Native-Host-68008.md).

## Build from local inputs

The audited full AU preparation directory contains generated factory includes, `catalog.json`, `bank-menu.json`, `larc-pages.json` and `builtin-au-audit.json`. Its bundle’s `Contents/Resources` holds the matching runtime cache. The user supplies the four ROM chips or the complete V4.10 archive at runtime. Generated tables, prepared caches and test evidence stay local.

Generate and audit the catalog on a Mac with a local JUCE 8.0.14 checkout. Use the previous product build to compare the PCM for existing presets. The EQ verification uses the original 68008 and matching local V4.10 captures. [Control and measurement details](../docs/V410-EQ.md)

```sh
python3 -B -m tools.build_factory_reverbs --out "$FACTORY" --juce-source "$JUCE" \
  --builtin-ids 03 25 69 6a 6b 78 89 04 05 13 12 0b 0f 82 32 70
python3 -B -m tools.verify_builtin_au --out "$FACTORY" --previous "$PREVIOUS_FACTORY" \
  --previous-verb86 "$PREVIOUS_VERB86_BINARY" "$PREVIOUS_AU_HOST"
```

Build and verify the universal AU from the source worktree.

```sh
python3 tools/build_verb86.py --reference "$FACTORY" --stage "$AOT" --juce "$JUCE" --out "$OUT"
python3 tools/verify_verb86.py --reference "$FACTORY" --candidate "$OUT/verb86.component" --rom "$ROM" --out "$OUT"
```

The VST3 uses the same inputs. `LEX480_SPECIALIZATIONS` points to the local original controller's generated host and Z80 specializations. On macOS add `-DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"` and `-DCMAKE_OSX_DEPLOYMENT_TARGET=12.0` to configure the universal build. On Windows use the VS 2022 x64 generator. Both targets build outside plugin scan directories.

```sh
cmake -S windows -B "$BUILD" -DCMAKE_BUILD_TYPE=Release \
  -DLEX480_JUCE_SOURCE="$JUCE" -DLEX480_SPECIALIZATIONS="$AOT" \
  -DLEX480_GENERATED="$FACTORY" -DLEX480_RESOURCES="$RESOURCES"
cmake --build "$BUILD" --config Release --target Lex480Probe_VST3 Lex480Vst3Host
```

## Internal host

The Mac comparison checks the standard VST3 factory program list and numeric parameter IDs, then compares stereo PCM to the audited AU on the same input. It triggers Doppler Play inside the render and compares live edits on Hall, Twin Delays, Random Hall, Prime Time and MS Decode (9.4). Use `--arch x86_64 --slots 1.1 6.2` for a targeted translated-Intel run. The same test host accepts `--state` for session recall and `--gui` to instantiate the editor across three factory selections.

```sh
python3 tools/verify_verb86_vst3.py --host "$VSTHOST" --vst "$VST" \
  --au-report "$OUT/full-au-comparison.json" --au-host "$OUT/verb86-au-host" \
  --rom "$ROM" --out "$OUT/full-vst3-comparison.json"
```

On Windows use PowerShell with a locally accessible AU reference report and the verified ROM. The runner checks every factory program and compares its audio hash. Supply `-Fixture` to use an existing matching stereo fixture. The generator otherwise uses Python and NumPy.

```powershell
.\windows\Test-Verb86.ps1 -Build $build -Rom $rom -ReferenceAudit $referenceAudit
```
