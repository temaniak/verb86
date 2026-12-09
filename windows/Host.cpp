#include "../native/machine_routing.hpp"
#include "../native/vst_host_sample_rate.hpp"
#include "../tools/verb86_session_fixture.hpp"
#include <juce_audio_processors/juce_audio_processors.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
int rate = 48000;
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
    const int frames = 2 * rate;
    std::cout << "Host rate " << rate << " Hz\n";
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

// Set only the routing field of our plug-in's own saved VST3 component state.
juce::MemoryBlock withRouting(const juce::MemoryBlock& original, lex480::Routing route, bool previousState = false) {
    auto state = juce::AudioProcessor::getXmlFromBinary(original.getData(), static_cast<int>(original.getSize()));
    require(state && state->hasTagName("VST3PluginState"), "Invalid VST3 wrapper state");
    auto* component = state->getChildByName("IComponent");
    juce::MemoryBlock payload;
    require(component && payload.fromBase64Encoding(component->getAllSubText()) && payload.getSize() >= 24,
            "Missing verb86 component state");
    auto* bytes = static_cast<std::uint8_t*>(payload.getData());
    const auto version = juce::ByteOrder::littleEndianInt(bytes);
    require(version == 0x56423832 || version == 0x56423833 || version == 0x56423834 || version == 0x56423835,
            "Unexpected verb86 component state version");
    std::memcpy(bytes + sizeof(std::uint32_t), &route, sizeof(route));
    if (previousState && version != 0x56423832) {
        // JUCE stores its bypass data after the verb86 session.
        constexpr std::string_view magic = "JUCEPrivateData";
        const auto trailer = magic.size() + 2 * sizeof(std::uint64_t);
        const auto length = payload.getSize();
        require(length >= trailer + 28 &&
                std::memcmp(bytes + length - magic.size(), magic.data(), magic.size()) == 0,
                "Missing JUCE state trailer");
        const auto privateSize = juce::ByteOrder::littleEndianInt64(bytes + length - magic.size() - sizeof(std::uint64_t));
        require(privateSize <= length - trailer - 28, "Invalid JUCE state trailer");
        const auto size = length - trailer - privateSize;
        const auto old = verb86V2Fixture({bytes, size});
        require(!old.empty(), "Unexpected session layout");
        juce::MemoryBlock previous(old.data(), old.size());
        previous.append(bytes + size, length - size);
        payload.swapWith(previous);
    }
    component->deleteAllChildElements();
    component->addTextElement(payload.toBase64Encoding());
    juce::MemoryBlock changed;
    juce::AudioProcessor::copyXmlToBinary(*state, changed);
    return changed;
}

void dualMachines(juce::AudioPluginInstance& p) {
    using lex480::Configuration;
    constexpr int block = 128;
    const int frames = (rate / block) * block;
    using Signal = std::vector<float>;
    struct Output { Signal main, aux; };
    Signal input(2 * frames);
    input[2*512] = .2512345f;
    input[2*2048+1] = -.1876543f;
    input[2*18176] = -.25f;

    p.prepareToPlay(rate, block);
    juce::MemoryBlock original;
    p.getStateInformation(original);
    p.releaseResources();
    const auto setState = [&](const juce::MemoryBlock& state) {
        p.setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    };
    const auto render = [&](const Signal& source) {
        const bool hasAux = p.getChannelCountOfBus(false, 1) == 2;
        juce::AudioBuffer<float> data(hasAux ? 4 : 2, block);
        juce::MidiBuffer midi;
        Output out{Signal(source.size()), Signal(source.size())};
        for (int start = 0; start < frames; start += block) {
            data.clear();
            for (int i = 0; i < block; ++i)
                for (int c = 0; c < 2; ++c) data.setSample(c, i, source[2*(start+i)+c]);
            p.processBlock(data, midi);
            for (int i = 0; i < block; ++i)
                for (int c = 0; c < 2; ++c) {
                    out.main[2*(start+i)+c] = data.getSample(c, i);
                    if (hasAux) out.aux[2*(start+i)+c] = data.getSample(c+2, i);
                }
        }
        p.releaseResources();
        return out;
    };
    recall(p, 0, block);
    const auto hall = render(input).main;
    recall(p, 1, block);
    const auto delay = render(input).main;
    auto dry = input;
    std::move_backward(dry.begin(), dry.end()-2, dry.end());
    dry[0] = dry[1] = 0;
    require(hall != dry && delay != dry && hall != delay, "Dual VST3 test requires the imported V4.10 ROM");
    recall(p, 1, block);
    const auto cascadeReference = render(hall).main;

    auto layout = p.getBusesLayout();
    require(layout.outputBuses.size() == 2, "VST3 did not expose a second output bus");
    layout.getChannelSet(false, 1) = juce::AudioChannelSet::stereo();
    require(p.setBusesLayout(layout), "VST3 did not enable the Aux bus");
    const auto split = withRouting(original, {Configuration::StereoSplit, lex480::Monitor::Main, 1});
    setState(split);
    p.prepareToPlay(rate, block);
    require(p.getCurrentProgram() == 1, "Saved MACH B focus was lost");
    lex480::vst_rate::HostSampleRate bridge;
    bridge.prepare(rate);
    require(p.getLatencySamples() == static_cast<int>(bridge.latency(1)), "VST3 Stereo Split latency differs");
    juce::MemoryBlock saved;
    p.getStateInformation(saved);
    const auto splitOut = render(input);
    require(splitOut.main == hall && splitOut.aux == delay, "VST3 Stereo Split routing differs");

    const auto cascade = withRouting(original, {Configuration::Cascade});
    setState(cascade);
    p.prepareToPlay(rate, block);
    require(p.getLatencySamples() == static_cast<int>(bridge.latency(2)), "VST3 Cascade latency differs");
    if (rate != 48000) {
        const auto onward = render(input);
        const auto energy = [](const Signal& signal) {
            double sum = 0;
            for (float v : signal) { require(std::isfinite(v), "Invalid dual output"); sum += double(v) * v; }
            return sum;
        };
        require(energy(onward.main) > 1e-10 && energy(onward.aux) > 1e-10 &&
                onward.main != splitOut.main && onward.main != splitOut.aux, "Invalid converted cascade");
        setState(saved);
        p.prepareToPlay(rate, block);
        const auto restored = render(input);
        require(restored.main == splitOut.main && restored.aux == splitOut.aux, "Converted dual session changed recalled audio");
        setState(cascade);
        p.prepareToPlay(rate, block);
        parameter(p, 247).setValueNotifyingHost(0.0f);
        {
            juce::AudioBuffer<float> silent(4, block);
            juce::MidiBuffer midi;
            for (int n = 0; n < 16; ++n) { silent.clear(); p.processBlock(silent, midi); }
        }
        const auto dryOnly = render(input);
        auto expectedDry = input;
        const auto offset = 2 * bridge.latency(2);
        std::move_backward(expectedDry.begin(), expectedDry.end()-offset, expectedDry.end());
        std::fill_n(expectedDry.begin(), offset, 0.0f);
        require(dryOnly.main == expectedDry && dryOnly.aux == expectedDry, "Converted dry path is not sample-exact");
        std::cout << "Dual VST3 " << rate << " Hz: Main/Aux, cascade, recalled output; latency "
                  << bridge.latency(1) << "/" << bridge.latency(2) << " samples." << std::endl;
        return;
    }
    auto aligned = hall;
    std::move_backward(aligned.begin(), aligned.end()-2, aligned.end());
    aligned[0] = aligned[1] = 0;
    const auto cascadeOut = render(input);
    require(cascadeOut.main == cascadeReference && cascadeOut.aux == aligned &&
            cascadeOut.main != aligned && cascadeOut.main != delay, "VST3 Cascade routing differs");

    setState(original);
    recall(p, 0, block);
    const auto reverseReference = render(delay).main;
    setState(cascade);
    recall(p, 1, block);
    juce::MemoryBlock reverseSettings;
    p.getStateInformation(reverseSettings);
    p.releaseResources();
    setState(withRouting(reverseSettings, {Configuration::Cascade, lex480::Monitor::Main, 1}));
    recall(p, 0, block);
    const auto reverse = render(input);
    require(reverse.main == reverseReference && reverse.main != cascadeOut.main,
            "VST3 Double Delay into Hall differs from the serial reference");

    auto& wet = parameter(p, 247);
    require(wet.getName(256) == "Global Dry/Wet" && wet.getDefaultValue() == 1.0f, "VST3 wet parameter contract");
    auto latencyDry = dry;
    std::move_backward(latencyDry.begin(), latencyDry.end()-2, latencyDry.end());
    latencyDry[0] = latencyDry[1] = 0;
    const auto setWet = [&](float value) {
        wet.setValueNotifyingHost(value);
        juce::AudioBuffer<float> silent(4, block);
        juce::MidiBuffer midi;
        silent.clear();
        p.processBlock(silent, midi);
    };
    setState(cascade);
    p.prepareToPlay(rate, block);
    setWet(0.0f);
    const auto dryOut = render(input);
    require(dryOut.main == latencyDry && dryOut.aux == latencyDry, "VST3 direct input or latency differs");
    setState(cascade);
    p.prepareToPlay(rate, block);
    setWet(0.5f);
    juce::MemoryBlock half;
    p.getStateInformation(half);
    setWet(0.81f);
    p.releaseResources();
    setState(half);
    p.prepareToPlay(rate, block);
    const auto blended = render(input);
    for (unsigned i = 0; i < latencyDry.size(); ++i)
        require(blended.main[i] == .5f * (latencyDry[i] + cascadeOut.main[i]) &&
                blended.aux[i] == .5f * (latencyDry[i] + cascadeOut.aux[i]), "VST3 global blend or recall differs");
    setState(withRouting(half, {Configuration::Cascade}, true));
    p.prepareToPlay(rate, block);
    const auto old = render(input);
    require(old.main == cascadeOut.main && old.aux == cascadeOut.aux, "VST3 older session did not restore full Wet");

    setState(saved);
    p.prepareToPlay(rate, block);
    require(p.getCurrentProgram() == 1, "VST3 session did not restore the selected machine");
    const auto restored = render(input);
    require(restored.main == splitOut.main && restored.aux == splitOut.aux, "VST3 session changed the routed signal");
    std::cout << "Dual VST3 passed: both cascade orders, Main/Aux, focus, global Dry/Wet, current and previous recall." << std::endl;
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
        if (std::getenv("VERB86_TEST_GUI_PEER")) {
            view->setName("verb86 QA");
            view->addToDesktop(juce::ComponentPeer::windowHasTitleBar
                               | juce::ComponentPeer::windowIgnoresKeyPresses);
            view->setTopLeftPosition(40, 100);
            view->setVisible(true);
            juce::MessageManager::getInstance()->runDispatchLoopUntil(250);
            require(view->getPeer() != nullptr, "The VST3 editor did not open a window");
            view->setSize(view->getWidth() + 40, view->getHeight() + 28);
            juce::MessageManager::getInstance()->runDispatchLoopUntil(250);
            if (index == 0) juce::MessageManager::getInstance()->runDispatchLoopUntil(3000);
            view->setVisible(false);
            view->removeFromDesktop();
        }
        std::cout << "editor\t" << p.getProgramName(index) << '\t' << view->getWidth() << 'x' << view->getHeight() << '\n';
    }
    p.releaseResources();
}
}

int main(int argc, char** argv) {
    juce::ScopedJuceInitialiser_GUI juce;
    try {
        if (const char* requested = std::getenv("VERB86_TEST_RATE")) rate = std::stoi(requested);
        require(rate == 44100 || rate == 48000 || rate == 88200 || rate == 96000, "Invalid test sample rate");
        require(argc >= 2, "Usage: Lex480Vst3Host bundle [--menu | --gui | --dual-machines | --state | --state-out index file | --state-in initial file expected | --reject-program reserved initial | --render index input output block actionFrame [editID normalized]]");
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
        else if (argc == 3 && std::string_view(argv[2]) == "--dual-machines") dualMachines(*unit);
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
