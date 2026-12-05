#include "controller_api.hpp"
#include "rom_v410.hpp"
#include <juce_audio_processors/juce_audio_processors.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>

namespace {
constexpr float pcmScale = 131072.0f;
constexpr int chunkLimit = 512;
std::uint32_t pack(float value) noexcept {
    if (!std::isfinite(value)) return 0;
    return static_cast<std::uint32_t>(std::min(131071L,
        std::lround(std::clamp(value, -1.0f, 1.0f) * pcmScale))) & 0x3ffffu;
}

using Engine = std::unique_ptr<Lex480Controller, decltype(&lex480_controller_destroy)>;

class Editor final : public juce::AudioProcessorEditor {
public:
    Editor(juce::AudioProcessor& owner, juce::AudioParameterChoice& program)
        : AudioProcessorEditor(owner),
          attachment(program, [this](float value) {
              programs.setSelectedItemIndex(juce::roundToInt(value), juce::dontSendNotification);
          }, nullptr) {
        title.setText("verb86", juce::dontSendNotification);
        title.setFont(juce::Font(juce::FontOptions().withHeight(29.0f).withStyle("Bold")));
        brand.setText("NK Stuff", juce::dontSendNotification);
        caption.setText("Program", juce::dontSendNotification);
        programs.addItemList(program.choices, 1);
        programs.onChange = [this] {
            if (programs.getSelectedItemIndex() >= 0)
                attachment.setValueAsCompleteGesture(static_cast<float>(programs.getSelectedItemIndex()));
        };
        programs.setName("Program");
        programs.setTitle("Program");
        programs.setWantsKeyboardFocus(true);
        for (auto* component : std::array<juce::Component*, 4>{&title, &brand, &caption, &programs})
            addAndMakeVisible(component);
        attachment.sendInitialUpdate();
        setResizable(true, true);
        setResizeLimits(320, 176, 760, 420);
        setSize(440, 220);
    }

    void paint(juce::Graphics& g) override { g.fillAll(juce::Colour(0xff171c24)); }
    void resized() override {
        auto area = getLocalBounds().reduced(22);
        title.setBounds(area.removeFromTop(39));
        brand.setBounds(area.removeFromTop(24));
        area.removeFromTop(14);
        caption.setBounds(area.removeFromTop(24));
        programs.setBounds(area.removeFromTop(34));
    }

private:
    juce::Label title, brand, caption;
    juce::ComboBox programs;
    juce::ParameterAttachment attachment;
};

class Probe final : public juce::AudioProcessor {
public:
    Probe() : AudioProcessor(BusesProperties().withInput("Input", juce::AudioChannelSet::stereo(), true)
                                               .withOutput("Output", juce::AudioChannelSet::stereo(), true)) {
        program = new juce::AudioParameterChoice(juce::ParameterID{"program", 1}, "Program",
                                                   {"Large Hall", "Double Delay"}, 0);
        addParameter(program);
    }

    const juce::String getName() const override { return "verb86"; }
    double getTailLengthSeconds() const override { return 64; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override { return new Editor(*this, *program); }
    int getNumPrograms() override { return 2; }
    int getCurrentProgram() override { return program->getIndex(); }
    void setCurrentProgram(int i) override { program->setValueNotifyingHost(program->convertTo0to1(i)); }
    const juce::String getProgramName(int i) override { return i == 0 ? "Large Hall" : "Double Delay"; }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& b) override {
        b.reset();
        juce::MemoryOutputStream(b, false).writeInt(program->getIndex());
    }
    void setStateInformation(const void* data, int bytes) override {
        if (bytes != 4) return;
        const auto n = juce::MemoryInputStream(data, 4, false).readInt();
        if (n >= 0 && n < 2) setCurrentProgram(n);
    }
    bool isBusesLayoutSupported(const BusesLayout& l) const override {
        return l.getMainInputChannelSet() == juce::AudioChannelSet::stereo()
            && l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }

    void prepareToPlay(double rate, int) override {
        releaseResources();
        setLatencySamples(1);
        if (rate != 48000.0) return;
        const auto root = juce::SystemStats::getEnvironmentVariable("LEX480_WIN_PREPARED", {});
        const auto romPath = juce::SystemStats::getEnvironmentVariable("LEX480_WIN_ROM", {});
        if (!juce::File::isAbsolutePath(root) || !juce::File::isAbsolutePath(romPath)) return;
        try {
            auto rom = lex480::rom::read(romPath.toStdString());
            if (!rom) return;
            std::ifstream prom(std::filesystem::path(root.toStdString()) / "experimental-proms.bin",
                               std::ios::binary);
            std::array<std::uint16_t, 1024> rows{}, candidates{};
            if (!prom.read(reinterpret_cast<char*>(rows.data()), sizeof(rows))
                || !prom.read(reinterpret_cast<char*>(candidates.data()), sizeof(candidates))) return;
            constexpr std::array<const char*, 2> names{"LEX480_WIN_HALL", "LEX480_WIN_DELAY"};
            for (std::size_t i = 0; i < names.size(); ++i) {
                const auto folder = juce::SystemStats::getEnvironmentVariable(names[i], {});
                if (!juce::File::isAbsolutePath(folder)) { releaseResources(); return; }
                std::array<char, 256> error{};
                engines[i].reset(lex480_controller_create_with_rom(folder.toRawUTF8(), rows.data(),
                    candidates.data(), rom.get(), error.data(), error.size()));
                if (!engines[i] || !lex480_controller_prepare_audio(engines[i].get())) {
                    releaseResources();
                    return;
                }
                lex480_controller_set_event_trace(engines[i].get(), false);
            }
            first = {true, true};
            active = program->getIndex();
        } catch (...) {
            releaseResources();
        }
    }

    void releaseResources() override {
        for (auto& engine : engines) engine.reset();
        first = {true, true};
        active = 0;
    }

    void processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&) override {
        if (audio.getNumChannels() != 2 || !engines[0] || !engines[1]) { audio.clear(); return; }
        const int selected = program->getIndex();
        if (active != selected) {
            if (!first[active]) lex480_controller_clear_audio(engines[active].get());
            active = selected;
        }
        auto* left = audio.getWritePointer(0);
        auto* right = audio.getWritePointer(1);
        for (int begin = 0; begin < audio.getNumSamples(); begin += chunkLimit) {
            const int count = std::min(chunkLimit, audio.getNumSamples() - begin);
            for (int i = 0; i < count; ++i) {
                in[2 * i] = pack(left[begin + i]);
                in[2 * i + 1] = pack(right[begin + i]);
            }
            const auto latency = first[active] ? 1 : 0;
            if (latency) out[0] = out[1] = 0;
            if (lex480_controller_render(engines[active].get(), in.data(), out.data() + 2 * latency,
                                        count, nullptr, 0, nullptr) != count - latency) {
                audio.clear();
                return;
            }
            first[active] = false;
            for (int i = 0; i < count; ++i) {
                left[begin + i] = out[2 * i] / pcmScale;
                right[begin + i] = out[2 * i + 1] / pcmScale;
            }
        }
    }

private:
    juce::AudioParameterChoice* program{};
    std::array<Engine, 2> engines{{Engine(nullptr, lex480_controller_destroy),
                                  Engine(nullptr, lex480_controller_destroy)}};
    std::array<bool, 2> first{true, true};
    int active{};
    std::array<std::uint32_t, 2 * chunkLimit> in{};
    std::array<std::int32_t, 2 * chunkLimit> out{};
};
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Probe; }
