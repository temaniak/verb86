# verb86 by NK Stuff

The macOS AU and the macOS/Windows VST3 use the full 480L 4.10 factory bank, LARC scales, controller, HSP and JUCE editor. The verified 1.13.0 source catalog contains 144 programs across 16 banks and 18 algorithms. The menu retains the original slot numbers and released Program order. External firmware is selected in the editor. Audio is stereo at 48 kHz, with one sample of pipeline latency.

The source of the bank and the render loop is in `native/factory_bank.hpp` and `native/factory_playback.hpp`. The two plugin backends connect the same `native/larc_editor.cpp` to their host. VST3 exports the native IDs 0–244, including Program at ID 1. IDs 245 and 246 expose the editor’s Kill Dry and button action to host automation. JUCE provides the VST3 bypass and the standard factory program list. The set of VST3 host parameter IDs is fixed. The LARC panel shows the pages and active faders for the selected program.

## Build from local inputs

The audited full AU preparation directory contains generated factory includes, `catalog.json`, `bank-menu.json`, `larc-pages.json` and `builtin-au-audit.json`. Its bundle’s `Contents/Resources` holds the matching runtime cache. The user supplies the four ROM chips or the complete V4.10 archive at runtime. Generated tables, prepared caches and test evidence stay local.

To build the universal AU on a Mac with a local JUCE 8.0.14 checkout, set the paths and run the following from the source worktree.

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

The Mac comparison checks the standard VST3 factory program list and numeric parameter IDs, then compares stereo PCM to the audited AU on the same input. It triggers Doppler Play inside the render and compares live edits on Hall, Twin Delays, Random Hall, Prime Time and Stereo Adjust. Use `--arch x86_64 --slots 1.1 6.2` for a targeted translated-Intel run. The same test host accepts `--state` for session recall and `--gui` to instantiate the editor across three factory selections.

```sh
python3 tools/verify_verb86_vst3.py --host "$VSTHOST" --vst "$VST" \
  --au-report "$OUT/full-au-comparison.json" --au-host "$OUT/verb86-au-host" \
  --rom "$ROM" --out "$OUT/full-vst3-comparison.json"
```

On Windows use PowerShell with a locally accessible AU reference report and the verified ROM. The runner checks every factory program and compares its audio hash. Supply `-Fixture` to use an existing matching stereo fixture. The generator otherwise uses Python and NumPy.

```powershell
.\windows\Test-Verb86.ps1 -Build $build -Rom $rom -ReferenceAudit $referenceAudit
```

Windows builds keep prepared resources outside the VST3 bundle. Put the matching
full prepared resource tree in the current user's application-data directory
under NK Stuff/verb86/1.13.0/Resources, or use an absolute VERB86_RESOURCES
override when running the host. Include factory-pages.inc along with the other
locally generated includes. Load your own verified V4.10 ROM in the editor.
