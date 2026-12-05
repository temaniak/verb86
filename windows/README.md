# verb86 cross-platform test build

Brand: NK Stuff. Format: VST3 on Windows and macOS, with an additional AU target on macOS. This first shared wrapper exposes only the Large Hall 1.1 and Double Delay 6.2 factory programs, with a Program selector. It does not expose the macOS research AU's complete LARC controls or preset catalog. It runs at 48 kHz stereo. No ROM or other local input is built into the plugin. No system-wide installation is performed.

Configure this directory with a local JUCE 8.0.14 checkout: set LEX480_JUCE_SOURCE. Set LEX480_SPECIALIZATIONS to the local directory with host-specializations.cpp and z80-specializations.cpp to test the optimized path. On Windows configure for x64 with the Visual Studio 2022 generator, then build Lex480Probe_VST3 and Lex480Vst3Host in Release. On macOS build those targets plus Lex480Probe_AU if needed.

Use Test-Verb86.ps1 on Windows. The fixture directory holds a locally provided V4.10 ZIP, experimental-proms.bin, prepared/1.1, prepared/6.2, and prepared/code/instructions.dict.gz. On macOS pass the corresponding absolute paths via LEX480_WIN_ROM, LEX480_WIN_PREPARED, LEX480_WIN_HALL, and LEX480_WIN_DELAY and invoke the test host with the absolute VST3 bundle path. The Windows prefix in these environment variables is retained on both systems for identical configuration.

The internal test host opens the built binary through JUCE's VST3 host API, not a DAW or direct processor call. It checks an impulse against silence, stereo wet output and identical PCM at 128/256 frames, and reports p99/max processing time and deadline misses. It is not a hardware parity or comprehensive automation test.

The Windows editor smoke test is separate: run Test-Verb86.ps1 -Gui. It opens the native VST3 editor in the internal host, changes window size and the Program value, and closes and reopens it three times. This test does not claim per-monitor DPI coverage or manual mouse interaction.
