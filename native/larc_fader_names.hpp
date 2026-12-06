#pragma once

#include <span>

namespace lex480 {

// Names are indexed by the algorithm's ROM word, independent of host parameter IDs.
inline std::span<const char* const> faderNames(unsigned algorithm) noexcept {
    static constexpr const char* hall[]{
        "Size", "Algorithm Wet/Dry Mix", "Midrange Reverb Time", "Bass Multiplier",
        "Pre-Delay", "Spread", "Shape",
        "Pre-Echo 1 Delay", "Pre-Echo 1 Level Left to Left",
        "Pre-Echo 2 Delay", "Pre-Echo 2 Level Right to Right",
        "Pre-Echo 3 Delay", "Pre-Echo 3 Level Right to Left",
        "Pre-Echo 4 Delay", "Pre-Echo 4 Level Left to Right",
        "Pre-Echo 5 Delay", "Pre-Echo 5 Level Left to Left",
        "Pre-Echo 6 Delay", "Pre-Echo 6 Level Right to Right",
        "High-Frequency Cutoff", "Crossover Frequency", "Reverb High-Frequency Cutoff",
        "Diffusion", "Decay Optimization"
    };
    static constexpr const char* delays[]{
        "Left Dry Level", "Right Dry Level", "Delay 1 Left Level", "Delay 2 Right Level",
        "Delay 3 Left Level", "Delay 4 Right Level", "Delay 1 Left Time", "Delay 2 Right Time",
        "Delay 3 Left Time", "Delay 4 Right Time", "Left Fine Delay", "Right Fine Delay",
        "Feedback 1 Left", "Feedback 2 Right", "Feedback 3 Left to Right", "Feedback 4 Right to Left",
        "Left Pan", "Right Pan", "Left Rolloff", "Right Rolloff", "Delay Master"
    };
    static constexpr const char* effects[]{
        "Pre-Delay", "Reflection Count", "Slope", "Length", "Wander", "Spin Rate",
        "Input Blend", "Feedback Delay", "Feedback Level", "Algorithm Wet/Dry Mix",
        "Diffusion", "Input Delay", "Left High-Pass Filter", "Right High-Pass Filter", "Reflection Signs"
    };
    static constexpr const char* doppler[]{
        "Speed", "Time", "Distance", "Frequency Glide", "Playback Type", "Trigger Level"
    };
    static constexpr const char* stereo[]{
        "Stereo Level", "Fine Level", "Bass Equalization", nullptr, "Left Treble", "Right Treble",
        "Spatial Equalization", "Bass Crossover", "Stereo Treble Crossover", "Independent Treble Crossover",
        "Treble Equalization", "Stereo Rotation", "Stereo Balance", "De-Emphasis", "11 Microsecond Delay",
        "Flip and Swap", "Left DC Offset", "Right DC Offset", "Automatic DC Cut", "Shuffler", "Shelf"
    };
    static constexpr const char* pitch[]{
        "Left Pre-Delay", "Right Pre-Delay", "Left Feedback", "Right Feedback",
        "Algorithm Wet/Dry Mix", "Channel Mode", "Stereo or Left Interval", "Stereo or Left Glide",
        "Stereo or Left Fine Pitch", "Right Interval", "Right Glide", "Right Fine Pitch",
        "Splice Time", "Left MIDI Reference Note", "Left Pitch Mirror",
        "Right MIDI Reference Note", "Right Pitch Mirror"
    };
    static constexpr const char* panorama[]{
        "Dry Input Mix", "Effect Level", "Low-Frequency Stereo Boost", "Left Input Level",
        "Right Input Level", "Speaker Angle"
    };
    static constexpr const char* prime[]{
        "Left Pre-Delay", "Right Pre-Delay", "Left Feedback", "Right Feedback", "Left Cross-Feedback",
        "Right Cross-Feedback", "Algorithm Wet/Dry Mix", "Left Maximum Shift", "Left Modulation Speed",
        "Left Delay Window", "Left Input Delay", "Right Maximum Shift", "Right Modulation Speed",
        "Right Delay Window", "Right Input Delay", "Delay Treble Cut", "Left Delay Pan", "Right Delay Pan"
    };
    static constexpr const char* randomHall[]{
        "Size", "Algorithm Wet/Dry Mix", "Midrange Reverb Time", "Bass Multiplier", "Pre-Delay",
        "Spread", "Shape", "Echo 1 Delay", "Echo 1 Level Left to Left",
        "Echo 2 Delay", "Echo 2 Level Right to Right", "Echo 3 Delay", "Echo 3 Level Right to Left",
        "Echo 4 Delay", "Echo 4 Level Left to Right", "Reverb High-Frequency Cutoff", "High-Frequency Cutoff",
        "Crossover Frequency", "Diffusion", "Mode", "Spin", "Wander", nullptr, "Reverb Level", "Output Shelf"
    };
    static constexpr const char* ambience[]{
        "Size", "Algorithm Wet/Dry Mix", "Reverb Time", "Reverb Level", "Rolloff", "Spin", "Wander",
        "Diffusion", nullptr, "Pre-Delay", "Dry Delay"
    };
    static constexpr const char* compressor[]{
        "Front Delay", "Compression Ratio", "Maximum Gain", "Compression Threshold",
        "Attack Time Constant", "Release Time Constant", "Expansion Slope",
        "Maximum Expansion Gain", "Expansion Threshold"
    };
    static constexpr const char* distression[]{
        "Front Delay", nullptr, "Distortion Mix", "Low-Frequency Compression Ratio", "Low-Frequency Maximum Gain",
        "Low-Frequency Rotation Point", "Attack Time Constant", "Release Time Constant", "Expansion Slope",
        "Treble Rotation Point", "Treble Maximum Gain", "Sustain", "Treble Slope", "Noise Gate", "Crossover Mix",
        "Crossover Frequency", nullptr, "High-Frequency Cutoff", "Distortion High-Pass Filter",
        "Expansion Distortion Mix", "Distortion Gain"
    };
    static constexpr const char* frequencyDynamics[]{
        "Front Delay", nullptr, "Crossover Frequency", "Low-Frequency Compression Ratio", "Low-Frequency Maximum Gain",
        "Low-Frequency Rotation Point", "Attack Time Constant", "Release Time Constant", nullptr,
        "Treble Rotation Point", "Treble Maximum Gain", nullptr, "Treble Slope", "Noise Gate",
        "Crossover Mix", "High-Frequency Cutoff"
    };
    static constexpr const char* pinkNoise[]{"Noise Level"};
    static constexpr const char* pons[]{
        "Stereo Level", "Fine Level", "Spatial Equalization", "Left Bass", "Right Bass", "Left Treble",
        "Right Treble", "Bass Crossover", "Independent Treble Crossover", "Stereo Rotation", "Stereo Balance",
        "Flip and Swap", "Dither", "Noise Shaping", "Shuffler", "Shelf"
    };
    static constexpr const char* stereoEq[]{
        "Filter 1 Left Frequency", "Filter 2 Left Frequency", "Filter 1 Right Frequency", "Filter 2 Right Frequency",
        "Filter 1 Left Q", "Filter 1 Left Gain", "Filter 2 Left Q", "Filter 2 Left Gain",
        "Filter 1 Right Q", "Filter 1 Right Gain", "Filter 2 Right Q", "Filter 2 Right Gain",
        "Stereo Level", "Fine Level", "Stereo Balance", "Left Fine Frequency", "Right Fine Frequency", "Stereo Link"
    };
    static constexpr const char* monoEq[]{
        "Low Frequency", "High-Mid Frequency", "Low-Mid Frequency", "High Frequency",
        "Low Q", "Low Gain", "High-Mid Q", "High-Mid Gain", "Low-Mid Q", "Low-Mid Gain", "High Q", "High Gain",
        "Output Level", "Fine Level", nullptr, "Low Fine Frequency", "Low-Mid Fine Frequency"
    };
    static constexpr const char* binaural[]{
        "Dry Level", "Reverb Level", "Early Reflection Level",
        "Echo 1 Delay", "Echo 1 Level Left to Left", "Echo 2 Delay", "Echo 2 Level Right to Right",
        "Echo 3 Delay", "Echo 3 Level Right to Left", "Echo 4 Delay", "Echo 4 Level Left to Right",
        "Echo 5 Delay", "Echo 5 Level Left to Left", "Echo 6 Delay", "Echo 6 Level Right to Right",
        "Reverb Width", "Early Reflection Width", "Dry Treble Cut", "Diffusion", "Early Reflection Treble Cut",
        "Wet Treble Cut", "Diffuser", "Wet Calibration", "Dry Width", "Early Reflection Rolloff"
    };

    switch (algorithm) {
    case 0x02: case 0x06: return hall;
    case 0x03: return delays;
    case 0x05: return effects;
    case 0x0b: return doppler;
    case 0x0f: return stereo;
    case 0x12: return pitch;
    case 0x13: return panorama;
    case 0x25: return prime;
    case 0x32: return stereoEq;
    case 0x67: return randomHall;
    case 0x68: return ambience;
    case 0x69: return compressor;
    case 0x6a: return distression;
    case 0x6b: return frequencyDynamics;
    case 0x70: return monoEq;
    case 0x78: return pinkNoise;
    case 0x82: return pons;
    case 0x89: return binaural;
    default: return {};
    }
}

} // namespace lex480
