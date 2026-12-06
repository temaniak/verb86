#include "larc_editor.hpp"
#include "larc_fader_names.hpp"
#include "factory_availability.hpp"
#include <algorithm>
#include "larc_parameters.hpp"
#include "rom_v410.hpp"
#include <array>
#include <cstdlib>
#include <utility>

namespace {

struct BrowserProgram { std::int32_t number; unsigned key, algorithm; const char* title; };
struct BrowserBank {
    int number;
    const char* title;
    std::array<BrowserProgram, 10> entries{}; // Physical LARC keys 1–9 and 0.
    std::span<const BrowserProgram> programs;

    template<std::size_t N>
    BrowserBank(int bank, const char* label, const BrowserProgram (&source)[N]) : number(bank), title(label) {
        static_assert(N <= 10);
        const auto end = std::copy_if(std::begin(source), std::end(source), entries.begin(),
            [](const auto& p) { return factory::publishedFactoryNumber(p.number); });
        programs = {entries.begin(), end};
    }
    BrowserBank(const BrowserBank&) = delete;
};
struct PageFader { std::uint32_t id; const char* shortName; const char* actionTitle = nullptr; };
using LarcPage = std::array<PageFader, 6>;
struct BrowserLayout { unsigned algorithm; std::span<const LarcPage> pages; const char* name; };
#include "browser-banks.inc"
#include "factory-pages.inc"

using juce::dontSendNotification;
using juce::Justification;

constexpr int panelWidth = 768, panelHeight = 512;
constexpr std::array zooms{60, 75, 90, 100, 125};
constexpr unsigned initialZoom = 1;
constexpr std::array<unsigned, 2> dryIDs{32, 33};

const juce::Colour paper{0xfff1ede6}, ink{0xff141614}, screen{0xff24352b};
const juce::Colour rule{0xff62625b}, selectedKey{0xffd0cdc5};

lex480::EditorSize sizeAtZoom(unsigned index) {
    return {juce::roundToInt(panelWidth * zooms[index] / 100.0),
            juce::roundToInt(panelHeight * zooms[index] / 100.0)};
}

juce::Font font(float size, bool bold = false, bool mono = false) {
    return juce::Font(juce::FontOptions(mono ? juce::Font::getDefaultMonospacedFontName()
                                             : juce::Font::getDefaultSansSerifFontName(),
                                       size, bold ? juce::Font::bold : juce::Font::plain));
}

void setupLabel(juce::Label& label, juce::Font type, juce::Colour color, Justification alignment) {
    label.setFont(type);
    label.setColour(juce::Label::textColourId, color);
    label.setJustificationType(alignment);
    label.setBorderSize(juce::BorderSize<int>{0});
    label.setInterceptsMouseClicks(false, false);
}

unsigned mixID(const BrowserLayout& layout) {
    for (const auto& page : layout.pages)
        for (const auto& fader : page)
            if (fader.id != larc::invalid && larc::wetDryMix(larc::controls[fader.id])) return fader.id;
    return larc::invalid;
}

int mixPercent(unsigned id, unsigned word) {
    const char* label = larc::controls[id].labels[word];
    return std::string_view(label) == "ALL EFFECTS" ? 100 : std::atoi(label);
}

enum class Face { Key, Caption, Readout, ScreenLabel, ScreenKey, MenuRow, Machine, TwoLineKey };

class MixReadout final : public juce::Label {
public:
    MixReadout() {
        setEditable(false, true, false);
        setMouseCursor(juce::MouseCursor::UpDownResizeCursor);
        setTooltip("Drag up or down to adjust wet level. Double-click to enter a percentage.");
        onEditorShow = [this] {
            auto* input = getCurrentTextEditor();
            input->setInputRestrictions(3, "0123456789");
            input->setJustification(Justification::centred);
            input->setText(juce::String(percent), false);
            input->selectAll();
        };
        onTextChange = [this] {
            const auto value = larc::wetMixFromText(getText().trim().toRawUTF8());
            if (value != larc::invalid && changed) changed(value);
            showPercent(percent);
        };
    }

    void showPercent(unsigned value) {
        percent = value;
        if (!isBeingEdited()) setText(juce::String(value) + "% Wet", dontSendNotification);
    }
    std::function<void(unsigned)> changed;

private:
    void mouseDown(const juce::MouseEvent& event) override {
        initialPercent = static_cast<int>(percent);
        juce::Label::mouseDown(event);
    }
    void mouseDrag(const juce::MouseEvent& event) override {
        if (!event.mods.isLeftButtonDown() || isBeingEdited() || !changed) return;
        const auto next = std::clamp(initialPercent - event.getDistanceFromDragStartY() / 2,
                                     0, static_cast<int>(larc::fullWet));
        if (static_cast<unsigned>(next) != percent) changed(static_cast<unsigned>(next));
    }
    unsigned percent = larc::fullWet;
    int initialPercent = larc::fullWet;
};

class PanelButton final : public juce::Button {
public:
    PanelButton() : Button("") {}

    void style(Face nextFace, juce::Font nextFont) {
        face = nextFace;
        type = nextFont;
    }

private:
    void paintButton(juce::Graphics& g, bool hover, bool down) override {
        const auto bounds = getLocalBounds();
        const bool outline = face == Face::Key || face == Face::ScreenKey ||
                             face == Face::Machine || face == Face::TwoLineKey;
        const bool inScreen = face == Face::ScreenKey || face == Face::ScreenLabel;
        const bool activeMachine = face == Face::Machine && getToggleState();
        auto textColor = (inScreen || activeMachine ? paper : ink).withMultipliedAlpha(isEnabled() ? 1.0f : .54f);
        if (outline) {
            const auto shape = bounds.toFloat().reduced(.6f);
            auto fill = inScreen || activeMachine ? screen : getToggleState() ? selectedKey : paper;
            if (isEnabled() && (hover || down)) fill = fill.interpolatedWith(rule, down ? .23f : .11f);
            g.setColour(fill);
            g.fillRoundedRectangle(shape, 3.0f);
            g.setColour(textColor);
            g.drawRoundedRectangle(shape, 3.0f, inScreen ? 1.7f : 1.0f);
        }
        if (face == Face::MenuRow && (hover || down || getToggleState())) {
            g.setColour(selectedKey);
            g.fillRoundedRectangle(bounds.toFloat().reduced(1.0f), 3.0f);
        }
        g.setColour(textColor);
        g.setFont(type);
        const auto textBounds = bounds.reduced(outline ? 4 : 1, 2);
        const auto text = getButtonText();
        const auto alignment = outline || face == Face::Readout ? Justification::centred : Justification::centredLeft;
        const juce::Graphics::ScopedSaveState save(g);
        g.reduceClipRegion(textBounds);
        if (face == Face::TwoLineKey)
            drawKeyText(g, text, textBounds);
        else
            g.drawFittedText(text, textBounds, alignment, 1, .6f);
    }

    void drawKeyText(juce::Graphics& g, const juce::String& text, juce::Rectangle<int> bounds) const {
        const auto width = [&](const juce::String& line) { return juce::GlyphArrangement::getStringWidth(type, line); };
        auto breakAt = text.indexOfChar('\n');
        if (breakAt < 0 && width(text) > bounds.getWidth()) {
            float best = width(text);
            for (int space = text.indexOfChar(' '); space >= 0; space = text.indexOfChar(space + 1, ' ')) {
                const auto widest = std::max(width(text.substring(0, space)), width(text.substring(space + 1)));
                if (widest < best) {
                    breakAt = space;
                    best = widest;
                }
            }
        }
        const auto first = breakAt < 0 ? text : text.substring(0, breakAt);
        const auto second = breakAt < 0 ? juce::String{} : text.substring(breakAt + 1);
        const auto widest = std::max(width(first), width(second));
        const auto availableWidth = static_cast<float>(bounds.getWidth() - 1);
        if (widest > availableWidth) g.setFont(type.withHeight(type.getHeight() * availableWidth / widest));
        if (second.isEmpty()) {
            g.drawText(first, bounds, Justification::centred, false);
        } else {
            auto top = bounds.removeFromTop(bounds.getHeight() / 2);
            g.drawText(first, top, Justification::centred, false);
            g.drawText(second, bounds, Justification::centred, false);
        }
    }

    Face face = Face::Key;
    juce::Font type{juce::FontOptions{15.0f}};
};

class ProgramPicker final : public juce::Component {
public:
    ProgramPicker(std::function<void(const BrowserBank&)> preview, std::function<void(const BrowserProgram&)> choose)
        : previewBank(std::move(preview)), chooseProgram(std::move(choose)) {
        setName("Banks and Programs");
        setWantsKeyboardFocus(true);
        bankViewport.setViewedComponent(&bankList, false);
        bankViewport.setScrollBarsShown(true, false);
        addAndMakeVisible(bankViewport);
        algorithms.style(Face::MenuRow, font(12, true));
        algorithms.setButtonText("ALGORITHMS " + juce::String::fromUTF8("▾"));
        algorithms.onClick = [this] { showAlgorithms(); };
        addAndMakeVisible(algorithms);
        for (unsigned i = 0; i < bankRows.size(); ++i) {
            auto& row = bankRows[i];
            row.style(Face::MenuRow, font(14, true));
            row.setButtonText(juce::String::fromUTF8(browserBanks[i].title));
            row.onClick = [this, i] { selectBank(browserBanks[i]); previewBank(browserBanks[i]); };
            bankList.addAndMakeVisible(row);
        }
        for (unsigned i = 0; i < programRows.size(); ++i) {
            auto& row = programRows[i];
            row.style(Face::MenuRow, font(14));
            row.onClick = [this, i] {
                if (!bank || i >= bank->programs.size()) return;
                setVisible(false);
                chooseProgram(bank->programs[i]);
            };
            addAndMakeVisible(row);
        }
    }

    void show(const BrowserBank& initial, const BrowserProgram* sounding) {
        current = sounding;
        selectBank(initial);
        setVisible(true);
        toFront(true);
        if (isShowing()) grabKeyboardFocus();
    }

private:
    static constexpr int x = 43, y = 93, width = 412, height = 238;

    void paint(juce::Graphics& g) override {
        const juce::Rectangle<float> sheet{static_cast<float>(x), static_cast<float>(y),
                                          static_cast<float>(width), static_cast<float>(height)};
        g.setColour(paper);
        g.fillRoundedRectangle(sheet, 3.0f);
        g.setColour(rule);
        g.drawRoundedRectangle(sheet, 3.0f, 1.0f);
        g.fillRect(x + 169, y + 9, 1, height - 18);
        g.setFont(font(13, true));
        g.drawText("BANK", juce::Rectangle<int>{x + 7, y + 3, 150, 21}, Justification::centredLeft);
        g.drawText("PROGRAM", juce::Rectangle<int>{x + 179, y + 3, width - 185, 21}, Justification::centredLeft);
    }

    void resized() override {
        bankViewport.setBounds(x + 6, y + 25, 158, height - 31);
        const auto bankWidth = bankViewport.getMaximumVisibleWidth();
        bankList.setSize(bankWidth, static_cast<int>(bankRows.size()) * 20);
        for (int i = 0; i < static_cast<int>(bankRows.size()); ++i)
            bankRows[i].setBounds(0, i * 20, bankWidth, 20);
        algorithms.setBounds(x + width - 122, y + 4, 115, 20);
        for (int i = 0; i < static_cast<int>(programRows.size()); ++i)
            programRows[i].setBounds(x + 178, y + 25 + i * 20, width - 184, 20);
    }

    void mouseDown(const juce::MouseEvent& event) override {
        if (!juce::Rectangle<int>{x, y, width, height}.contains(event.getPosition())) setVisible(false);
    }

    bool keyPressed(const juce::KeyPress& key) override {
        if (!key.isKeyCode(juce::KeyPress::escapeKey)) return false;
        setVisible(false);
        return true;
    }

    void selectBank(const BrowserBank& selection) {
        bank = &selection;
        const auto selectedY = static_cast<int>(bank - browserBanks) * 20;
        const auto viewY = bankViewport.getViewPositionY();
        const auto viewHeight = bankViewport.getHeight();
        if (selectedY < viewY || selectedY + 20 > viewY + viewHeight)
            bankViewport.setViewPosition(0, selectedY);
        for (unsigned i = 0; i < bankRows.size(); ++i)
            bankRows[i].setToggleState(bank == &browserBanks[i], dontSendNotification);
        for (unsigned i = 0; i < programRows.size(); ++i) {
            auto& row = programRows[i];
            row.setVisible(i < bank->programs.size());
            if (i >= bank->programs.size()) continue;
            const auto& entry = bank->programs[i];
            row.setButtonText(juce::String::fromUTF8(entry.title));
            row.setToggleState(current == &entry, dontSendNotification);
        }
    }

    void showAlgorithms() {
        juce::PopupMenu menu;
        for (const auto& layout : browserLayouts) {
            juce::PopupMenu programs;
            for (const auto& group : browserBanks)
                for (const auto& entry : group.programs)
                    if (entry.algorithm == layout.algorithm)
                        programs.addItem(entry.number, juce::String::fromUTF8(entry.title), true, current == &entry);
            menu.addSubMenu(layout.name, programs);
        }
        const auto options = juce::PopupMenu::Options{}.withTargetComponent(&algorithms).withParentComponent(this);
        menu.showMenuAsync(options, [safe = juce::Component::SafePointer<ProgramPicker>(this)](int result) {
            if (safe == nullptr || result == 0) return;
            for (const auto& group : browserBanks) {
                const auto entry = std::find_if(group.programs.begin(), group.programs.end(),
                                                [result](const auto& program) { return program.number == result; });
                if (entry == group.programs.end()) continue;
                safe->setVisible(false);
                safe->chooseProgram(*entry);
                return;
            }
        });
    }

    std::function<void(const BrowserBank&)> previewBank;
    std::function<void(const BrowserProgram&)> chooseProgram;
    const BrowserProgram* current = nullptr;
    const BrowserBank* bank = nullptr;
    juce::Component bankList;
    juce::Viewport bankViewport;
    PanelButton algorithms;
    std::array<PanelButton, std::size(browserBanks)> bankRows;
    std::array<PanelButton, 10> programRows;
};

class FaderLook final : public juce::LookAndFeel_V4 {
public:
    int getSliderThumbRadius(juce::Slider&) override { return 7; }

    void drawLinearSlider(juce::Graphics& g, int x, int y, int width, int height,
                          float position, float, float, juce::Slider::SliderStyle, juce::Slider& slider) override {
        const float center = static_cast<float>(x) + static_cast<float>(width) / 2.0f;
        g.setColour(ink.withAlpha(slider.isEnabled() ? .8f : .35f));
        g.fillRoundedRectangle(center - 2.0f, static_cast<float>(y) - 6.0f,
                               4.0f, static_cast<float>(height) + 12.0f, 1.0f);
        const juce::Rectangle<float> cap{center - 19.0f, position - 6.0f, 38.0f, 12.0f};
        g.setColour(paper);
        g.fillRoundedRectangle(cap, 1.0f);
        g.setColour(ink.withAlpha(slider.isEnabled() ? 1.0f : .4f));
        g.drawRoundedRectangle(cap, 1.0f, 1.6f);
    }
};

class Panel final : public juce::Component, private juce::MultiTimer {
public:
    Panel(lex480::EditorBackend& au, juce::Component& host, std::function<void(lex480::EditorSize)> resize)
        : unit(au), viewport(host), requestSize(std::move(resize)),
          picker([this](const BrowserBank& group) { browse = &group; refreshKeys(); },
                 [this](const BrowserProgram& entry) { load(entry); }) {
        const auto keyFont = font(22, true);
        const auto controlFont = font(16, true);
        const auto screenFont = font(25, true, true);
        setName("480 LARC");
        label(heading, "lex480-heading", "verb86", {32, 14, 84, 33}, font(25, true));
        label(scaleText, "lex480-scale", "75%", {155, 20, 51, 22}, controlFont, Justification::centred);
        label(mixText, "lex480-mix-label", "DRY / WET", {348, 20, 91, 22}, controlFont, Justification::centred);
        label(detail, "lex480-detail", "", {44, 96, 667, 28}, font(22, true, true), Justification::centredLeft, paper);
        label(pageText, "lex480-page", "", {521, 70, 162, 28}, font(22, true, true), Justification::centred, paper);

        button(smaller, "lex480-scale-down", juce::String::fromUTF8("−"), {122, 17, 29, 26}, Face::Key, controlFont, [this] { changeZoom(-1); });
        button(bigger, "lex480-scale-up", "+", {210, 17, 29, 26}, Face::Key, controlFont, [this] { changeZoom(1); });
        smaller.setTitle("Zoom Out");
        bigger.setTitle("Zoom In");
        button(romInput, "lex480-rom", "LOAD ROM", {251, 17, 81, 26}, Face::Key, font(14, true), [this] { chooseRom(); });
        romInput.setTitle("Import Lexicon 480L V4.10 ROM");
        button(drier, "lex480-drier", juce::String::fromUTF8("−"), {448, 17, 30, 26}, Face::Key, controlFont, [this] {
            if (state.wetMix > 0) setWetMix(state.wetMix - 1);
        });
        drier.setTitle("Decrease Global Wet");
        label(wet, "lex480-wet-percent", "", {485, 17, 96, 26}, controlFont, Justification::centred, paper);
        wet.setTitle("Global Dry/Wet");
        wet.setInterceptsMouseClicks(true, true);
        wet.setColour(juce::Label::backgroundColourId, screen);
        wet.setColour(juce::Label::backgroundWhenEditingColourId, screen);
        wet.setColour(juce::Label::textWhenEditingColourId, paper);
        wet.changed = [this](unsigned value) { setWetMix(value); };
        button(wetter, "lex480-wetter", "+", {588, 17, 30, 26}, Face::Key, controlFont, [this] {
            if (state.wetMix < larc::fullWet) setWetMix(state.wetMix + 1);
        });
        wetter.setTitle("Increase Global Wet");
        button(kill, "lex480-kill", "Algorithm Kill Dry", {631, 17, 117, 26}, Face::Key, font(13, true), [this] {
            unit.killDry(!state.killDry);
            refresh();
        });
        kill.setTitle("Selected Algorithm Kill Dry");

        button(program, "lex480-program", "", {43, 60, 416, 32}, Face::ScreenLabel, screenFont, [this] { showPrograms(); });
        program.setTitle("Bank and Program");
        button(bank, "lex480-bank", "", {34, 147, 389, 37}, Face::Caption, font(25, true), [this] { showBanks(); });
        bank.setTitle("Bank");
        button(cfg, "lex480-cfg", "Single", {34, 190, 154, 34}, Face::Key, controlFont, [this] { showConfigurations(); });
        cfg.setTitle("Configuration");
        for (unsigned i = 0; i < machines.size(); ++i) {
            const auto name = i == 0 ? "A" : "B";
            button(machines[i], juce::String("lex480-mach-") + (i == 0 ? "a" : "b"), name,
                   {196 + static_cast<int>(i) * 51, 190, 45, 34}, Face::Machine, keyFont,
                   [this, i] { selectMachine(i); });
            machines[i].setTitle(juce::String("Edit Machine ") + name);
        }
        button(monitor, "lex480-monitor", "Main", {300, 190, 123, 34}, Face::TwoLineKey, font(15, true),
               [this] { showMonitoring(); });
        button(previous, "lex480-page-back", juce::String::fromUTF8("‹"), {471, 66, 41, 30}, Face::ScreenKey, screenFont, [this] { changePage(-1); });
        previous.setTitle("Previous Page");
        button(next, "lex480-page-next", juce::String::fromUTF8("›"), {692, 66, 41, 30}, Face::ScreenKey, screenFont, [this] { changePage(1); });
        next.setTitle("Next Page");

        for (int i = 0; i < static_cast<int>(keys.size()); ++i) {
            const auto digit = (i + 1) % 10;
            button(keys[i], "lex480-digit-" + juce::String(digit), juce::String(digit),
                   {446 + i % 5 * 61, 147 + i / 5 * 38, 54, 32}, Face::Key, keyFont,
                   [this, digit] { loadDigit(static_cast<unsigned>(digit)); });
        }
        for (int i = 0; i < static_cast<int>(sliders.size()); ++i) {
            const auto x = 33 + i * 122;
            const auto suffix = juce::String(i);
            const auto select = [this, i] { selectControl(i); };
            button(names[i], "lex480-name-" + suffix, "", {x - 10, 249, 116, 41}, Face::TwoLineKey, font(16, true), select);
            button(values[i], "lex480-value-" + suffix, "", {x, 457, 96, 33}, Face::Readout, font(20, true, true), select);

            auto& slider = sliders[i];
            slider.setComponentID("lex480-fader-" + suffix);
            slider.setSliderStyle(juce::Slider::LinearVertical);
            slider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
            slider.setLookAndFeel(&faderLook);
            slider.onDragStart = [this, i] { drag = i; discardedDrag = -1; };
            slider.onValueChange = [this, i] { changeFader(i); };
            slider.onDragEnd = [this, i] {
                if (discardedDrag == i) {
                    discardedDrag = -1;
                    updateControls();
                } else if (drag == i) {
                    drag = -1;
                    changeFader(i);
                }
            };
            slider.setBounds(x + 23, 298, 50, 152);
            addAndMakeVisible(slider);
        }
        setSize(panelWidth, panelHeight);
        picker.setBounds(getLocalBounds());
        addChildComponent(picker);
        refresh();
    }

    ~Panel() override {
        watch(false);
        for (auto& slider : sliders) slider.setLookAndFeel(nullptr);
    }

    void watch(bool attached) {
        hosted = attached;
        if (attached) {
            refresh();
            startTimer(Poll, 120);
            startTimer(KeepAlive, 200);
        } else {
            stopTimer(Poll);
            stopTimer(KeepAlive);
            picker.setVisible(false);
            cancelEdit();
        }
    }

    void displayScale(float scale) {
        scaleText.setText(juce::String(std::lround(100.0f * scale)) + "%", dontSendNotification);
        smaller.setEnabled(zoom > 0);
        bigger.setEnabled(zoom + 1 < zooms.size());
    }

private:
    enum { Poll = 1, Edit, KeepAlive };

    void label(juce::Label& component, const char* id, const char* title,
               juce::Rectangle<int> bounds, juce::Font type,
               Justification alignment = Justification::centredLeft, juce::Colour color = ink) {
        component.setComponentID(id);
        setupLabel(component, type, color, alignment);
        component.setText(title, dontSendNotification);
        component.setBounds(bounds);
        addAndMakeVisible(component);
    }

    void button(PanelButton& component, const juce::String& id, const juce::String& title,
                juce::Rectangle<int> bounds, Face face, juce::Font type, std::function<void()> action) {
        component.setComponentID(id);
        component.setButtonText(title);
        component.style(face, type);
        component.setBounds(bounds);
        component.onClick = std::move(action);
        addAndMakeVisible(component);
    }

    void paint(juce::Graphics& g) override {
        g.fillAll(paper);
        g.setColour(screen);
        g.fillRoundedRectangle(24.0f, 52.0f, 720.0f, 81.0f, 3.0f);
        g.setColour(rule);
        g.drawRect(10, 10, 748, 492);
        g.fillRect(11, 233, 746, 1);
        g.fillRect(434, 147, 1, 77);
    }

    void timerCallback(int id) override {
        if (id == Poll) refresh();
        if (id == Edit) flushEdit();
        // Cineol-X keeps Logic's remote AU view live with a minimal repaint.
        if (id == KeepAlive && hosted && viewport.isVisible() && viewport.getPeer() != nullptr)
            viewport.repaint(8, 8, 1, 1);
    }

    void changeZoom(int delta) {
        const int index = static_cast<int>(zoom) + delta;
        if (!juce::isPositiveAndBelow(index, static_cast<int>(zooms.size()))) return;
        zoom = static_cast<unsigned>(index);
        requestSize(sizeAtZoom(zoom));
    }

    void chooseRom() {
        const auto initial = unit.romSource();
        auto folder = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory);
        if (juce::File::isAbsolutePath(initial)) {
            const juce::File chosen{initial};
            folder = chosen.isDirectory() ? chosen : chosen.getParentDirectory();
        }
        chooser = std::make_unique<juce::FileChooser>("Choose the 480L V4.10 ROM ZIP or a folder of ROMs", folder, "*.zip");
        constexpr int options = juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles |
                                juce::FileBrowserComponent::canSelectDirectories;
        chooser->launchAsync(options, [safe = juce::Component::SafePointer<Panel>(this)](const juce::FileChooser& result) {
            if (safe == nullptr || result.getResults().isEmpty()) return;
            safe->unit.chooseRom(result.getResult().getFullPathName());
            safe->refresh();
        });
    }

    void showPrograms() {
        picker.show(*browse, current);
    }

    static constexpr std::array configurations{"Single", "Stereo Split", "Mono Split", "Cascade"};

    static juce::String outputLabel(lex480::Configuration mode, lex480::Monitor output) {
        if (output == lex480::Monitor::Mix) return "Main + Aux";
        if (mode == lex480::Configuration::Cascade)
            return juce::String::fromUTF8(output == lex480::Monitor::Aux ? "Aux · A" : "Main · A → B");
        return juce::String::fromUTF8(output == lex480::Monitor::Aux ? "Aux · B" : "Main · A");
    }

    void changeRouting(lex480::Routing route) {
        if (pending != larc::invalid) flushEdit();
        cancelEdit();
        picker.setVisible(false);
        unit.setRouting(route);
        refresh();
    }

    void selectMachine(unsigned index) {
        auto route = state.route;
        if (!lex480::dual(route.mode) || state.machine == index) return;
        route.focus = static_cast<std::uint8_t>(index);
        changeRouting(route);
    }

    void showConfigurations() {
        juce::PopupMenu menu;
        const auto currentMode = std::max(1u, static_cast<unsigned>(state.route.mode));
        for (unsigned i = 0; i < configurations.size(); ++i)
            menu.addItem(i + 1, configurations[i], true, currentMode == i + 1);
        menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(&cfg).withParentComponent(&viewport),
                           [safe = juce::Component::SafePointer<Panel>(this)](int result) {
            if (!safe || !result) return;
            auto route = safe->state.route;
            const auto mode = static_cast<lex480::Configuration>(result);
            if (route.mode == mode) return;
            route.mode = mode;
            route.focus = lex480::dual(mode) ? safe->state.machine : 0;
            if (mode == lex480::Configuration::Cascade ||
                (!lex480::split(mode) && route.monitor == lex480::Monitor::Mix))
                route.monitor = lex480::Monitor::Main;
            safe->changeRouting(route);
        });
    }

    void showMonitoring() {
        juce::PopupMenu menu;
        const unsigned count = lex480::split(state.route.mode) ? 3 : 2;
        for (unsigned i = 0; i < count; ++i)
            menu.addItem(i + 1, outputLabel(state.route.mode, static_cast<lex480::Monitor>(i)), true,
                         static_cast<unsigned>(state.route.monitor) == i);
        menu.showMenuAsync(juce::PopupMenu::Options{}.withTargetComponent(&monitor).withParentComponent(&viewport),
                           [safe = juce::Component::SafePointer<Panel>(this)](int result) {
            if (!safe || !result) return;
            auto route = safe->state.route;
            route.monitor = static_cast<lex480::Monitor>(result - 1);
            safe->changeRouting(route);
        });
    }

    void showBanks() {
        juce::PopupMenu menu;
        for (const auto& group : browserBanks)
            menu.addItem(static_cast<int>(group.number), juce::String::fromUTF8(group.title), true, browse == &group);
        const auto options = juce::PopupMenu::Options{}.withTargetComponent(&bank).withParentComponent(&viewport);
        menu.showMenuAsync(options, [safe = juce::Component::SafePointer<Panel>(this)](int result) {
            if (safe == nullptr || result == 0) return;
            const auto group = std::find_if(std::begin(browserBanks), std::end(browserBanks),
                                            [result](const auto& entry) { return entry.number == result; });
            if (group == std::end(browserBanks)) return;
            safe->browse = group;
            safe->refreshKeys();
        });
    }

    void refreshKeys() {
        const auto title = juce::String::fromUTF8(browse->title);
        bank.setButtonText("BANK " + title.upToFirstOccurrenceOf(" ", false, false) + juce::String::fromUTF8(" · ") +
                           title.fromFirstOccurrenceOf(" ", false, false));
        for (unsigned i = 0; i < keys.size(); ++i) {
            const auto digit = (i + 1) % 10;
            const auto found = std::find_if(browse->programs.begin(), browse->programs.end(),
                [digit](const auto& entry) { return entry.key == digit; });
            keys[i].setEnabled(found != browse->programs.end());
            keys[i].setToggleState(found != browse->programs.end() && current == &*found, dontSendNotification);
        }
    }

    void load(const BrowserProgram& entry) {
        cancelEdit();
        if (!unit.preset(entry.number))
            detail.setText("PROGRAM LOAD FAILED", dontSendNotification);
        else refresh();
    }

    void loadDigit(unsigned digit) {
        for (const auto& entry : browse->programs)
            if (entry.key == digit) { load(entry); return; }
    }

    bool sendWord(unsigned id, unsigned raw) {
        return unit.write(id, larc::auValue(id, raw), this);
    }

    void updateMix() {
        wet.showPercent(state.wetMix);
        drier.setEnabled(state.wetMix > 0);
        wetter.setEnabled(state.wetMix < larc::fullWet);
    }

    void setWetMix(unsigned percent) {
        if (percent != state.wetMix && unit.write(larc::globalMix, static_cast<float>(percent), this))
            state.wetMix = static_cast<std::uint8_t>(percent);
        updateMix();
    }

    juce::String parameterName(unsigned id) const {
        const auto& control = larc::controls[id];
        const auto names = lex480::faderNames(layout->algorithm);
        return juce::String::fromUTF8(control.index < names.size() && names[control.index]
                                      ? names[control.index] : control.name);
    }

    juce::String actionName() const {
        return layout->algorithm == 0x12 ? "Synchronize" : "Play Doppler";
    }

    void changePage(int delta) {
        if (!layout) return;
        cancelEdit();
        const auto count = static_cast<int>(layout->pages.size());
        page = (page + count + delta) % count;
        machinePages[state.machine] = page;
        configurePage();
        refresh();
    }

    void configurePage() {
        const auto& faders = layout->pages[page];
        focus = 0;
        detail.setText("", dontSendNotification);
        pageText.setText("PAGE " + juce::String(page + 1) + " / " + juce::String(layout->pages.size()), dontSendNotification);
        for (unsigned i = 0; i < faders.size(); ++i) {
            const auto id = faders[i].id;
            const bool available = id != larc::invalid;
            names[i].setVisible(available || faders[i].actionTitle);
            values[i].setVisible(available);
            sliders[i].setVisible(available);
            if (faders[i].actionTitle) {
                names[i].setButtonText(actionName());
                names[i].setTitle(actionName());
                names[i].setTooltip(actionName());
            }
            if (!available) continue;
            const auto& control = larc::controls[id];
            const auto name = parameterName(id);
            names[i].setButtonText(name);
            names[i].setTitle(name);
            names[i].setTooltip(name);
            names[i].setEnabled(true);
            sliders[i].setTitle(name);
            values[i].setTitle(name);
            const bool extra = control.factoryOnlyLabel && unit.extraPosition(id, control.last + 1);
            sliders[i].setRange(0, control.last + extra, 1);
        }
    }

    void selectControl(int index) {
        if (!layout) return;
        if (layout->pages[page][index].actionTitle) {
            if (pending != larc::invalid) flushEdit();
            lex480::EditorState snapshot{};
            if (!readState(snapshot) || !samePreset(snapshot)) return;
            unit.action();
        }
        focus = index;
        updateControls();
    }

    juce::String textFor(unsigned id, larc::DisplayContext context) const {
        char buffer[32];
        juce::String text = larc::label(id, state.words[id], context, buffer);
        if (text.endsWith(" SEC")) return text.dropLastCharacters(4).fromLastOccurrenceOf(" ", false, false) + " s";
        if (text.endsWith(" METERS")) return text.dropLastCharacters(7) + " m";
        if (text.endsWith(" KHZ")) return text.dropLastCharacters(4) + " kHz";
        if (text.endsWith(" MS")) return text.dropLastCharacters(3) + " ms";
        if (larc::controls[id].unit == larc::milliseconds && !text.containsChar(' ')) return text + " ms";
        return text;
    }

    bool readState(lex480::EditorState& snapshot) const {
        return unit.read(snapshot);
    }

    bool samePreset(const lex480::EditorState& snapshot) const {
        return snapshot.preset == state.preset && snapshot.token == state.token
            && snapshot.machine == state.machine && snapshot.route.mode == state.route.mode;
    }

    void present(const lex480::EditorState& snapshot) {
        const bool moved = !samePreset(snapshot);
        state = snapshot;
        updateMix();
        const auto mode = state.route.mode;
        const auto selectedOutput = mode == lex480::Configuration::Cascade && state.route.monitor == lex480::Monitor::Mix
            ? lex480::Monitor::Main : state.route.monitor;
        cfg.setButtonText(mode == lex480::Configuration::Cascade ? juce::String::fromUTF8("Cascade A → B") :
                          configurations[std::max(1u, static_cast<unsigned>(mode)) - 1]);
        for (unsigned i = 0; i < machines.size(); ++i) {
            machines[i].setToggleState(state.machine == i, dontSendNotification);
            machines[i].setEnabled(lex480::dual(mode) || state.machine == i);
        }
        monitor.setEnabled(lex480::dual(mode) && !state.separateAux);
        if (!lex480::dual(mode))
            monitor.setButtonText(juce::String::fromUTF8(state.machine == 0 ? "Main · A" : "Main · B"));
        else if (state.separateAux)
            monitor.setButtonText(outputLabel(mode, lex480::Monitor::Main) + "\n" + outputLabel(mode, lex480::Monitor::Aux));
        else
            monitor.setButtonText(outputLabel(mode, selectedOutput));
        monitor.setTitle(monitor.getButtonText());
        if (viewedPrograms[state.machine] != state.preset) {
            viewedPrograms[state.machine] = state.preset;
            machinePages[state.machine] = 0;
        }
        page = machinePages[state.machine];
        if (!current || current->number != snapshot.preset) {
            for (const auto& group : browserBanks) {
                const auto pick = std::find_if(group.programs.begin(), group.programs.end(),
                    [&snapshot](const auto& entry) { return entry.number == snapshot.preset; });
                if (pick == group.programs.end()) continue;
                current = &*pick;
                browse = &group;
                break;
            }
            if (!current) return;
            for (const auto& entry : browserLayouts)
                if (entry.algorithm == current->algorithm) { layout = &entry; break; }
            program.setButtonText(juce::String::fromUTF8(current->title) + juce::String::fromUTF8("  ▾"));
            refreshKeys();
        }
        if (!layout) return;
        if (moved || pageText.getText().isEmpty()) configurePage();
        updateControls();
    }

    void refresh() {
        lex480::EditorState snapshot{};
        if (!readState(snapshot)) return;
        if (drag >= 0) {
            if (samePreset(snapshot) && state.killDry == snapshot.killDry) {
                const auto id = layout->pages[page][drag].id;
                snapshot.words[id] = state.words[id];
            } else cancelEdit();
        }
        present(snapshot);
    }

    void updateControls() {
        if (!layout) return;
        const auto mix = mixID(*layout);
        const bool hasMix = layout->algorithm == 3 || mix != larc::invalid;
        const bool killed = hasMix && state.killDry != 0;
        kill.setEnabled(hasMix);
        kill.setToggleState(killed, dontSendNotification);
        larc::DisplayContext context{state.words[larc::dco], state.words[larc::master], state.words[45]};
#ifdef LEX480_EXTENDED_REVERBS
        context.randomSize = state.words[larc::randomSizeID];
        context.randomMode = state.words[larc::randomModeID];
        context.ambienceSize = state.words[larc::ambienceSizeID];
#endif
#ifdef LEX480_PITCH_FADERS
        if (layout->algorithm == 0x12) {
            for (unsigned i = 0; i < std::size(larc::pitchIDs); ++i)
                context.pitchWords[i] = state.words[larc::pitchIDs[i]];
            context.pitchSteps = state.pitchSteps;
        }
#endif
#ifdef LEX480_DOPPLER_FADERS
        if (layout->algorithm == 0x0b) {
            context.dopplerSpeed = state.words[larc::dopplerSpeedID];
            context.dopplerTime = state.words[larc::dopplerTimeID];
        }
#endif
#ifdef LEX480_MASTERING_LEVELS
        const auto levels = larc::masteringLevel(layout->algorithm);
        if (levels.coarse != larc::invalid) {
            context.masteringCoarse = state.words[levels.coarse];
            context.masteringFine = state.words[levels.fine];
        }
#endif
#ifdef LEX480_PARAMETRIC_EQ
        larc::populateEqContext(context, layout->algorithm, [&](unsigned id) { return state.words[id]; });
#endif
        const auto& faders = layout->pages[page];
        for (int i = 0; i < static_cast<int>(faders.size()); ++i) {
            const auto id = faders[i].id;
            if (faders[i].actionTitle) {
                names[i].setEnabled(state.romReady != 0);
                if (i == focus) detail.setText(actionName().toUpperCase(), dontSendNotification);
            }
            if (id == larc::invalid) continue;
            const bool isDry = layout->algorithm == 3 && (id == dryIDs[0] || id == dryIDs[1]);
            const bool overridden = killed && (id == mix || isDry);
            const auto& c = larc::controls[id];
            const auto raw = state.words[id];
            const auto word = overridden ? (isDry ? 0 : c.last) : (raw == c.factoryOnlyWord ? c.last + 1 : raw);
            sliders[i].setEnabled(!overridden);
            sliders[i].setValue(word, dontSendNotification);
            const auto value = id == mix ? juce::String(killed ? 100 : mixPercent(mix, raw)) + "% Wet" :
                               overridden ? juce::String("CHAN OFF") : textFor(id, context);
            values[i].setButtonText(value);
            if (i == focus) detail.setText(parameterName(id) + "  " + value, dontSendNotification);
        }
        using lex480::rom::Status;
        const auto romStatus = static_cast<Status>(state.romStatus);
        romInput.setButtonText(romStatus == Status::Loading ? "LOADING" : state.romReady ? "ROM 4.10" : "LOAD ROM");
        romInput.setEnabled(romStatus != Status::Loading);
        switch (romStatus) {
        case Status::Loading: detail.setText("CHECKING ROM 4.10", dontSendNotification); break;
        case Status::Missing: detail.setText("SELECT ORIGINAL 480L V4.10 ROM", dontSendNotification); break;
        case Status::Invalid: detail.setText("V4.10 ROM1 TO ROM4 REQUIRED", dontSendNotification); break;
        case Status::CacheError: detail.setText("480L PROGRAM CACHE UNAVAILABLE", dontSendNotification); break;
        case Status::SaveError: detail.setText("COULD NOT SAVE ROM LOCATION", dontSendNotification); break;
        case Status::Ready: break;
        }
    }

    void cancelEdit() {
        stopTimer(Edit);
        pending = larc::invalid;
        if (drag >= 0) discardedDrag = std::exchange(drag, -1);
    }

    void flushEdit() {
        stopTimer(Edit);
        const auto id = std::exchange(pending, larc::invalid);
        if (id == larc::invalid) { updateControls(); return; }
        lex480::EditorState snapshot{};
        if (!readState(snapshot)) { cancelEdit(); return; }
        if (!samePreset(snapshot)) cancelEdit();
        else {
            const auto raw = state.words[id];
            if (snapshot.words[id] == raw || sendWord(id, raw)) snapshot.words[id] = raw;
        }
        present(snapshot);
    }

    void changeFader(int i) {
        if (!layout || i == discardedDrag) { updateControls(); return; }
        focus = i;
        const auto id = layout->pages[page][i].id;
        if (id == larc::invalid) return;
        const auto& control = larc::controls[id];
        const auto step = static_cast<unsigned>(std::lround(sliders[i].getValue()));
        const auto raw = step > control.last ? control.factoryOnlyWord : step;
        if (state.words[id] != raw) {
            state.words[id] = static_cast<std::uint16_t>(raw);
            pending = id;
        }
        if (drag == i) {
            updateControls();
            if (pending != larc::invalid && !isTimerRunning(Edit)) startTimer(Edit, 16);
        } else flushEdit();
    }

    lex480::EditorBackend& unit;
    juce::Component& viewport;
    std::function<void(lex480::EditorSize)> requestSize;
    const BrowserBank* browse = &browserBanks[0];
    const BrowserProgram* current = nullptr;
    const BrowserLayout* layout = nullptr;
    lex480::EditorState state{};
    bool hosted = false;
    int page = 0, focus = 0, drag = -1, discardedDrag = -1;
    unsigned zoom = initialZoom, pending = larc::invalid;
    std::array<int, 2> machinePages{}, viewedPrograms{-1, -1};
    FaderLook faderLook;
    juce::Label heading, scaleText, mixText, detail, pageText;
    MixReadout wet;
    PanelButton smaller, bigger, romInput, drier, wetter, kill, program, bank, cfg, monitor, previous, next;
    std::array<PanelButton, 2> machines;
    std::array<PanelButton, 10> keys;
    std::array<PanelButton, 6> names, values;
    std::array<juce::Slider, 6> sliders;
    ProgramPicker picker;
    std::unique_ptr<juce::FileChooser> chooser;
};

class Editor final : public lex480::LarcEditor {
public:
    Editor(lex480::EditorBackend& unit, std::function<void(lex480::EditorSize)> resize) : panel(unit, *this, std::move(resize)) {
        setOpaque(true);
        setWantsKeyboardFocus(false);
        addAndMakeVisible(panel);
        const auto size = sizeAtZoom(initialZoom);
        setSize(static_cast<int>(size.width), static_cast<int>(size.height));
    }

    void watch(bool attached) override {
        panel.watch(attached);
    }

private:
    void paint(juce::Graphics& g) override { g.fillAll(paper); }

    void resized() override {
        const auto width = static_cast<float>(getWidth());
        const auto height = static_cast<float>(getHeight());
        if (width <= 0.0f || height <= 0.0f) return;
        const auto scale = std::min(width / panelWidth, height / panelHeight);
        panel.setTransform(juce::AffineTransform::scale(scale).translated(
            (width - panelWidth * scale) / 2.0f, (height - panelHeight * scale) / 2.0f));
        panel.displayScale(scale);
        repaint();
    }

    Panel panel;
};

} // namespace

namespace lex480 {
EditorSize initialEditorSize() { return sizeAtZoom(initialZoom); }
std::unique_ptr<LarcEditor> makeLarcEditor(EditorBackend& backend, std::function<void(EditorSize)> resize) {
    return std::make_unique<Editor>(backend, std::move(resize));
}
}
