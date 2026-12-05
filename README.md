# Lexicon 480L local emulator research

This project runs original Lexicon 480L V4.10 factory programs on an offline hardware model. The main regression programs are 6.2 Double Delay and 1.1 Large Hall. Keep ROM files and all derived WCS pages local.

The local AU exposes 75 factory programs. [Factory patches, internal AU measurements and listening WAVs](docs/Factory-Reverbs-V410.md)

The Ghidra harness runs the original 68008 preset selection and both Z80 loaders from a staged post-discovery board state. It recovers the active WCS pages, including factory parameter changes. The HSP model follows both original pages through the digital bus paths and traces the arithmetic PROM inputs on each master clock. The opt-in profile produces PCM with replaceable PROM candidates and experimental ARU operations. See the [experimental results and assumptions](docs/Double-Delay-Experimental.md), [PROM address and diagnostic analysis](docs/Double-Delay-Prom-Analysis.md), and [initialization findings](docs/Double-Delay-Progress.md).

## Source checkout

This private repository contains the emulator sources, build and test scripts, and small text regression fixtures. Firmware images, generated startup states and WCS pages, Ghidra databases, audio renders, and plugin builds stay local. Bring your own V4.10 ROM and generate the local inputs before running the firmware-dependent tools.

The current plugin target is a macOS Audio Unit. A Windows clone is a source checkout, not a buildable Windows plugin yet: a Windows VST3 target and a portable build and test path are still needed.

## AU ROM import

AU 1.9.0 is a universal `arm64` and `x86_64` component for macOS 12 or later. In the editor, click **LOAD ROM** and choose the original V4.10 ZIP or a folder with `480L_ROM1` through `480L_ROM4`. This workspace's archive is `roms/480L-v410.zip`. The auxiliary diagnostic dump is optional. The importer validates all four chip images and reads them in place. `~/Library/Application Support/Local DSP/480/rom-v410-source.txt` stores the selected path. Before import the AU passes the input through with its normal one-frame latency.

Compressed V4.10 startup states and instruction tables live inside the component. Their guest ROM regions are supplied at runtime from the selected chips. Build with `python3 -B -m tools.build_factory_reverbs` and use `--juce-source` to point to a local JUCE 8.0.14 checkout if needed. Run `python3 -B -m tools.verify_rom_import` to test the universal bundle with a separate ROM selection file. The x86_64 test uses Rosetta on Apple Silicon.

## Reproduce locally

```sh
python3 tools/prepare_roms.py
python3 src/z80_loader.py
trace_dir="$(./tools/run_preset.sh 1 32)"
LEXICON_PRESET_DIRECTORY="$trace_dir" python3 -m unittest discover -s tests -v
python3 -m src.prom_analysis "$trace_dir" > "$trace_dir/prom-audit.log"
python3 -m src.double_delay "$trace_dir" --check-dam --attempt-wav > "$trace_dir/audio-and-dam.log"
```

The Z80 regression checks both 480-byte blocks in the zero-rotation path. The direct Ghidra run derives the factory rotation from the host, runs both loaders, verifies seven diagnostic cartridge blocks, and exercises the original live parameter handler with 32 extra units on Delay 1 L. The first argument sets the number of emulated main-loop passes between commands. Omitting both arguments captures the stock preset alone. The PROM audit also writes `prom-addresses.csv` with the address groups on every clock of both active pages.

The last command checks the timing of an externally driven marker at the DAM read strobes and attempts silence, left, right, and stereo impulses at 48 kHz. The strict mode exits with status 2 and records the first unresolved arithmetic. All captures and reports stay in `analysis/local/`.

## Experimental WAV render

```sh
trace_dir="$(./tools/run_preset.sh 1 32)"
experiment_dir="$(python3 -m src.experimental_render "$trace_dir" --compare-variants)"
LEXICON_PRESET_DIRECTORY="$trace_dir" LEXICON_EXPERIMENT_DIRECTORY="$experiment_dir" \
  python3 -m unittest discover -s tests -v
python3 src/z80_loader.py
```

This writes labeled 48 kHz stereo WAVs, `report.json` with diagnostics and PCM hashes, and `prom-provenance.csv` with a provenance mask for every row. `--control-prom` and `--coefficient-prom` accept local 512-byte replacements. The ARU model stops on an unresolved row or an unsupported pin sequence. The baseline uses a zeroed, steady-frame fixture and two-word multiply hypotheses. It is suitable for testing original microcode flow and parameter timing. Hardware accuracy remains unverified.

`./tools/verify_double_delay.sh` regenerates the captures and WAVs and checks them against the pinned [Double Delay 6.2 regression](docs/Double-Delay-Regression.md).

## Large Hall 1.1

```sh
hall_dir="$(./tools/run_preset.sh --preset 1.1 1 12)"
python3 -m src.large_hall "$hall_dir"
LEXICON_HALL_DIRECTORY="$hall_dir" python3 -m unittest discover -s tests -v
```

The Hall render uses the same HSP model with the two active WCS pages captured after 128 original Z80 main-loop passes. The command renders silence, separate input impulses, and a Pre-Delay edit from 24 to 48 ms. The two Z80s run during capture. The audio pass holds their recovered WCS pages fixed. See the [Large Hall observations and remaining hardware questions](docs/Large-Hall-Experimental.md).

## Large Hall WCS replay

```sh
hall_runtime="$(./tools/run_preset.sh --preset 1.1 --runtime-plan "$PWD/tests/fixtures/large_hall_runtime_plan.txt" 1 12)"
python3 -m src.hall_runtime "$hall_runtime"
LEXICON_RUNTIME_DIRECTORY="$hall_runtime" python3 -m unittest discover -s tests -v
```

Ghidra records the original 68008 peak handler and both running Z80s. The offline HSP fetches replay their timestamped memory writes while carrying WET, ARU and DAM state across frames. The fixture selects ADC peak monitoring and a fixed IRQ phase. See the [hardware evidence, replay limits, and comparison](docs/Large-Hall-WCS-Replay.md).

## Live firmware and factory coverage

```sh
python3 -m src.live_engine input.wav analysis/local/my-hall --preset 1.1 --edit 2048 4 24
python3 -m tools.verify_live_engine analysis/local/live-check
LEXICON_LIVE_DIRECTORY="$PWD/analysis/local/live-check" python3 -m unittest discover -s tests -v
python3 -m src.catalog analysis/local/catalog-v410/catalog.json
```

The live command accepts a 48 kHz stereo PCM WAV. The example sends raw parameter word 24 to Pre-Delay at frame 2048. The original host and Z80s take new input and control events during the render. See the [live engine results and path to AU](docs/Live-Engine-V410.md) and the [factory algorithm inventory and coverage](docs/V410-Factory-Coverage.md).

`bash tools/build_native_hsp.sh` builds the optional local arm64 HSP. Select it with `--hsp native --cpu cached` to execute WCS in C++ and the three CPUs through the cached SLEIGH path. The default live invocation remains the reference. See the [arm64 measurements and differential checks](docs/Native-Live-V410.md).

`bash tools/build_native_controller.sh` builds the one-process arm64 controller and HSP. The controller loads locally prepared CPU state and SLEIGH instruction tables before processing audio. See the [native controller commands, timing, and AU gate](docs/Native-Controller-V410.md).

The [specialized controller and AU report](docs/Specialized-Controller-V410.md) covers the ahead-of-time CPU paths, clocked 128/256-frame comparisons, and the installed Large Hall test component.

The [live factory verification](docs/V410-Live-Factory-Coverage.md) records audio, parameter response, and the first verified blocker for each factory descriptor eligible for the one-board fixture.

The [built-in preset sweep](docs/V410-Live-Corpus.md) exercises the original live path for the full V4.10 factory ROM and records the result by slot.

The [DABRD follow-up](docs/V410-DABRD.md) verifies the HSP-to-Z80 read aperture with factory dynamics programs and Pink Noise at 48 kHz.

The [factory EQ follow-up](docs/V410-EQ.md) records the opt-in multiword multiply, the live tests of 9.7–9.9, and the remaining 60 Hz response failure.

`tools/run_preset.sh` uses the existing `ghidra/Lexicon480L.gpr`. Set `GHIDRA_HEADLESS` and `JAVA_HOME` if Ghidra and its JDK are installed elsewhere. Use `tools/analyze.sh` when creating the project from the local images. The 68008 image is a synthetic map with gaps filled by 0xFF.
