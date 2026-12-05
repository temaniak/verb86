#include <juce_audio_processors/juce_audio_processors.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;
constexpr int sampleRate = 48000, frames = 96000;
struct Result {
    std::vector<std::int32_t> pcm;
    double maxMs{}, p99Ms{};
    unsigned over{};
};
Result test(juce::AudioPluginFormatManager& manager, const juce::PluginDescription& description,
            int block, int program, bool strike) {
    juce::String error;
    auto plugin = manager.createPluginInstance(description, sampleRate, block, error);
    if (!plugin) throw std::runtime_error(error.toStdString());
    auto controls = plugin->getParameters();
    auto parameter = std::find_if(controls.begin(), controls.end(), [](auto* p) {
        return p->getName(64) == "Program";
    });
    if (parameter == controls.end()) throw std::runtime_error("Missing native program selection");
    (*parameter)->setValueNotifyingHost(program == 0 ? 0.0f : 1.0f);
    plugin->prepareToPlay(sampleRate, block);
    Result r;
    r.pcm.reserve(2 * frames);
    std::vector<double> timings;
    juce::MidiBuffer midi;
    for (int offset = 0; offset < frames; offset += block) {
        juce::AudioBuffer<float> data(2, std::min(block, frames - offset));
        data.clear();
        if (strike && offset == 0) data.setSample(0, 0, 0.375f);
        const auto start = Clock::now();
        plugin->processBlock(data, midi);
        const auto ms = std::chrono::duration<double, std::milli>(Clock::now()-start).count();
        timings.push_back(ms);
        r.over += ms > (1000.0 * data.getNumSamples() / sampleRate);
        for (int i = 0; i < data.getNumSamples(); ++i) {
            for (int c = 0; c < 2; ++c) {
                const auto s = data.getSample(c,i);
                if (!std::isfinite(s)) throw std::runtime_error("Non-finite output");
                r.pcm.push_back(static_cast<std::int32_t>(std::lround(s * 131072.0f)));
            }
        }
    }
    plugin->releaseResources();
    std::sort(timings.begin(), timings.end());
    r.maxMs = timings.back();
    r.p99Ms = timings[(timings.size()-1)*99/100];
    return r;
}
}
void checkEditor(juce::AudioPluginFormatManager& manager, const juce::PluginDescription& description) {
    juce::String error;
    auto plugin = manager.createPluginInstance(description, sampleRate, 256, error);
    if (!plugin || !plugin->hasEditor()) throw std::runtime_error("VST3 editor unavailable: " + error.toStdString());
    auto controls = plugin->getParameters();
    auto parameter = std::find_if(controls.begin(), controls.end(), [](auto* p) { return p->getName(64) == "Program"; });
    if (parameter == controls.end()) throw std::runtime_error("VST3 editor Program parameter missing");
    for (int cycle = 0; cycle != 3; ++cycle) {
        std::unique_ptr<juce::AudioProcessorEditor> editor(plugin->createEditorAndMakeActive());
        if (!editor || editor->getWidth() <= 0 || editor->getHeight() <= 0)
            throw std::runtime_error("VST3 editor created with invalid dimensions");
        juce::DocumentWindow frame("verb86 internal UI test", juce::Colours::black,
                                   juce::DocumentWindow::closeButton);
        frame.setUsingNativeTitleBar(true);
        frame.setResizable(true, false);
        frame.setContentNonOwned(editor.get(), true);
        frame.centreWithSize(editor->getWidth(), editor->getHeight());
        frame.setVisible(true);
        for (const auto size : std::array<juce::Point<int>, 3>{{{320,176},{440,220},{720,380}}}) {
            frame.setSize(size.x + 16, size.y + 48);
            const auto update = cycle % 2 == 0 ? 1.0f : 0.0f;
            (*parameter)->setValueNotifyingHost(update);
            juce::MessageManager::getInstance()->runDispatchLoopUntil(80);
            if (!editor->getPeer() || !editor->isShowing() || editor->getWidth() <= 0 || editor->getHeight() <= 0
                || std::abs((*parameter)->getValue() - update) > 0.01f)
                throw std::runtime_error("VST3 editor lost its peer, dimensions or program state");
        }
        frame.setVisible(false);
        frame.clearContentComponent();
    }
    std::cout << "VST3 editor: three live open/resize/program-update/close cycles passed." << std::endl;
}
int main(int argc, char** argv) {
    if (argc < 2 || argc > 3) { std::cerr << "Usage: Lex480Vst3Host ABSOLUTE_PATH_TO_VST3\n"; return 2; }
    juce::ScopedJuceInitialiser_GUI juce;
    try {
        juce::AudioPluginFormatManager manager;
        manager.addFormat(std::make_unique<juce::VST3PluginFormat>());
        juce::OwnedArray<juce::PluginDescription> found;
        manager.getFormat(0)->findAllTypesForFile(found, juce::String::fromUTF8(argv[1]));
        if (found.size() != 1) throw std::runtime_error("Expected one VST3 effect");
        if (found[0]->name != "verb86" || found[0]->manufacturerName != "NK Stuff")
            throw std::runtime_error("VST3 name or manufacturer does not match");
        if (argc == 3 && std::string_view(argv[2]) == "--gui") {
            checkEditor(manager, *found[0]);
            return 0;
        }
        for (int preset = 0; preset < 2; ++preset) {
            const auto silence = test(manager, *found[0], 256, preset, false);
            const auto a = test(manager, *found[0], 128, preset, true);
            const auto b = test(manager, *found[0], 256, preset, true);
            if (a.pcm != b.pcm) throw std::runtime_error("PCM mismatch between 128 and 256");
            std::array<unsigned,2> wet{};
            for (std::size_t frame = 240; frame < a.pcm.size()/2; ++frame) {
                for (std::size_t c = 0; c < 2; ++c)
                    wet[c] += std::abs(a.pcm[2*frame+c]-silence.pcm[2*frame+c]) > 2;
            }
            if (wet[0] < 40 || wet[1] < 40) throw std::runtime_error(
                "No confirmed stereo wet tail; check local ROM and prepared input paths");
            std::uint64_t hash = 14695981039346656037ull;
            for (const auto word : a.pcm) {
                for (unsigned shift = 0; shift < 32; shift += 8) {
                    hash ^= (static_cast<std::uint32_t>(word) >> shift) & 255u;
                    hash *= 1099511628211ull;
                }
            }
            std::cout << (preset == 0 ? "Large Hall" : "Double Delay") << " block-identical; wet samples L/R "
                      << wet[0] << "/" << wet[1] << "; 128 p99/max " << a.p99Ms << "/" << a.maxMs
                      << " ms, overruns " << a.over << "; 256 p99/max " << b.p99Ms << "/" << b.maxMs
                      << " ms, overruns " << b.over << "; PCM fingerprint " << std::hex << hash << std::dec << "\n";
        }
    } catch (const std::exception& e) { std::cerr << e.what() << "\n"; return 1; }
}
