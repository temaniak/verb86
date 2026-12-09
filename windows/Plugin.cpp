#include "factory_session.hpp"
#include "larc_editor.hpp"
#include "vst_host_sample_rate.hpp"
#include <juce_audio_processors/juce_audio_processors.h>
#include <filesystem>

namespace {
namespace fw = lex480::playback;
constexpr unsigned killID = larc::killDryID, actionID = larc::actionID;
constexpr unsigned lastParameter = std::max<unsigned>(larc::controls.size() - 1, larc::globalMix);
constexpr int legacyStateVersion = 0x56423831;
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
                                                 .withOutput("Main", juce::AudioChannelSet::stereo(), true)
                                                 .withOutput("Aux", juce::AudioChannelSet::stereo(), false)) {
        // VST3 ParamID equals the numeric AU ID. Bypass and the host's program-list
        // parameter are appended by JUCE after the native controls and LARC actions.
        for (unsigned id = 0; id <= lastParameter; ++id) addParameter(new Parameter(*this, id));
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
            && l.getMainOutputChannelSet() == juce::AudioChannelSet::stereo()
            && (l.getChannelSet(false, 1).isDisabled() || l.getChannelSet(false, 1) == juce::AudioChannelSet::stereo());
    }
    void prepareToPlay(double rate, int) override {
        releaseResources();
        if (!lex480::vst_rate::HostSampleRate::supports(rate)) return;
        nativeRate = rate == 48000.0;
        rateOutput.prepare(rate);
        rateAux.prepare(rate);
        rateGain.prepare(rate);
        dryHistory.fill({}); dryWrite = 0;
        const auto module = juce::File::getSpecialLocation(juce::File::currentExecutableFile);
        const auto resources = module.getParentDirectory().getParentDirectory().getChildFile("Resources");
        try {
            if (!unit.bank.initialize(std::filesystem::u8path(resources.getFullPathName().toRawUTF8()), unit.boards,
                                      [this] { triggerAsyncUpdate(); })) {
                releaseResources();
                return;
            }
            for (unsigned m = 0; m < unit.boards.size(); ++m) unit.resetApplied(m);
            unit.active = unit.routing.load().mode == lex480::Configuration::Legacy
                        ? static_cast<unsigned>(unit.legacySelection.load()) : 0;
            setLatencySamples(static_cast<int>(rateOutput.latency(lex480::latency(unit.routing.load().mode))));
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
        unit.clearAudio();
        for (auto& display : unit.pitchDisplay) display.store(0);
        for (auto& request : unit.larcActionRequest) request.store(0);
    }
    void reset() override {
        unit.clearAudio(); rateOutput.reset(); rateAux.reset(); rateGain.reset();
        dryHistory.fill({}); dryWrite = 0;
    }

    void processBlock(juce::AudioBuffer<float>& audio, juce::MidiBuffer&) override {
        if (!unit.bank.started()) { audio.clear(); return; }
        auto main = getBusBuffer(audio, false, 0);
        auto aux = getBusBuffer(audio, false, 1);
        const bool hasAux = aux.getNumChannels() == 2;
        auto* left = main.getWritePointer(0);
        auto* right = main.getWritePointer(1);
        auto* auxL = hasAux ? aux.getWritePointer(0) : nullptr;
        auto* auxR = hasAux ? aux.getWritePointer(1) : nullptr;
        const auto route = unit.routing.load();
        if (nativeRate) {
            processEngine(left, right, auxL, auxR, audio.getNumSamples(), route);
            return;
        }
        // Keep conversion clocks in sync for Main and Aux, even if Aux is disabled.
        const auto delay = lex480::latency(route.mode);
        const auto compensation = rateOutput.latency(delay);
        const bool killDry = unit.dryKilled();
        for (unsigned offset = 0, frames = static_cast<unsigned>(audio.getNumSamples()); offset < frames;) {
            const auto count = std::min(frames - offset, rateOutput.chunkSize());
            auto* el = bridge[0].data(); auto* er = bridge[1].data();
            auto* al = bridge[2].data(); auto* ar = bridge[3].data();
            const auto engineFrames = rateOutput.convertInput({left, right, 1}, offset, count, {el, er, 1});
            processEngine(el, er, hasAux ? al : nullptr, hasAux ? ar : nullptr, engineFrames, route, wetGain.data());
            for (unsigned i = 0; i < count; ++i) {
                dryHistory[dryWrite] = {left[offset+i], right[offset+i]};
                delayedHostDry[i] = dryHistory[(dryWrite + dryHistory.size() - compensation) % dryHistory.size()];
                dryWrite = (dryWrite + 1) % dryHistory.size();
            }
            if (!hasAux) { std::fill_n(al, engineFrames, 0.0f); std::fill_n(ar, engineFrames, 0.0f); }
            rateOutput.convertOutput({el, er, 1}, {left, right, 1}, offset, count, delay);
            rateAux.convertOutput({al, ar, 1}, hasAux ? lex480::vst_rate::StereoOutput{auxL + offset, auxR + offset, 1}
                                                    : lex480::vst_rate::StereoOutput{discardL.data(), discardR.data(), 1},
                                  0, count, delay);
            rateGain.convertOutput({wetGain.data(), wetGain.data(), 1}, {hostWetGain.data(), hostWetGain.data(), 1},
                                   0, count, delay);
            if (!killDry) for (unsigned i = 0; i < count; ++i) {
                auto gain = std::clamp(1.0f - hostWetGain[i], 0.0f, 1.0f);
                if (gain < 2.0e-6f) gain = 0.0f;
                if (gain > 1.0f - 2.0e-6f) gain = 1.0f;
                const auto l = gain * delayedHostDry[i][0], r = gain * delayedHostDry[i][1];
                left[offset+i] += l; right[offset+i] += r;
                if (hasAux) { auxL[offset+i] += l; auxR[offset+i] += r; }
            }
            offset += count;
        }
    }

    void processEngine(float* left, float* right, float* auxL, float* auxR, int frames, lex480::Routing route, float* wetEnvelope = nullptr) {
        const bool hasAux = auxL != nullptr;
        const bool killDry = unit.dryKilled();
        for (int begin = 0; begin < frames; begin += fw::maxFrames) {
            const unsigned count = std::min<int>(frames - begin, fw::maxFrames);
            fw::adoptPrograms(unit);
            if (!unit.boards[0].engine || !unit.boards[1].engine) {
                for (unsigned i = 0; i < count; ++i) {
                    auto saved = unit.delayedDry(left[begin+i], right[begin+i], route.mode);
                    if (killDry || wetEnvelope) saved = {};
                    if (wetEnvelope) wetEnvelope[begin+i] = 0.0f;
                    left[begin+i] = saved[0]; right[begin+i] = saved[1];
                    if (hasAux) { auxL[begin+i] = saved[0]; auxR[begin+i] = saved[1]; }
                }
                continue;
            }
            for (unsigned i = 0; i < count; ++i) {
                unit.pcmIn[2*i] = fw::pcm(left[begin+i]);
                unit.pcmIn[2*i+1] = fw::pcm(right[begin+i]);
            }
            if (!fw::renderAudio(unit, count, route.mode)) {
                std::fill(left + begin, left + frames, 0.0f);
                std::fill(right + begin, right + frames, 0.0f);
                if (hasAux) {
                    std::fill(auxL + begin, auxL + frames, 0.0f);
                    std::fill(auxR + begin, auxR + frames, 0.0f);
                }
                return;
            }
            for (unsigned i = 0; i < count; ++i) {
                const auto mixed = fw::mixOutput(unit, route, hasAux, killDry || wetEnvelope, i, left[begin+i], right[begin+i]);
                if (wetEnvelope) wetEnvelope[begin+i] = unit.outputMix.gain;
                left[begin+i] = mixed.main[0];
                right[begin+i] = mixed.main[1];
                if (hasAux) { auxL[begin+i] = mixed.aux[0]; auxR[begin+i] = mixed.aux[1]; }
            }
        }
    }

    void getStateInformation(juce::MemoryBlock& block) override {
        const auto state = fw::saveSession(unit);
        block.replaceAll(&state, sizeof(state));
    }
    void setStateInformation(const void* data, int bytes) override {
        if (!data || bytes < 4) return;
        fw::Session state;
        if (!fw::decodeSession(state, data, static_cast<std::size_t>(bytes))) {
            state = {};
            juce::MemoryInputStream stream(data, static_cast<size_t>(bytes), false);
            const auto version = stream.readInt();
            if (bytes == 4 && (version == 0 || version == 1)) {
                unit.routing.store(lex480::Routing{});
                unit.wetMix.store(larc::fullWet);
                setCurrentProgram(version);
                triggerAsyncUpdate();
                return;
            }
            if (version != legacyStateVersion || static_cast<size_t>(bytes) != 17 + 4*larc::legacyControlCount) return;
            state.legacySelection = static_cast<std::uint32_t>(stream.readInt());
            for (auto& position : state.positions) position = static_cast<std::uint32_t>(stream.readInt());
            state.dryFlags = stream.readBool();
            for (auto& machine : state.words) machine.fill(larc::invalid);
            for (unsigned id = 0; id < larc::legacyControlCount; ++id) {
                const auto word = static_cast<std::uint32_t>(stream.readInt());
                if (id == larc::program) continue;
                const auto& c = larc::controls[id];
                const auto position = state.positions[c.board];
                if (position >= factory::presets.size()) return;
                const auto nativeDefault = factory::presets[position].words[c.index];
                if (word != nativeDefault && (position != c.board || word != c.factory))
                    state.words[c.board][id] = word;
            }
        }
        if (fw::restoreSession(unit, state)) triggerAsyncUpdate();
    }

private:
    friend class Parameter;
    Playback unit;
    bool nativeRate = true;
    lex480::vst_rate::HostSampleRate rateOutput, rateAux, rateGain;
    std::array<lex480::vst_rate::StereoFrame, 2048> dryHistory{};
    std::array<lex480::vst_rate::StereoFrame, fw::maxFrames> delayedHostDry{};
    std::array<float, fw::maxFrames> wetGain{}, hostWetGain{};
    std::size_t dryWrite = 0;
    std::array<std::array<float, fw::maxFrames>, 4> bridge{};
    std::array<float, fw::maxFrames> discardL{}, discardR{};

    bool select(unsigned i, bool controlThread, bool factoryReset) {
        return unit.selectProgram(i, controlThread, factoryReset,
                                [this] { triggerAsyncUpdate(); });
    }
    void handleAsyncUpdate() override {
        setLatencySamples(static_cast<int>(rateOutput.latency(lex480::latency(unit.routing.load().mode))));
        for (auto id : larc::parameters) {
            if (!unit.hasFader(id)) continue;
            auto* p = getParameters()[static_cast<int>(id)];
            p->sendValueChangedMessageToListeners(p->getValue());
        }
        auto* wet = getParameters()[static_cast<int>(larc::globalMix)];
        wet->sendValueChangedMessageToListeners(wet->getValue());
        updateHostDisplay(ChangeDetails().withProgramChanged(true).withParameterInfoChanged(true));
    }
    unsigned last(unsigned id) const {
        if (id == larc::program) return static_cast<unsigned>(factory::presets.size() - 1);
        if (id == larc::globalMix) return larc::fullWet;
        if (!larc::isControl(id)) return 1;
        const auto& c = larc::controls[id];
        return c.last + (c.factoryOnlyLabel != nullptr);
    }
    unsigned position(unsigned id, unsigned w) const {
        if (larc::isControl(id) && w == larc::controls[id].factoryOnlyWord) return larc::controls[id].last + 1;
        return w;
    }
    float normalized(unsigned id, unsigned w) const {
        const auto max = last(id);
        return max ? static_cast<float>(std::min(position(id, w), max)) / max : 0.0f;
    }
    unsigned raw(unsigned id, float v) const {
        const unsigned p = juce::roundToInt(std::clamp(v, 0.0f, 1.0f) * last(id));
        if (id != larc::program && larc::isControl(id) && p > larc::controls[id].last) return larc::controls[id].factoryOnlyWord;
        return p;
    }
    void setNormalized(unsigned id, float value) {
        if (!std::isfinite(value)) return;
        const auto w = raw(id, value);
        if (id == larc::globalMix) { unit.wetMix.store(w, std::memory_order_relaxed); return; }
        if (id == larc::program) { setCurrentProgram(w); return; }
        if (id == killID) { unit.setKillDry(w != 0); return; }
        if (id == actionID) { if (w) queueAction(); return; }
        const auto machine = unit.machineFor(id);
        const auto token = unit.tokenForMachine(machine);
        if (!unit.hasFader(machine, id)) return;
        const auto& control = larc::controls[id];
        const auto& preset = factory::presets[factory::Bank::index(machine, token)];
        // Twin Delays factory word 255 is the same saturated endpoint as the
        // final position for level and pan. Retain the stored word on host echo.
        if (lex480::rom::isTwinDelaysProgram(preset.identity.number) && w == control.last && w < 255 &&
            unit.word(machine, id, token) == 255 && !control.factoryOnlyLabel) return;
        if (w <= control.last || w == unit.factoryWord(machine, id, token))
            unit.setWord(machine, id, w, token);
    }
    void queueAction() { unit.queueAction(); }
    bool read(lex480::EditorState& snapshot) const override {
        snapshot = {};
        snapshot.route = unit.routing.load();
        snapshot.separateAux = getChannelCountOfBus(false, 1) == 2;
        const auto machine = unit.editorMachine(snapshot.route);
        snapshot.machine = static_cast<std::uint8_t>(machine);
        snapshot.token = unit.bank.desired(machine);
        snapshot.preset = factory::presets[factory::Bank::index(machine, snapshot.token)].identity.number;
        snapshot.romStatus = static_cast<unsigned>(unit.bank.romStatus());
        snapshot.romReady = unit.bank.romReady();
        snapshot.killDry = unit.dryKilled();
        snapshot.wetMix = static_cast<std::uint8_t>(unit.wetMix.load());
        if (Playback::isPitch(machine, snapshot.token)) snapshot.pitchSteps = unit.pitchSteps(machine, snapshot.token);
        for (auto id : larc::parameters)
            if (factory::Bank::hasFader(larc::controls[id], machine, snapshot.token))
                snapshot.words[id] = static_cast<std::uint16_t>(unit.word(machine, id, snapshot.token));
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
        if (id == larc::globalMix) {
            const auto percent = larc::wetMixWord(value);
            if (percent == larc::invalid) return false;
            publish(id, normalized(id, percent));
            return true;
        }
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
    void setRouting(lex480::Routing route) override {
        if (!route.valid()) return;
        unit.routing.store(route);
        triggerAsyncUpdate();
    }
    juce::String romSource() const override { return juce::String::fromUTF8(lex480::rom::selectedPath().c_str()); }
    void chooseRom(const juce::String& s) override { unit.bank.requestRom(s.toStdString()); }
};

Parameter::Parameter(Processor& p, unsigned index)
    : AudioProcessorParameterWithID(juce::ParameterID{juce::String(index), 1},
          index == killID ? "Kill Dry" : index == actionID ? "LARC Action" :
          index == larc::globalMix ? larc::globalMixName : larc::controls[index].name),
      processor(p), id(index) {}
float Parameter::getValue() const {
    if (id == actionID) return 0;
    if (id == larc::globalMix) return processor.normalized(id, processor.unit.wetMix.load());
    if (id == killID) return processor.unit.dryKilled() ? 1.0f : 0.0f;
    return processor.normalized(id, processor.unit.publicWord(id));
}
void Parameter::setValue(float v) { processor.setNormalized(id, v); }
float Parameter::getDefaultValue() const {
    if (id == larc::globalMix) return 1.0f;
    if (!larc::isControl(id) || id == larc::program) return 0;
    return processor.normalized(id, processor.unit.factoryWord(id, processor.unit.tokenFor(id)));
}
int Parameter::getNumSteps() const { return static_cast<int>(processor.last(id) + 1); }
juce::String Parameter::getText(float v, int length) const {
    const auto word = processor.raw(id, v);
    juce::String text;
    if (id == larc::program) text = processor.getProgramName(word);
    else if (id == larc::globalMix) text = juce::String(word) + "%";
    else if (!larc::isControl(id)) text = word ? "On" : "Off";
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
    } else if (id == larc::globalMix) {
        const auto percent = larc::wetMixFromText(text.toRawUTF8());
        if (percent != larc::invalid) return processor.normalized(id, percent);
    } else if (!larc::isControl(id)) {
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
