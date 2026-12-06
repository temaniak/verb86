#include "factory_playback.hpp"
#include "larc_editor.hpp"
#include <juce_audio_processors/juce_audio_processors.h>
#include <filesystem>

namespace {
namespace fw = lex480::playback;
constexpr unsigned killID = larc::controls.size(), actionID = killID + 1;
constexpr int stateVersion = 0x56423831;
class Processor;

class Parameter final : public juce::AudioProcessorParameterWithID {
public:
    Parameter(Processor& p, unsigned index);
    float getValue() const override;
    void setValue(float normalized) override;
    float getDefaultValue() const override;
    int getNumSteps() const override;
    bool isDiscrete() const override { return true; }
    juce::String getText(float value, int length) const override;
    float getValueForText(const juce::String&) const override;
private:
    Processor& processor;
    const unsigned id;
};

class Editor final : public juce::AudioProcessorEditor {
public:
    Editor(juce::AudioProcessor& owner, lex480::EditorBackend& backend)
        : AudioProcessorEditor(owner), panel(lex480::makeLarcEditor(backend, [this](lex480::EditorSize size) {
            setSize(size.width, size.height);
        })) {
        addAndMakeVisible(*panel);
        setResizable(true, true);
        setResizeLimits(384, 256, 1536, 1024);
        const auto size = lex480::initialEditorSize();
        setSize(size.width, size.height);
        panel->watch(true);
    }
    ~Editor() override { panel->watch(false); }
    void resized() override { panel->setBounds(getLocalBounds()); }
private:
    std::unique_ptr<lex480::LarcEditor> panel;
};

struct HostHooks {
    // Program changes can finish on the loader. The editor polls the published state.
    void notify() const noexcept {}
};
using Playback = fw::Playback<HostHooks>;

class Processor final : public juce::AudioProcessor, private lex480::EditorBackend, private juce::AsyncUpdater {
public:
    Processor() : AudioProcessor(BusesProperties().withInput("Input", juce::AudioChannelSet::stereo(), true)
                                                 .withOutput("Output", juce::AudioChannelSet::stereo(), true)) {
        // VST3 ParamID equals the numeric AU ID. Bypass and the host's program-list
        // parameter are appended by JUCE after the native controls and LARC actions.
        for (unsigned id = 0; id <= actionID; ++id) addParameter(new Parameter(*this, id));
        setLatencySamples(1);
    }
    ~Processor() override { releaseResources(); cancelPendingUpdate(); }
    const juce::String getName() const override { return "verb86"; }
    double getTailLengthSeconds() const override { return fw::tailSeconds(unit); }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override { return new Editor(*this, *this); }
    int getNumPrograms() override { return static_cast<int>(factory::presets.size()); }
    int getCurrentProgram() override { return static_cast<int>(unit.publicWord(larc::program)); }
    const juce::String getProgramName(int i) override {
        if (!juce::isPositiveAndBelow(i, getNumPrograms())) return {};
        const auto& preset = factory::presets[i];
        return factory::available(preset) ? preset.identity.title : "Unavailable";
    }
    void setCurrentProgram(int i) override {
        if (juce::isPositiveAndBelow(i, getNumPrograms())) select(static_cast<unsigned>(i), false, false);
    }
    void changeProgramName(int, const juce::String&) override {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override {
        return l.getMainInputChannelSet() == juce::AudioChannelSet::stereo()
            && l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }
    void prepareToPlay(double rate, int) override {
        releaseResources();
        if (rate != 48000.0) return;
        const auto module = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        const auto resources = module.getParentDirectory().getParentDirectory().getChildFile("Resources");
        try {
            if (!unit.bank.initialize(std::filesystem::u8path(resources.getFullPathName().toRawUTF8()), unit.boards,
                                      [this] { triggerAsyncUpdate(); })) {
                releaseResources();
                return;
            }
            for (auto id : larc::parameters) unit.applied[id] = unit.factoryWord(id, unit.tokenFor(id));
            unit.active = unit.word(larc::program);
            triggerAsyncUpdate();
        } catch (const std::exception&) {
            releaseResources();
        }
    }
    void releaseResources() override {
        unit.bank.stop();
        for (auto& b : unit.boards) {
            lex480_controller_destroy(b.engine);
            b = {};
        }
        unit.scheduledCount = 0;
        unit.dryHistory = {};
        unit.pitchDisplay.store(0);
        unit.larcActionRequest.store(0);
    }
    void reset() override {
        auto& b = unit.boards[unit.active];
        if (b.engine && !b.first) lex480_controller_clear_audio(b.engine);
        unit.scheduledCount = 0;
        unit.dryHistory = {};
    }

    void processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&) override {
        if (audio.getNumChannels() != 2 || !unit.bank.started()) { audio.clear(); return; }
        auto* left = audio.getWritePointer(0);
        auto* right = audio.getWritePointer(1);
        for (int begin = 0; begin < audio.getNumSamples(); begin += fw::maxFrames) {
            const unsigned count = std::min<int>(audio.getNumSamples() - begin, fw::maxFrames);
            fw::adoptPrograms(unit);
            if (!unit.boards[0].engine || !unit.boards[1].engine) {
                for (unsigned i = 0; i < count; ++i) {
                    const auto saved = unit.dryHistory;
                    unit.dryHistory = {left[begin+i], right[begin+i]};
                    left[begin+i] = saved[0]; right[begin+i] = saved[1];
                }
                continue;
            }
            for (unsigned i = 0; i < count; ++i) {
                unit.pcmIn[2*i] = fw::pcm(left[begin+i]);
                unit.pcmIn[2*i+1] = fw::pcm(right[begin+i]);
            }
            if (!fw::renderAudio(unit, count)) {
                audio.clear(begin, audio.getNumSamples() - begin);
                return;
            }
            for (unsigned i = 0; i < count; ++i) {
                left[begin+i] = unit.pcmOut[2*i] / fw::pcmScale;
                right[begin+i] = unit.pcmOut[2*i+1] / fw::pcmScale;
            }
        }
    }

    void getStateInformation(juce::MemoryBlock& block) override {
        block.reset();
        juce::MemoryOutputStream s(block, false);
        s.writeInt(stateVersion);
        const auto board = unit.word(larc::program);
        const std::array tokens{unit.bank.desired(0), unit.bank.desired(1)};
        s.writeInt(board);
        for (unsigned b = 0; b < tokens.size(); ++b) s.writeInt(factory::Bank::index(b, tokens[b]));
        s.writeBool(unit.killDry.load());
        for (unsigned id = 0; id < larc::controls.size(); ++id)
            s.writeInt(id == larc::program ? 0 : unit.word(id, tokens[larc::controls[id].board]));
    }
    void setStateInformation(const void* data, int bytes) override {
        if (!data || bytes < 4) return;
        juce::MemoryInputStream s(data, static_cast<size_t>(bytes), false);
        const auto version = s.readInt();
        if (bytes == 4 && (version == 0 || version == 1)) { setCurrentProgram(version); return; }
        if (version != stateVersion || static_cast<size_t>(bytes) != 17 + 4*larc::controls.size()) return;
        const auto active = s.readInt();
        const std::array positions{s.readInt(), s.readInt()};
        if (!juce::isPositiveAndBelow(active, 2)) return;
        for (unsigned b = 0; b < positions.size(); ++b)
            if (!juce::isPositiveAndBelow(positions[b], getNumPrograms()) || factory::presets[positions[b]].board != b) return;
        const bool killed = s.readBool();
        std::array<unsigned, larc::controls.size()> words{};
        for (unsigned id = 0; id < words.size(); ++id) {
            const auto& c = larc::controls[id];
            const auto w = static_cast<unsigned>(s.readInt());
            if (id != larc::program && w > c.last &&
                (w != c.factoryOnlyWord || factory::presets[positions[c.board]].words[c.index] != w)) return;
            words[id] = w;
        }
        for (const int b : {1-active, active}) {
            // An old state can name a withdrawn preset on either board.
            // Keep that board's current program and its own parameter values.
            const auto position = factory::available(factory::presets[positions[b]])
                                ? static_cast<unsigned>(positions[b]) : factory::Bank::index(b, unit.bank.desired(b));
            select(position, false, false);
        }
        for (unsigned id = 0; id < words.size(); ++id) {
            if (id == larc::program || !unit.hasFader(id)) continue;
            if (factory::available(factory::presets[positions[larc::controls[id].board]]))
                unit.setWord(id, words[id], unit.tokenFor(id));
        }
        unit.killDry.store(killed);
    }

private:
    friend class Parameter;
    Playback unit;

    bool select(unsigned i, bool controlThread, bool factoryReset) {
        return unit.bank.select(i, unit.values[larc::program], controlThread, factoryReset,
                                [this] { triggerAsyncUpdate(); });
    }
    void handleAsyncUpdate() override {
        for (auto id : larc::parameters) {
            if (!unit.hasFader(id)) continue;
            auto* p = getParameters()[static_cast<int>(id)];
            p->sendValueChangedMessageToListeners(p->getValue());
        }
        updateHostDisplay(ChangeDetails().withProgramChanged(true).withParameterInfoChanged(true));
    }
    unsigned last(unsigned id) const {
        if (id == larc::program) return static_cast<unsigned>(factory::presets.size() - 1);
        if (id >= killID) return 1;
        const auto& c = larc::controls[id];
        return c.last + (c.factoryOnlyLabel != nullptr);
    }
    unsigned position(unsigned id, unsigned w) const {
        if (id < killID && w == larc::controls[id].factoryOnlyWord) return larc::controls[id].last + 1;
        return w;
    }
    float normalized(unsigned id, unsigned w) const {
        const auto max = last(id);
        return max ? static_cast<float>(position(id,w)) / max : 0.0f;
    }
    unsigned raw(unsigned id, float v) const {
        const unsigned p = juce::roundToInt(std::clamp(v, 0.0f, 1.0f) * last(id));
        if (id != larc::program && id < killID && p > larc::controls[id].last) return larc::controls[id].factoryOnlyWord;
        return p;
    }
    void setNormalized(unsigned id, float value) {
        if (!std::isfinite(value)) return;
        const auto w = raw(id, value);
        if (id == larc::program) { setCurrentProgram(w); return; }
        if (id == killID) { unit.killDry.store(w != 0); return; }
        if (id == actionID) { if (w) queueAction(); return; }
        if (!unit.hasFader(id)) return;
        const auto token = unit.tokenFor(id);
        if (w <= larc::controls[id].last || w == unit.factoryWord(id, token)) unit.setWord(id, w, token);
    }
    void queueAction() {
        const auto b = unit.word(larc::program);
        const auto token = unit.bank.desired(b);
        if (Playback::hasLarcAction(b, token)) unit.larcActionRequest.store(token, std::memory_order_release);
    }
    bool read(lex480::EditorState& snapshot) const override {
        snapshot = {};
        const auto b = unit.word(larc::program);
        snapshot.token = unit.bank.desired(b);
        snapshot.preset = factory::presets[factory::Bank::index(b, snapshot.token)].identity.number;
        snapshot.romStatus = static_cast<unsigned>(unit.bank.romStatus());
        snapshot.romReady = unit.bank.romReady();
        snapshot.killDry = unit.killDry.load();
        if (Playback::isPitch(b, snapshot.token)) snapshot.pitchSteps = unit.pitchSteps(snapshot.token);
        for (auto id : larc::parameters) {
            const auto& c = larc::controls[id];
            if (c.board == b && factory::Bank::hasFader(c, snapshot.token))
                snapshot.words[id] = static_cast<std::uint16_t>(unit.word(id, snapshot.token));
        }
        return true;
    }
    bool preset(std::int32_t number) override {
        for (unsigned i = 0; i < factory::presets.size(); ++i) {
            if (factory::presets[i].identity.number != number) continue;
            if (!select(i, true, true)) return false;
            publish(larc::program, normalized(larc::program, i));
            updateHostDisplay(ChangeDetails().withProgramChanged(true));
            return true;
        }
        return false;
    }
    void publish(unsigned id, float v) {
        auto* parameter = getParameters()[static_cast<int>(id)];
        parameter->beginChangeGesture();
        parameter->setValueNotifyingHost(v);
        parameter->endChangeGesture();
    }
    bool write(unsigned id, float value, void*) override {
        if (!unit.hasFader(id)) return false;
        const auto word = fw::parameterWord(unit, id, value);
        if (word == larc::invalid) return false;
        publish(id, normalized(id, word));
        return true;
    }
    bool extraPosition(unsigned id, unsigned) const override {
        return unit.factoryWord(id, unit.tokenFor(id)) == larc::controls[id].factoryOnlyWord;
    }
    void killDry(bool enabled) override { publish(killID, enabled ? 1.0f : 0.0f); }
    void action() override { publish(actionID, 1.0f); publish(actionID, 0.0f); }
    juce::String romSource() const override { return juce::String::fromUTF8(lex480::rom::selectedPath().c_str()); }
    void chooseRom(const juce::String& s) override { unit.bank.requestRom(s.toStdString()); }
};

Parameter::Parameter(Processor& p, unsigned index)
    : AudioProcessorParameterWithID(juce::ParameterID{juce::String(index), 1},
          index == killID ? "Kill Dry" : index == actionID ? "LARC Action" : larc::controls[index].name),
      processor(p), id(index) {}
float Parameter::getValue() const {
    if (id == actionID) return 0;
    if (id == killID) return processor.unit.killDry.load() ? 1.0f : 0.0f;
    return processor.normalized(id, processor.unit.publicWord(id));
}
void Parameter::setValue(float v) { processor.setNormalized(id, v); }
float Parameter::getDefaultValue() const {
    if (id >= killID || id == larc::program) return 0;
    return processor.normalized(id, processor.unit.factoryWord(id, processor.unit.tokenFor(id)));
}
int Parameter::getNumSteps() const { return static_cast<int>(processor.last(id) + 1); }
juce::String Parameter::getText(float v, int length) const {
    const auto word = processor.raw(id, v);
    juce::String text;
    if (id == larc::program) text = processor.getProgramName(word);
    else if (id >= killID) text = word ? "On" : "Off";
    else {
        char buffer[32];
        text = juce::String::fromUTF8(larc::label(id, word, fw::displayContext(processor.unit), buffer));
    }
    return length > 0 ? text.substring(0, length) : text;
}
float Parameter::getValueForText(const juce::String& text) const {
    if (id == larc::program) {
        for (unsigned i = 0; i < factory::presets.size(); ++i)
            if (factory::available(factory::presets[i]) && text.equalsIgnoreCase(factory::presets[i].identity.title))
                return processor.normalized(id, i);
    } else if (id >= killID) {
        if (text.equalsIgnoreCase("On")) return 1;
        if (text.equalsIgnoreCase("Off")) return 0;
    } else {
        const auto word = larc::wordFromLabel(id, text.toRawUTF8(), processor.unit.publicWord(id),
                                              fw::displayContext(processor.unit));
        if (word != larc::invalid) return processor.normalized(id, word);
    }
    return getValue();
}
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor; }
