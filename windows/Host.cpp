#include <juce_audio_processors/juce_audio_processors.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
constexpr int rate = 48000;
constexpr float scale = 131072.0f;
void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

juce::HostedAudioProcessorParameter& parameter(juce::AudioPluginInstance& p, int id) {
    for (int i = 0; i < p.getParameters().size(); ++i) {
        auto* param = p.getHostedParameter(i);
        if (param && param->getParameterID() == juce::String(id)) return *param;
    }
    throw std::runtime_error("Missing VST3 ParamID " + std::to_string(id));
}

void menu(juce::AudioPluginInstance& p) {
    std::cout << "programs\t" << p.getNumPrograms() << '\n';
    for (int i = 0; i < p.getNumPrograms(); ++i)
        std::cout << "program\t" << i << '\t' << p.getProgramName(i) << '\n';
    for (int i = 0; i < p.getParameters().size(); ++i) {
        auto* param = p.getHostedParameter(i);
        std::cout << "parameter\t" << param->getParameterID() << '\t' << param->getName(256) << '\n';
    }
}

void recall(juce::AudioPluginInstance& p, int index, int block) {
    require(index >= 0 && index < p.getNumPrograms(), "Invalid factory program position");
    p.prepareToPlay(rate, block);
    p.setCurrentProgram(index);
    // VST3 transports host parameter changes in process(). Deliver the selection
    // and restart at sample zero so each A/B render starts from its factory state.
    juce::AudioBuffer<float> prime(2, block);
    prime.clear();
    juce::MidiBuffer midi;
    p.processBlock(prime, midi);
    require(p.getCurrentProgram() == index, "VST3 factory program readback differs");
    p.releaseResources();
    p.prepareToPlay(rate, block);
}

void smoke(juce::AudioPluginInstance& p) {
    // Keep the original short wet-tail and block-size checks usable on their own.
    constexpr int frames = 96000;
    for (int index : {0, 1}) {
        std::vector<std::int32_t> silent, reference;
        for (auto [block, hit] : {std::pair{256, false}, {128, true}, {256, true}}) {
            recall(p, index, block);
            juce::AudioBuffer<float> data(2, block);
            juce::MidiBuffer midi;
            std::vector<std::int32_t> pcm(2 * frames);
            std::vector<double> timings;
            for (int begin = 0; begin < frames; begin += block) {
                const int n = std::min(frames - begin, block);
                data.setSize(2, n, false, false, true);
                data.clear();
                if (hit && begin == 0) data.setSample(0, 0, 0.375f);
                const auto start = std::chrono::steady_clock::now();
                p.processBlock(data, midi);
                timings.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-start).count());
                for (int i = 0; i < n; ++i)
                    for (int c = 0; c < 2; ++c) {
                        auto v = data.getSample(c, i);
                        require(std::isfinite(v), "Invalid smoke output");
                        pcm[2*(begin+i)+c] = static_cast<std::int32_t>(std::lround(v * scale));
                    }
            }
            p.releaseResources();
            if (!hit) { silent = std::move(pcm); continue; }
            std::array<unsigned, 2> wet{};
            for (unsigned i = 480; i < pcm.size(); ++i)
                wet[i % 2] += std::abs(pcm[i] - silent[i]) > 2;
            require(wet[0] >= 40 && wet[1] >= 40, "Missing stereo wet tail");
            if (reference.empty()) reference = pcm;
            require(reference == pcm, "Different PCM at 128 and 256");
            std::sort(timings.begin(), timings.end());
            std::cout << p.getProgramName(index) << " block " << block << ", wet L/R " << wet[0] << "/" << wet[1]
                      << ", callback p99/max ms " << timings[(timings.size()-1)*99/100] << "/" << timings.back()
                      << ", over budget " << (timings.end()-std::upper_bound(timings.begin(), timings.end(), 1000.0*block/rate))
                      << '\n';
        }
    }
}

void render(juce::AudioPluginInstance& p, int index, const char* input, const char* output, int block,
            int actionFrame, int editID, float editValue) {
    require(block > 0 && block <= 512, "Invalid block size");
    std::ifstream in(input, std::ios::binary);
    std::uint32_t frames{}, events{};
    require(bool(in.read(reinterpret_cast<char*>(&frames), 4)) && bool(in.read(reinterpret_cast<char*>(&events), 4))
            && frames > 0 && frames <= 48000*70 && events == 0, "Invalid stereo test input");
    std::vector<std::int32_t> samples(2 * frames);
    require(bool(in.read(reinterpret_cast<char*>(samples.data()), samples.size() * sizeof(samples[0]))),
            "Truncated test input");
    recall(p, index, block);
    juce::AudioBuffer<float> data(2, block);
    juce::MidiBuffer midi;
    for (unsigned frame = 0; frame < frames; frame += block) {
        const int n = static_cast<int>(std::min<unsigned>(block, frames-frame));
        data.setSize(2, n, false, false, true);
        for (int i = 0; i < n; ++i) {
            for (int c = 0; c < 2; ++c) data.setSample(c, i, samples[2*(frame+i)+c]/scale);
        }
        if (static_cast<int>(frame) == actionFrame) parameter(p, 246).setValueNotifyingHost(1.0f);
        if (static_cast<int>(frame) == 8192 && editID >= 0) parameter(p, editID).setValueNotifyingHost(editValue);
        p.processBlock(data, midi);
        for (int i = 0; i < n; ++i) {
            for (int c = 0; c < 2; ++c) {
                const float v = data.getSample(c,i);
                require(std::isfinite(v) && std::abs(v) <= 1.0f, "Invalid VST3 PCM");
                samples[2*(frame+i)+c] = static_cast<std::int32_t>(std::lround(v * scale));
            }
        }
    }
    p.releaseResources();
    std::ofstream out(output, std::ios::binary);
    require(bool(out.write(reinterpret_cast<const char*>(samples.data()), samples.size()*sizeof(samples[0]))),
            "Could not write VST3 output");
}

void stateRecall(juce::AudioPluginInstance& p) {
    constexpr int block = 128;
    recall(p, 0, block);
    auto& preDelay = parameter(p, 0);
    const auto target = 31.0f / 255.0f;
    juce::MidiBuffer midi;
    juce::AudioBuffer<float> silent(2, block);
    const auto tick = [&] { silent.clear(); p.processBlock(silent, midi); };
    preDelay.setValueNotifyingHost(target);
    tick();
    juce::MemoryBlock saved;
    p.getStateInformation(saved);
    require(saved.getSize() > 0, "Empty host state");
    preDelay.setValueNotifyingHost(0.0f);
    tick();
    p.setCurrentProgram(p.getNumPrograms()-1);
    tick();
    p.setStateInformation(saved.getData(), static_cast<int>(saved.getSize()));
    p.releaseResources();
    p.prepareToPlay(rate, block);
    tick();
    require(p.getCurrentProgram() == 0 && std::abs(preDelay.getValue()-target) < 0.00001f,
            "Host recall lost the program or edited Hall Pre-Delay");
    std::cout << "Restored " << p.getProgramName(0) << ", Pre-Delay " << preDelay.getText(preDelay.getValue(),80) << '\n';
    p.releaseResources();
}

// Exchange real host state chunks between two plug-in versions.
void stateFile(juce::AudioPluginInstance& p, int initial, const juce::File& file, int expected = -1) {
    constexpr int block = 128;
    recall(p, initial, block);
    juce::MemoryBlock state;
    if (expected < 0) {
        p.getStateInformation(state);
        require(state.getSize() && file.replaceWithData(state.getData(), state.getSize()), "Could not save VST3 state");
    } else {
        require(file.loadFileAsData(state) && state.getSize(), "Could not read VST3 state");
        p.setStateInformation(state.getData(), static_cast<int>(state.getSize()));
        p.releaseResources();
        p.prepareToPlay(rate, block);
        juce::AudioBuffer<float> data(2, block);
        data.clear();
        juce::MidiBuffer midi;
        p.processBlock(data, midi);
        const auto actual = juce::roundToInt(parameter(p, 1).getValue() * (p.getNumPrograms() - 1));
        require(actual == expected && p.getCurrentProgram() == expected, "Wrong restored VST3 program");
        std::cout << "Restored " << expected << ' ' << p.getProgramName(expected) << '\n';
    }
    p.releaseResources();
}

void rejectProgram(juce::AudioPluginInstance& p, int reserved, int initial) {
    constexpr int block = 128;
    recall(p, initial, block);
    juce::MemoryBlock before;
    p.getStateInformation(before);
    auto& program = parameter(p, 1);
    const auto value = static_cast<float>(reserved) / (p.getNumPrograms() - 1);
    require(program.getText(value, 80) == "Unavailable" && p.getProgramName(reserved) == "Unavailable",
            "Reserved program has a factory name");
    for (bool useList : {true, false}) {
        if (useList) p.setCurrentProgram(reserved);
        else program.setValueNotifyingHost(value);
        juce::MidiBuffer midi;
        juce::AudioBuffer<float> data(2, block);
        data.clear();
        p.processBlock(data, midi);
        juce::MemoryBlock after;
        p.getStateInformation(after);
        require(before == after, "Reserved VST3 selection changed the saved processor state");
    }
    std::cout << "Reserved " << reserved << ", retained " << initial << ' ' << p.getProgramName(initial) << '\n';
    p.releaseResources();
}

void gui(juce::AudioPluginInstance& p) {
    p.prepareToPlay(rate, 128);
    for (int index : {0, p.getNumPrograms()-1, 1}) {
        recall(p, index, 128);
        require(p.hasEditor(), "Missing LARC editor");
        std::unique_ptr<juce::AudioProcessorEditor> view(p.createEditorAndMakeActive());
        require(view && view->getWidth() > 0 && view->getHeight() > 0, "Empty LARC editor");
        std::cout << "editor\t" << p.getProgramName(index) << '\t' << view->getWidth() << 'x' << view->getHeight() << '\n';
    }
    p.releaseResources();
}
}

int main(int argc, char** argv) {
    juce::ScopedJuceInitialiser_GUI juce;
    try {
        require(argc >= 2, "Usage: Lex480Vst3Host bundle [--menu | --gui | --state | --state-out index file | --state-in initial file expected | --reject-program reserved initial | --render index input output block actionFrame [editID normalized]]");
        juce::AudioPluginFormatManager manager;
        manager.addFormat(std::make_unique<juce::VST3PluginFormat>());
        juce::OwnedArray<juce::PluginDescription> found;
        manager.getFormat(0)->findAllTypesForFile(found, juce::String::fromUTF8(argv[1]));
        require(found.size() == 1 && found[0]->name == "verb86" && found[0]->manufacturerName == "NK Stuff",
                "Expected one NK Stuff verb86 VST3 effect");
        juce::String error;
        auto unit = manager.createPluginInstance(*found[0], rate, 128, error);
        if (!unit) throw std::runtime_error(error.toStdString());
        if (argc == 2) smoke(*unit);
        else if (argc == 3 && std::string_view(argv[2]) == "--menu") menu(*unit);
        else if (argc == 3 && std::string_view(argv[2]) == "--state") stateRecall(*unit);
        else if (argc == 5 && std::string_view(argv[2]) == "--state-out")
            stateFile(*unit, std::stoi(argv[3]), juce::File(argv[4]));
        else if (argc == 6 && std::string_view(argv[2]) == "--state-in")
            stateFile(*unit, std::stoi(argv[3]), juce::File(argv[4]), std::stoi(argv[5]));
        else if (argc == 5 && std::string_view(argv[2]) == "--reject-program")
            rejectProgram(*unit, std::stoi(argv[3]), std::stoi(argv[4]));
        else if (argc == 3 && std::string_view(argv[2]) == "--gui") gui(*unit);
        else if ((argc == 8 || argc == 10) && std::string_view(argv[2]) == "--render")
            render(*unit, std::stoi(argv[3]), argv[4], argv[5], std::stoi(argv[6]), std::stoi(argv[7]),
                   argc == 10 ? std::stoi(argv[8]) : -1, argc == 10 ? std::stof(argv[9]) : 0.0f);
        else throw std::runtime_error("Invalid host arguments");
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
