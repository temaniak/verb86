#include "larc_editor.hpp"
#include "larc_retro_style.hpp"
#include "larc_retro_plot.hpp"
#include "larc_retro_wordmark.hpp"
#include "larc_fader_names.hpp"
#include "factory_availability.hpp"
#include <algorithm>
#include "larc_parameters.hpp"
#include "rom_v410.hpp"
#include <array>
#include <cstdlib>
#include <limits>
#include <numeric>
#include <vector>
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
struct PageFader {
    std::uint32_t id = larc::invalid;
    const char* shortName = "";
    const char* actionTitle = nullptr;
};
using LarcPage = std::array<PageFader, 6>;
struct BrowserLayout { unsigned algorithm; std::span<const LarcPage> pages; const char* name; };
#include "browser-banks.inc"
#include "factory-pages.inc"

using juce::dontSendNotification;
using juce::Justification;

constexpr int panelWidth = 552, panelHeight = 413;
constexpr std::array zooms{60, 75, 90, 100, 125};
constexpr unsigned initialZoom = 1;

struct DelayControl { unsigned delay, level, feedback, pan, input, returnTo; };
constexpr std::array<DelayControl, 4> delayControls{{
    {2, 38, 7, 36, 0, 0}, {6, 39, 8, 37, 1, 1},
    {9, 40, 11, larc::invalid, 0, 1}, {10, 41, 12, larc::invalid, 1, 0}
}};


using namespace retro;
using PanelButton = retro::Button;

juce::String bankLabel(const BrowserBank& bank) {
    return "B" + juce::String::fromUTF8(bank.title);
}

const juce::Rectangle<int> plotBounds{152, 73, 393, 156};
const juce::Rectangle<int> detailBounds{336, 44, 209, 26};
constexpr int faderLeft = 152, faderTop = 232, faderWidth = 63, faderHeight = 116, faderValueY = 380;
constexpr int pageRowY = 288, railControlWidth = 134, railBottom = 410;

lex480::EditorSize sizeAtZoom(unsigned index) {
    return {juce::roundToInt(panelWidth * zooms[index] / 100.0),
            juce::roundToInt(panelHeight * zooms[index] / 100.0)};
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

unsigned displayWord(unsigned id, unsigned raw) {
    const auto& control = larc::controls[id];
    if (raw == control.factoryOnlyWord) return raw;
    return static_cast<unsigned>(std::clamp<int>(static_cast<std::int16_t>(raw), 0, control.last));
}

int mixPercent(unsigned id, unsigned word) {
    const char* label = larc::controls[id].labels[displayWord(id, word)];
    return std::string_view(label) == "ALL EFFECTS" ? 100 : std::atoi(label);
}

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
        if (!isBeingEdited()) setText(juce::String(value) + "% WET", dontSendNotification);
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

class ProgramPicker final : public juce::Component {
public:
    ProgramPicker(retro::Look& look, std::function<void(const BrowserBank&)> preview,
                  std::function<void(const BrowserProgram&)> choose)
        : palette(look.colours), previewBank(std::move(preview)), chooseProgram(std::move(choose)) {
        setName("Banks and Programs");
        setWantsKeyboardFocus(true);
        for (auto* view : {&groupViewport, &programViewport}) {
            view->setLookAndFeel(&look);
            view->setScrollBarsShown(true, false);
            view->setScrollBarThickness(6);
            addAndMakeVisible(*view);
        }
        groupViewport.setViewedComponent(&groupList, false);
        programViewport.setViewedComponent(&programList, false);
        bankTab.setPalette(palette);
        algorithmTab.setPalette(palette);
        bankTab.setButtonText("BANK");
        algorithmTab.setButtonText("ALG");
        bankTab.setComponentID("lex480-picker-bank-mode");
        algorithmTab.setComponentID("lex480-picker-alg-mode");
        bankTab.onClick = [this] { switchMode(false); };
        algorithmTab.onClick = [this] { switchMode(true); };
        addAndMakeVisible(bankTab);
        addAndMakeVisible(algorithmTab);
        for (std::size_t i = 0; i < bankRows.size(); ++i) {
            auto& row = bankRows[i];
            row.setFace(Face::Row);
            row.setPalette(palette);
            row.setButtonText(bankLabel(browserBanks[i]));
            row.onClick = [this, i] {
                bank = &browserBanks[i];
                previewBank(*bank);
                if (bankOnly) setVisible(false);
                else refreshLists(false);
            };
            groupList.addChildComponent(row);
        }
        for (std::size_t i = 0; i < algorithmRows.size(); ++i) {
            auto& row = algorithmRows[i];
            row.setFace(Face::Row);
            row.setPalette(palette);
            row.setButtonText(juce::String::fromUTF8(browserLayouts[i].name).toUpperCase());
            row.onClick = [this, i] {
                algorithm = browserLayouts[i].algorithm;
                refreshLists(false);
            };
            groupList.addChildComponent(row);
        }
    }

    ~ProgramPicker() override {
        groupViewport.setLookAndFeel(nullptr);
        programViewport.setLookAndFeel(nullptr);
    }

    void show(const BrowserBank& initial, const BrowserProgram* sounding, bool banksOnly = false) {
        bank = &initial;
        current = sounding;
        if (sounding) algorithm = sounding->algorithm;
        bankOnly = banksOnly;
        bankTab.setVisible(!bankOnly);
        algorithmTab.setVisible(!bankOnly);
        programViewport.setVisible(!bankOnly);
        refreshLists(true);
        setVisible(true);
        toFront(true);
        if (isShowing()) grabKeyboardFocus();
    }

    std::function<void(bool, bool)> onVisibility;

private:
    juce::Rectangle<int> sheet() const { return bankOnly ? juce::Rectangle<int>{3, 73, 142, 175}
                                                        : juce::Rectangle<int>{152, 73, 362, 235}; }

    bool showsAlgorithms() const { return !bankOnly && byAlgorithm; }

    void visibilityChanged() override {
        if (onVisibility) onVisibility(isVisible(), bankOnly);
    }

    void paint(juce::Graphics& g) override {
        const auto bounds = sheet();
        if (!bankOnly) {
            g.setColour(palette.ink);
            g.fillRect(bounds.translated(gap, gap));
        }
        box(g, bounds, palette.panel, palette.rule);
        if (bankOnly) return;
        auto header = bounds.reduced(4).removeFromTop(cellHeight);
        header.removeFromLeft(152);
        box(g, header, palette.panel, palette.rule);
        g.setColour(palette.cyan);
        text(g, "PROGRAM", header.reduced(gap + 1, 0), Justification::centredLeft);
    }

    void resized() override { layoutLists(); }

    void mouseDown(const juce::MouseEvent& event) override {
        if (!sheet().contains(event.getPosition())) setVisible(false);
    }

    bool keyPressed(const juce::KeyPress& key) override {
        if (!key.isKeyCode(juce::KeyPress::escapeKey)) return false;
        setVisible(false);
        return true;
    }

    void switchMode(bool next) {
        if (byAlgorithm == next) return;
        byAlgorithm = next;
        refreshLists(true);
    }

    void refreshLists(bool resetGroupScroll) {
        const auto groupsByAlgorithm = showsAlgorithms();
        bankTab.setToggleState(!groupsByAlgorithm, dontSendNotification);
        algorithmTab.setToggleState(groupsByAlgorithm, dontSendNotification);
        for (std::size_t i = 0; i < bankRows.size(); ++i) {
            bankRows[i].setVisible(!groupsByAlgorithm);
            bankRows[i].setToggleState(bank == &browserBanks[i], dontSendNotification);
        }
        for (std::size_t i = 0; i < algorithmRows.size(); ++i) {
            algorithmRows[i].setVisible(groupsByAlgorithm);
            algorithmRows[i].setToggleState(browserLayouts[i].algorithm == algorithm, dontSendNotification);
        }

        matches.clear();
        if (!bankOnly) {
            if (groupsByAlgorithm) {
                for (const auto& group : browserBanks)
                    for (const auto& entry : group.programs)
                        if (entry.algorithm == algorithm) matches.push_back(&entry);
            } else if (bank) {
                for (const auto& entry : bank->programs) matches.push_back(&entry);
            }
        }
        while (programRows.size() < static_cast<int>(matches.size())) {
            const auto index = static_cast<std::size_t>(programRows.size());
            auto* row = programRows.add(new PanelButton);
            row->setFace(Face::Row);
            row->setPalette(palette);
            row->onClick = [this, index] {
                if (index >= matches.size()) return;
                setVisible(false);
                chooseProgram(*matches[index]);
            };
            programList.addChildComponent(row);
        }
        for (int i = 0; i < programRows.size(); ++i) {
            auto& row = *programRows[i];
            row.setVisible(i < static_cast<int>(matches.size()));
            if (!row.isVisible()) continue;
            const auto& entry = *matches[static_cast<std::size_t>(i)];
            row.setButtonText(juce::String::fromUTF8(entry.title));
            row.setToggleState(current == &entry, dontSendNotification);
        }
        layoutLists();
        if (resetGroupScroll) {
            if (groupsByAlgorithm) scrollToActive(groupViewport, algorithmRows);
            else scrollToActive(groupViewport, bankRows);
        }
        const auto active = std::find(matches.begin(), matches.end(), current);
        programViewport.setViewPosition(0, active == matches.end() ? 0
            : std::max(0, static_cast<int>(active - matches.begin() + 1) * rowStep - programViewport.getHeight()));
        repaint();
    }

    template<class Rows>
    static void scrollToActive(juce::Viewport& view, const Rows& rows) {
        const auto active = std::find_if(rows.begin(), rows.end(), [](const auto& row) { return row.getToggleState(); });
        const auto y = active == rows.end() ? 0
                     : std::max(0, static_cast<int>(active - rows.begin() + 1) * rowStep - view.getHeight());
        view.setViewPosition(0, y);
    }

    void layoutLists() {
        auto body = sheet().reduced(4);
        juce::Rectangle<int> header;
        if (!bankOnly) {
            header = body.removeFromTop(cellHeight);
            body.removeFromTop(gap);
        }
        auto categories = body.removeFromLeft(bankOnly ? body.getWidth() : 149);
        groupViewport.setBounds(categories);
        body.removeFromLeft(bankOnly ? 0 : gap);
        programViewport.setBounds(body);
        if (!bankOnly) {
            bankTab.setBounds(header.removeFromLeft(73));
            header.removeFromLeft(gap);
            algorithmTab.setBounds(header.removeFromLeft(73));
        }
        const auto groups = static_cast<int>(showsAlgorithms() ? algorithmRows.size() : bankRows.size());
        const auto groupWidth = categories.getWidth() - (groups * rowStep > categories.getHeight() ? 6 : 0);
        groupList.setSize(groupWidth, groups * rowStep);
        for (std::size_t i = 0; i < bankRows.size(); ++i)
            bankRows[i].setBounds(0, static_cast<int>(i) * rowStep, groupWidth, cellHeight);
        for (std::size_t i = 0; i < algorithmRows.size(); ++i)
            algorithmRows[i].setBounds(0, static_cast<int>(i) * rowStep, groupWidth, cellHeight);
        const auto programs = static_cast<int>(matches.size());
        const auto programWidth = body.getWidth() - (programs * rowStep > body.getHeight() ? 6 : 0);
        programList.setSize(programWidth, programs * rowStep);
        for (int i = 0; i < programs; ++i)
            programRows[i]->setBounds(0, i * rowStep, programWidth, cellHeight);
    }

    static constexpr int rowStep = cellHeight + gap;
    const Palette& palette;
    std::function<void(const BrowserBank&)> previewBank;
    std::function<void(const BrowserProgram&)> chooseProgram;
    const BrowserProgram* current = nullptr;
    const BrowserBank* bank = nullptr;
    unsigned algorithm = 2;
    bool byAlgorithm = false, bankOnly = false;
    juce::Component groupList, programList;
    juce::Viewport groupViewport, programViewport;
    PanelButton bankTab, algorithmTab;
    std::array<PanelButton, std::size(browserBanks)> bankRows;
    std::array<PanelButton, std::size(browserLayouts)> algorithmRows;
    juce::OwnedArray<PanelButton> programRows;
    std::vector<const BrowserProgram*> matches;
};

class CompactMenu final : public juce::Component {
public:
    struct Item {
        juce::String label;
        std::function<void()> action;
        bool selected = false;
        bool stayOpen = false;
        juce::String trailing;
    };

    explicit CompactMenu(Look& look) : p(look.colours) {
        setWantsKeyboardFocus(true);
        view.setLookAndFeel(&look);
        view.setScrollBarsShown(true, false);
        view.setScrollBarThickness(6);
        view.setViewedComponent(&rows, false);
        addAndMakeVisible(view);
    }

    ~CompactMenu() override { view.setLookAndFeel(nullptr); }

    static int heightFor(int count) { return count * (cellHeight + gap) - gap + 8; }

    void show(PanelButton& opener, juce::Rectangle<int> bounds, std::vector<Item> items,
              bool shadow = true, Face rowFace = Face::Row) {
        if (isVisible() && anchor == &opener) { dismiss(); return; }
        dismiss(false);
        anchor = &opener;
        anchor->setOpen(true);
        sheet = bounds;
        dropShadow = shadow;
        entries = std::move(items);
        view.setBounds(sheet.reduced(4));
        const int contentHeight = heightFor(static_cast<int>(entries.size())) - 8;
        const int width = view.getWidth() - (contentHeight > view.getHeight() ? 6 : 0);
        rows.setSize(width, contentHeight);
        while (buttons.size() < static_cast<int>(entries.size())) {
            const auto index = static_cast<std::size_t>(buttons.size());
            auto* row = buttons.add(new PanelButton);
            row->setPalette(p);
            row->onClick = [this, index] {
                if (index >= entries.size()) return;
                const auto action = entries[index].action;
                if (!action) return;
                if (!entries[index].stayOpen) dismiss();
                action();
            };
            rows.addChildComponent(row);
        }
        for (int i = 0; i < buttons.size(); ++i) {
            auto* row = buttons[i];
            row->setVisible(i < static_cast<int>(entries.size()));
            if (!row->isVisible()) continue;
            const auto& item = entries[static_cast<std::size_t>(i)];
            row->setFace(item.action ? rowFace : Face::Heading);
            row->setEnabled(static_cast<bool>(item.action));
            row->setButtonText(item.label);
            row->setTrailingText(item.trailing);
            row->setToggleState(item.selected, dontSendNotification);
            row->setBounds(0, i * (cellHeight + gap), width, cellHeight);
        }
        setName(opener.getTitle().isNotEmpty() ? opener.getTitle() : opener.getButtonText());
        view.setViewPosition(0, 0);
        setVisible(true);
        toFront(true);
        if (isShowing()) grabKeyboardFocus();
    }

    void setSelected(int index, bool selected) {
        if (auto* button = buttons[index]) button->setToggleState(selected, dontSendNotification);
    }

    void dismiss(bool returnFocus = true) {
        auto* opener = std::exchange(anchor, nullptr);
        if (!opener) return;
        opener->setOpen(false);
        setVisible(false);
        if (returnFocus && opener->isShowing()) opener->grabKeyboardFocus();
    }

private:
    void paint(juce::Graphics& g) override {
        if (dropShadow) {
            g.setColour(p.ink);
            g.fillRect(sheet.translated(gap, gap));
        }
        box(g, sheet, p.panel, p.rule);
    }
    void mouseDown(const juce::MouseEvent& e) override {
        if (!sheet.contains(e.getPosition())) dismiss();
    }
    bool keyPressed(const juce::KeyPress& key) override {
        if (key.isKeyCode(juce::KeyPress::escapeKey)) { dismiss(); return true; }
        return false;
    }

    const Palette& p;
    PanelButton* anchor = nullptr;
    juce::Rectangle<int> sheet;
    bool dropShadow = true;
    juce::Component rows;
    juce::Viewport view;
    juce::OwnedArray<PanelButton> buttons;
    std::vector<Item> entries;
};

class Panel final : public juce::Component, private juce::MultiTimer {
public:
    Panel(lex480::EditorBackend& au, juce::Component& host, std::function<void(lex480::EditorSize)> resize)
        : unit(au), viewport(host), requestSize(std::move(resize)), menu(skin),
          picker(skin, [this](const BrowserBank& group) { browse = &group; refreshKeys(); },
                 [this](const BrowserProgram& entry) { load(entry); }) {
        setName("verb86");
        setWantsKeyboardFocus(true);
        button(setup, "lex480-setup", "SETUP", {7, 7, 68, cellHeight}, Face::Menu, [this] { showSetup(); });
        label(scaleText, "lex480-scale", "75%", {184, 7, 38, cellHeight}, Justification::centred);
        label(mixText, "lex480-mix-label", "DRY / WET", {254, 7, 78, cellHeight}, Justification::centred);
        label(detail, "lex480-detail", "", detailBounds.reduced(4, 1));
        label(detailReadout, "lex480-detail-value", "", {}, Justification::centredRight, skin.colours.cyan);

        button(smaller, "lex480-scale-down", juce::String::fromUTF8("−"), {155, 7, 26, cellHeight}, Face::Step,
               [this] { changeZoom(-1); });
        button(bigger, "lex480-scale-up", "+", {225, 7, 26, cellHeight}, Face::Step, [this] { changeZoom(1); });
        smaller.setTitle("Zoom Out");
        bigger.setTitle("Zoom In");
        button(romInput, "lex480-rom", "LOAD ROM", {78, 7, 74, cellHeight}, Face::Menu, [this] { showRom(); });
        romInput.setTitle("Import Lexicon 480L V4.10 ROM");
        button(drier, "lex480-drier", juce::String::fromUTF8("−"), {335, 7, 26, cellHeight}, Face::Step, [this] {
            if (state.wetMix > 0) setWetMix(state.wetMix - 1);
        });
        drier.setTitle("Decrease Global Wet");
        label(wet, "lex480-wet-percent", "", {364, 7, 66, cellHeight}, Justification::centred);
        wet.setTitle("Global Dry/Wet");
        wet.setInterceptsMouseClicks(true, true);
        wet.setColour(juce::Label::backgroundWhenEditingColourId, skin.colours.teal);
        wet.setColour(juce::Label::textWhenEditingColourId, skin.colours.paper);
        wet.changed = [this](unsigned value) { setWetMix(value); };
        button(wetter, "lex480-wetter", "+", {433, 7, 26, cellHeight}, Face::Step, [this] {
            if (state.wetMix < larc::fullWet) setWetMix(state.wetMix + 1);
        });
        wetter.setTitle("Increase Global Wet");
        button(kill, "lex480-kill", "KILL DRY", {462, 7, 83, cellHeight}, Face::Key, [this] {
            unit.killDry(!state.killDry);
            refresh();
        });
        kill.setTitle("Global Dry/Wet Kill Dry");

        button(program, "lex480-program", "", {152, 44, 181, cellHeight}, Face::Program, [this] { showPrograms(); });
        program.setTitle("Bank and Program");
        button(bank, "lex480-bank", "", {7, 44, railControlWidth, cellHeight}, Face::Bank, [this] { showBanks(); });
        bank.setTitle("Bank");
        button(cfg, "lex480-cfg", "SINGLE", {7, 193, railControlWidth, cellHeight}, Face::Route, [this] { showConfigurations(); });
        cfg.setTitle("Configuration and Monitor");

        for (unsigned i = 0; i < machines.size(); ++i) {
            const auto name = i == 0 ? "A" : "B";
            button(machines[i], juce::String("lex480-mach-") + (i == 0 ? "a" : "b"), name,
                   {7 + static_cast<int>(i) * 69, 222, i == 0 ? 66 : 65, cellHeight}, Face::Key,
                   [this, i] { selectMachine(i); });
            machines[i].setTitle(juce::String("Edit Machine ") + name);
        }
        for (unsigned i = 0; i < pageKeys.size(); ++i) {
            const auto number = juce::String(i + 1);
            button(pageKeys[i], "lex480-page-" + number, "P" + number, {}, Face::Key,
                   [this, i] { selectPage(static_cast<int>(i)); });
            pageKeys[i].setTitle("Parameter Page " + number);
            pageKeys[i].setVisible(false);
        }
        for (int i = 0; i < static_cast<int>(keys.size()); ++i) {
            const auto digit = (i + 1) % 10;
            const auto start = pixel((railControlWidth + gap) * (i % 5) / 5.0);
            const auto end = pixel((railControlWidth + gap) * (i % 5 + 1) / 5.0);
            button(keys[i], "lex480-digit-" + juce::String(digit), juce::String(digit),
                   {7 + start, 104 + i / 5 * 29, end - start - gap, cellHeight}, Face::Key,
                   [this, digit] { loadDigit(static_cast<unsigned>(digit)); });
        }
        for (int i = 0; i < static_cast<int>(sliders.size()); ++i) {
            const auto x = faderLeft + i * (faderWidth + gap);
            const auto suffix = juce::String(i);
            button(names[i], "lex480-name-" + suffix, "", {x, faderTop, faderWidth, cellHeight}, Face::Parameter,
                   [this, i] { selectControl(i, false); });
            button(values[i], "lex480-value-" + suffix, "", {x, faderValueY, faderWidth, cellHeight}, Face::Parameter,
                   [this, i] { selectControl(i, true); });

            auto& slider = sliders[i];
            slider.setComponentID("lex480-fader-" + suffix);
            slider.setSliderStyle(juce::Slider::LinearVertical);
            slider.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
            slider.setLookAndFeel(&skin);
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
            slider.setBounds(x, faderTop + cellHeight + gap, faderWidth, faderHeight);
            addAndMakeVisible(slider);
        }
        picker.onVisibility = [this](bool visible, bool banksOnly) {
            bank.setOpen(visible && banksOnly);
            program.setOpen(visible && !banksOnly);
        };
        valueInput.setFont(font());
        valueInput.setJustification(Justification::centred);
        valueInput.setColour(juce::TextEditor::backgroundColourId, skin.colours.cyan);
        valueInput.setColour(juce::TextEditor::textColourId, skin.colours.ink);
        valueInput.setColour(juce::TextEditor::outlineColourId, skin.colours.paper);
        valueInput.setColour(juce::TextEditor::focusedOutlineColourId, skin.colours.paper);
        valueInput.onReturnKey = [this] { finishValueInput(true); };
        valueInput.onEscapeKey = [this] { finishValueInput(false); };
        valueInput.onFocusLost = [this] { finishValueInput(true); };
        addChildComponent(valueInput);
        setSize(panelWidth, panelHeight);
        menu.setBounds(getLocalBounds());
        addChildComponent(menu);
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
            menu.dismiss(false);
            cancelEdit();
        }
    }

    juce::Colour background() const { return skin.colours.ink; }

    void displayScale(float scale) {
        scaleText.setText(juce::String(std::lround(100.0f * scale)) + "%", dontSendNotification);
        smaller.setEnabled(zoom > 0);
        bigger.setEnabled(zoom + 1 < zooms.size());
    }

private:
    enum { Poll = 1, Edit, KeepAlive };

    void label(juce::Label& component, const char* id, const char* title,
               juce::Rectangle<int> bounds, Justification alignment = Justification::centredLeft,
               juce::Colour colour = colourPalette.paper) {
        component.setComponentID(id);
        component.setLookAndFeel(&skin);
        setupLabel(component, font(), colour, alignment);
        component.setText(title, dontSendNotification);
        component.setBounds(bounds);
        addAndMakeVisible(component);
    }

    void button(PanelButton& component, const juce::String& id, const juce::String& title,
                juce::Rectangle<int> bounds, Face face, std::function<void()> action) {
        component.setComponentID(id);
        component.setButtonText(title);
        component.setFace(face);
        component.setPalette(skin.colours);
        component.setBounds(bounds);
        component.onClick = std::move(action);
        addAndMakeVisible(component);
    }

    bool keyPressed(const juce::KeyPress& key) override {
        if (picker.isVisible() || menu.isVisible() || valueInput.isVisible()) return false;
        if (key.isKeyCode(juce::KeyPress::pageUpKey) || key.isKeyCode(juce::KeyPress::pageDownKey)) {
            if (layout && !layout->pages.empty()) {
                const auto count = static_cast<int>(layout->pages.size());
                selectPage((page + count + (key.isKeyCode(juce::KeyPress::pageUpKey) ? -1 : 1)) % count);
            }
            return true;
        }
        const auto digit = key.getTextCharacter();
        if (digit < '0' || digit > '9' || key.getModifiers().isAnyModifierKeyDown()) return false;
        loadDigit(static_cast<unsigned>(digit - '0'));
        return true;
    }

    void paint(juce::Graphics& g) override {
        const auto& p = skin.colours;
        g.fillAll(p.ink);
        box(g, {3, 3, 546, 34}, p.ink, p.rule);
        box(g, {3, 40, 142, 370}, p.rail, p.rule);
        box(g, {148, 40, 401, 370}, p.panel, p.rule);
        box(g, scaleText.getBounds(), p.panel, p.rule);
        box(g, mixText.getBounds(), p.panel, p.rule);
        box(g, wet.getBounds(), p.teal, p.rule);
        box(g, detailBounds, p.slate, p.rule);
        g.setColour(p.slate);
        g.fillRect(7, 76, railControlWidth, 1);
        g.fillRect(7, 165, railControlWidth, 1);
        g.setColour(p.steel);
        g.fillRect(7, 257, railControlWidth, 1);
        g.setColour(p.cyan);
        text(g, "PROGRAM", {10, 83, 128, 18}, Justification::centredLeft);
        text(g, "ROUTING", {10, 172, 128, 18}, Justification::centredLeft);
        text(g, "PARAMS", {10, 267, 128, 18}, Justification::centredLeft);
        paintWordmark(g, 14, 332, p, monochrome);
        paintPlot(g);
    }

    void line(juce::Graphics& g, int x, int y, int w, int h, juce::Colour colour) const {
        g.setColour(colour);
        g.fillRect(x, y, w, h);
    }

    static double gainOf(const juce::String& value) {
        const auto label = value.removeCharacters(" ");
        if (label.equalsIgnoreCase("FULLUP")) return 1.0;
        if (label.containsIgnoreCase("OFF") || !label.containsAnyOf("0123456789")) return 0.0;
        return std::pow(10.0, label.getDoubleValue() / 20.0);
    }

    void paintPlot(juce::Graphics& g) const {
        const auto& p = skin.colours;
        box(g, plotBounds, p.ink, p.rule);
        if (!layout) return;
        auto inner = plotBounds.reduced(1);
        auto legend = inner.removeFromTop(cellHeight);
        g.setColour(p.panel);
        g.fillRect(legend);
        line(g, legend.getX(), legend.getBottom() - 1, legend.getWidth(), 1, p.rule);
        const auto algorithm = layout->algorithm;
        const auto context = displayContext();
        if (algorithm == 3) {
            paintDelays(g, legend, inner, context);
        } else if (algorithm == 2 || algorithm == 6 || algorithm == 0x67 || algorithm == 0x68) {
            paintReverb(g, legend, inner, context, algorithm);
        } else {
            g.setColour(p.paper);
            text(g, "PARAMETER POSITIONS", legend, Justification::centred);
            plotGrid(g, inner, p);
            const auto baseline = inner.getBottom() - 8;
            line(g, inner.getX(), baseline, inner.getWidth(), 1, p.baseline);
            const auto width = inner.getWidth() / 6.0;
            const auto barWidth = pixel(width * .64);
            for (std::size_t i = 0; i < shownFaders.size(); ++i) {
                const auto id = shownFaders[i].id;
                if (id == larc::invalid) continue;
                const auto ratio = std::clamp(state.words[id] / static_cast<double>(std::max(1u, larc::controls[id].last)), 0.0, 1.0);
                const auto h = std::max(1.0, inner.getHeight() * .58 * ratio);
                line(g, inner.getX() + pixel((i + .5) * width - barWidth / 2.0), pixel(baseline - h),
                     barWidth, pixel(h), static_cast<int>(i) == focus ? p.lavender : p.mint);
            }
        }
    }

    void paintReverb(juce::Graphics& g, juce::Rectangle<int> legend, juce::Rectangle<int> area,
                     larc::DisplayContext context, unsigned algorithm) const {
        const auto& p = skin.colours;
        const bool random = algorithm == 0x67;
        const bool ambience = algorithm == 0x68;
        const auto earlyLabel = legend.removeFromLeft(pixel(.39 * legend.getWidth())).reduced(gap, 0);
        g.setColour(p.lavender);
        text(g, "EARLY REFLECTIONS", earlyLabel, Justification::centredLeft);
        g.setColour(p.mint);
        text(g, "REVERB TAIL", legend, Justification::centred);
        const auto axis = area.removeFromBottom(16);
        const auto baseline = area.getBottom() - 8;
        const auto normalized = [&](unsigned id) {
            return std::clamp(state.words[id] / static_cast<double>(std::max(1u, larc::controls[id].last)), 0.0, 1.0);
        };
        const auto room = normalized(ambience ? 72u : random ? 49u : 45u);
        const auto diffusion = normalized(ambience ? 74u : random ? 55u : 17u);
        const auto preDelay = textFor(ambience ? 78u : random ? 51u : 0u, context).getDoubleValue();
        const auto time = textFor(ambience ? 70u : random ? 46u : larc::rtMid, context);
        const bool continues = time.startsWithIgnoreCase("INF");
        const auto decay = continues ? 8000.0 : 1000.0 * std::max(.01, time.getDoubleValue());
        const auto shape = ambience ? 0u : static_cast<unsigned>(state.words[random ? 47u : 4u]);
        const auto spread = ambience ? 0.0 : textFor(random ? 48u : larc::spread, context).getDoubleValue();
        auto onset = reverbOnset(shape, spread);
        const auto decayEnd = preDelay + (ambience ? 50 * room : onset.back().first) + decay;
        const auto earlyMs = ambience ? 40 + 160 * room : 0;
        const auto peak = (65.0 + (room - .9) * 19.0) * (ambience ? normalized(71) : 1.0)
                        * area.getHeight() / 126.0;

        struct Echo { double time{}; int height{}; int x{}; };
        std::array<Echo, 6> echoes{};
        auto last = std::max(decayEnd, preDelay + earlyMs);
        if (!ambience && layout->pages.size() >= 4) {
            const unsigned count = algorithm == 6 ? 2 : random ? 4 : 6;
            for (unsigned i = 0; i < count; ++i) {
                const auto level = layout->pages[2][i].id;
                const auto delay = layout->pages[3][i].id;
                if (level == larc::invalid || delay == larc::invalid) continue;
                const auto gain = gainOf(textFor(level, context));
                if (gain <= 0) continue;
                echoes[i].time = textFor(delay, context).getDoubleValue();
                echoes[i].height = std::max(1, pixel(.72 * area.getHeight() * std::sqrt(gain)));
                last = std::max(last, echoes[i].time);
            }
        }
        const retro::TimeScale scale(last, 1000);
        const auto xAt = [&](double ms) { return scale.xAt(ms, area.getWidth()); };
        const auto start = xAt(preDelay);
        for (auto& [ms, level] : onset) ms = xAt(preDelay + ms);

        plotGrid(g, area, p);
        {
            juce::Graphics::ScopedSaveState clip(g);
            g.reduceClipRegion(area);
            paintTail(g, area, onset, continues ? area.getWidth() : xAt(decayEnd) + 1, peak, diffusion, continues, p.mint);
            if (ambience) {
                const auto length = xAt(preDelay + earlyMs) - start;
                const auto earlyPeak = (32 + 22 * diffusion) * area.getHeight() / 126.0;
                for (int x = 0; x < length && start + x < area.getWidth(); x += 4) {
                    const auto t = 1.0 - x / static_cast<double>(length);
                    const auto h = pixel(earlyPeak * t * t);
                    if (h > 0) line(g, area.getX() + start + x, baseline - h, std::min(4, length - x), h, p.lavender);
                }
            } else {
                for (auto& echo : echoes) echo.x = xAt(echo.time);
                for (std::size_t i = 0; i < echoes.size(); ++i) {
                    const auto echo = echoes[i];
                    if (echo.height <= 0) continue;
                    int count = 0, earlier = 0;
                    for (std::size_t j = 0; j < echoes.size(); ++j) {
                        if (echoes[j].height <= 0 || echoes[j].x != echo.x) continue;
                        ++count;
                        earlier += j < i;
                    }
                    const int w = count == 1 ? 3 : 2;
                    line(g, area.getX() + echo.x + earlier * (w + 1), baseline - echo.height, w, echo.height, p.lavender);
                }
            }
        }
        drawTimeAxis(g, axis, scale, p);
    }

    void paintDelays(juce::Graphics& g, juce::Rectangle<int> legend, juce::Rectangle<int> area,
                     larc::DisplayContext context) const {
        const auto& p = skin.colours;
        struct Tap { double time, gain, amount, pan; };
        std::array<Tap, 4> taps{};
        double duration = 12.0;
        const auto columnWidth = legend.getWidth() / 4.0;
        for (std::size_t i = 0; i < taps.size(); ++i) {
            const auto& c = delayControls[i];
            const auto panLabel = c.pan == larc::invalid ? juce::String{} : textFor(c.pan, context);
            const auto pan = c.pan == larc::invalid ? static_cast<double>(c.input) : panLabel.equalsIgnoreCase("LEFT") ? 0.0
                : panLabel.equalsIgnoreCase("RIGHT") ? 1.0 : std::clamp(panLabel.getDoubleValue() / 100.0, 0.0, 1.0);
            const auto gain = gainOf(textFor(c.level, context));
            const auto feedback = textFor(c.feedback, context).removeCharacters(" ").getDoubleValue();
            const auto scaled = std::min(16363u, state.words[c.delay] * (state.words[44] + 50u) / 100u);
            const auto delay = (scaled * 832u / 100u) / 100.0 + state.words[42 + c.input] / 48.0;
            taps[i] = {delay, gain, feedback / 100.0, pan};
            duration = std::max(duration, delay);
            const auto x = legend.getX() + pixel(i * columnWidth);
            if (i > 0) line(g, x, legend.getY(), 1, legend.getHeight(), p.slate);
            const auto amount = pixel(feedback);
            auto caption = "DL" + juce::String(i + 1) + " ";
            if (amount > 0) caption += "+";
            if (amount < 0) caption += juce::String::fromUTF8("−");
            g.setColour(p.taps[i]);
            text(g, caption + juce::String(std::abs(amount)) + "%", {x, legend.getY(), pixel((i + 1) * columnWidth) - pixel(i * columnWidth), cellHeight},
                 Justification::centred);
        }

        struct Pulse { unsigned channel, source; double time, gain; };
        struct Hit { double time{}, gain{}, feedbackGain{}, position{}; };
        constexpr unsigned noSource = 4;
        std::array<Pulse, 64> pulses{}, returned{};
        pulses[0] = {0, noSource, 0, 1};
        pulses[1] = {1, noSource, 0, 1};
        std::array<std::array<std::array<Hit, 2>, 4>, 5> hits{};
        std::size_t pulseCount = 2;
        for (std::size_t pass = 0; pass < hits.size() && pulseCount; ++pass) {
            std::size_t returnedCount = 0;
            for (std::size_t i = 0; i < pulseCount; ++i) {
                const auto& pulse = pulses[i];
                for (unsigned t = 0; t < taps.size(); ++t) {
                    const auto& c = delayControls[t];
                    if (pulse.channel != c.input) continue;
                    const auto& tap = taps[t];
                    const auto time = pulse.time + tap.time;
                    const auto source = pulse.source == noSource ? t : pulse.source;
                    const auto gain = std::abs(pulse.gain) * tap.gain;
                    auto& hit = hits[pass][source][c.input];
                    if ((gain > hit.gain || (gain == hit.gain && time < hit.time)) && (pass == 0 || gain >= .035))
                        hit = {time, gain, std::abs(pulse.gain), pass == 0 ? tap.pan : static_cast<double>(pulse.channel)};
                    const auto feedback = pulse.gain * tap.amount;
                    if (pass + 1 < hits.size() && tap.time > 0 && std::abs(feedback) >= .035 && returnedCount < returned.size())
                        returned[returnedCount++] = {c.returnTo, source, time, feedback};
                }
            }
            pulses = returned;
            pulseCount = returnedCount;
        }
        for (const auto& pass : hits)
            for (const auto& tap : pass)
                for (const auto& hit : tap)
                    if (hit.gain > 0) duration = std::max(duration, hit.time);
        constexpr int panTop = 11, timeStart = 27, timeEnd = 9;
        const retro::TimeScale scale(duration, 12);
        const auto axis = area.removeFromBottom(16);
        plotGrid(g, area, p);
        const auto center = area.getHeight() / 2;
        const auto centerY = area.getY() + center;
        line(g, area.getX() + timeStart, centerY, area.getWidth() - timeStart - timeEnd, 1, p.steel);

        juce::Graphics::ScopedSaveState save(g);
        for (int pass = static_cast<int>(hits.size()) - 1; pass >= 0; --pass) {
            for (std::size_t i = 0; i < taps.size(); ++i) {
                for (const auto& hit : hits[static_cast<std::size_t>(pass)][i]) {
                    if (hit.gain <= 0) continue;
                    const auto x = area.getX() + scale.xAt(hit.time, area.getWidth(), timeStart, timeEnd);
                    const auto gain = std::clamp(pass == 0 ? hit.gain : hit.feedbackGain, 0.0, 1.0);
                    const auto repeatHeight = std::max(1, pixel((center - panTop) * gain));
                    const auto panBottom = area.getHeight() - 1 - panTop;
                    const auto y = pass == 0 ? pixel(panBottom - (panBottom - panTop) * hit.position)
                        : center + (hit.position == 0 ? repeatHeight : -repeatHeight);
                    const auto w = pixel(pass == 0 ? 7 + 6 * std::sqrt(gain) : 2 + 4 * std::sqrt(gain));
                    line(g, pixel(x - w / 2.0), area.getY() + (y == center ? center - 5 : std::min(y, center)),
                         w, y == center ? 10 : std::abs(y - center) + 1, p.taps[i]);
                }
            }
        }
        for (const auto& [label, y] : {std::pair{"R", panTop}, std::pair{"C", center},
                                      std::pair{"L", area.getHeight() - panTop - 1}}) {
            g.setColour(y == center ? p.paper : p.rule);
            text(g, label, {area.getX() + 6, area.getY() + y - 6, 8, lineHeight}, Justification::centredLeft);
        }
        drawTimeAxis(g, axis, scale, p, timeStart, timeEnd);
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
        menu.dismiss(false);
        picker.show(*browse, current);
    }

    void showSetup() {
        picker.setVisible(false);
        menu.show(setup, {setup.getX(), setup.getBottom() + gap, 86, CompactMenu::heightFor(1)},
            {{"MONOCHROME", [this] { changePalette(); }, monochrome, true}});
    }

    void changePalette() {
        monochrome = !monochrome;
        skin.colours = monochrome ? monoPalette : colourPalette;
        const auto& p = skin.colours;
        for (auto* label : {&scaleText, &mixText, &detail, static_cast<juce::Label*>(&wet)})
            label->setColour(juce::Label::textColourId, p.paper);
        detailReadout.setColour(juce::Label::textColourId, p.cyan);
        wet.setColour(juce::Label::backgroundWhenEditingColourId, p.teal);
        wet.setColour(juce::Label::textWhenEditingColourId, p.paper);
        valueInput.setColour(juce::TextEditor::backgroundColourId, p.cyan);
        valueInput.setColour(juce::TextEditor::textColourId, p.ink);
        valueInput.setColour(juce::TextEditor::outlineColourId, p.paper);
        valueInput.setColour(juce::TextEditor::focusedOutlineColourId, p.paper);
        for (std::size_t i = 0; i < shownFaders.size(); ++i) {
            const auto colour = faderColour(shownFaders[i].id);
            names[i].setTint(colour);
            values[i].setTint(colour);
            sliders[i].setColour(juce::Slider::thumbColourId, colour);
        }
        menu.setSelected(0, monochrome);
        viewport.repaint();
        repaint();
    }

    void showRom() {
        if (!state.romReady) { chooseRom(); return; }
        picker.setVisible(false);
        menu.show(romInput, {romInput.getX(), romInput.getBottom() + gap, 164, CompactMenu::heightFor(3)},
            {{"ROM 4.10", {}},
             {juce::String(static_cast<int>(std::accumulate(std::begin(browserBanks), std::end(browserBanks), std::size_t{},
                 [](std::size_t count, const BrowserBank& bank) { return count + bank.programs.size(); }))) + " FACTORY PROGRAMS", {}},
             {"LOAD ROM", [this] { chooseRom(); }}});
    }


    static constexpr std::array configurations{"SINGLE", "STEREO SPLIT", "MONO SPLIT", "CASCADE A > B", "CASCADE A < B"};

    static juce::String outputLabel(lex480::Configuration mode, lex480::Monitor output) {
        if (output == lex480::Monitor::Mix) return "MAIN + AUX";
        if (mode == lex480::Configuration::CascadeReverse)
            return juce::String::fromUTF8(output == lex480::Monitor::Aux ? "AUX · B" : "MAIN · A < B");
        if (mode == lex480::Configuration::Cascade)
            return juce::String::fromUTF8(output == lex480::Monitor::Aux ? "AUX · A" : "MAIN · A > B");
        return juce::String::fromUTF8(output == lex480::Monitor::Aux ? "AUX · B" : "MAIN · A");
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
        picker.setVisible(false);
        std::vector<CompactMenu::Item> rows;
        const auto currentMode = std::max(1u, static_cast<unsigned>(state.route.mode));
        for (unsigned i = 0; i < configurations.size(); ++i) {
            rows.push_back({configurations[i], [this, i] {
                auto route = state.route;
                const auto mode = static_cast<lex480::Configuration>(i + 1);
                if (route.mode == mode) return;
                route.mode = mode;
                route.focus = lex480::dual(mode) ? state.machine : 0;
                if (lex480::cascaded(mode) ||
                    (!lex480::split(mode) && route.monitor == lex480::Monitor::Mix))
                    route.monitor = lex480::Monitor::Main;
                changeRouting(route);
            }, currentMode == i + 1});
        }
        if (lex480::dual(state.route.mode) && !state.separateAux) {
            rows.push_back({"MONITOR", {}});
            const auto count = lex480::split(state.route.mode) ? 3u : 2u;
            for (unsigned i = 0; i < count; ++i) {
                const auto output = static_cast<lex480::Monitor>(i);
                rows.push_back({outputLabel(state.route.mode, output), [this, output] {
                    auto route = state.route;
                    if (!lex480::dual(route.mode) || state.separateAux) return;
                    route.monitor = output;
                    changeRouting(route);
                }, state.route.monitor == output});
            }
        }
        const int y = cfg.getBottom() + gap;
        menu.show(cfg, {cfg.getX(), y, cfg.getWidth(), railBottom - y}, std::move(rows), false);
    }

    void showBanks() {
        menu.dismiss(false);
        picker.show(*browse, current, true);
    }

    void refreshKeys() {
        bank.setButtonText(bankLabel(*browse));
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
            showDetail("PROGRAM LOAD FAILED");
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
        return layout->algorithm == 0x12 ? "Play Sync" : "Play Doppler";
    }

    void selectPage(int next) {
        if (!layout || next == page || !juce::isPositiveAndBelow(next, static_cast<int>(layout->pages.size()))) return;
        cancelEdit();
        page = next;
        machinePages[state.machine] = page;
        configurePage();
        refresh();
    }

    bool groupedMode(unsigned id) const { return id == 56 && layout && layout->algorithm == 0x67; }

    unsigned choiceCount(unsigned id) const {
        if (groupedMode(id)) return 2;
        const auto& c = larc::controls[id];
        const auto count = c.last + 1 + (c.factoryOnlyLabel && unit.extraPosition(id, c.last + 1));
        return count >= 2 && count <= 4 ? count : 0;
    }

    unsigned choiceWord(unsigned id, unsigned index) const {
        const auto& c = larc::controls[id];
        if (groupedMode(id)) return state.words[id] % 10 + index * 10;
        return index > c.last ? c.factoryOnlyWord : index;
    }

    unsigned selectedChoice(unsigned id) const {
        const auto raw = state.words[id];
        const auto& c = larc::controls[id];
        return groupedMode(id) ? raw / 10u : raw == c.factoryOnlyWord ? c.last + 1 : raw;
    }

    juce::String choiceLabel(unsigned id, unsigned index, bool compact = false) const {
        switch (id) {
        case 56: if (groupedMode(id)) return index ? (compact ? "FX" : "EFFECTS") : (compact ? "REV" : "REVERB"); break;
        case 159: case 197: case 201: case 221: case 222: case 242: return index ? "ON" : "OFF";
        case 179: return index ? (compact ? "POS" : "POSITIVE (1)") : (compact ? "NORM" : "NORMAL (0)");
        case 186: return index ? "MONO" : compact ? "STER" : "STEREO";
        case 203: return index ? "ZOOM" : compact ? "NORM" : "NORMAL";
        case 223: case 240: {
            constexpr std::array labels{"NORM", "FLIP", "SWAP", "FLIP + SWAP"};
            constexpr std::array shortLabels{"NORM", "FLIP", "SWAP", "F+S"};
            return compact ? shortLabels[index] : labels[index];
        }
        case 226: {
            constexpr std::array labels{"RESET", "HOLD/MANUAL", "AUTO NULL"};
            constexpr std::array shortLabels{"RESET", "HOLD", "AUTO"};
            return compact ? shortLabels[index] : labels[index];
        }
        }
        return textFor(id, displayContext(), choiceWord(id, index));
    }

    juce::String caption(const PageFader& item) const {
        switch (item.id) {
        case 0: return "PRE-DELAY";
        case 3: return "RT MID";
        case 4: return "SHAPE";
        case 5: return "SPREAD";
        case 13: return "HF CUTOFF";
        case 45: return "SIZE";
        case 56: if (groupedMode(item.id)) return "REV MODE"; break;
        case 159: return "DIFF";
        case 179: return "REFL SIGNS";
        case 186: return "CH MODE";
        case 197: return "MIRROR L";
        case 201: return "MIRROR R";
        case 203: return "PLAY TYPE";
        case 221: return "11 US DLY";
        case 222: return "DE-EMP";
        case 223: case 240: return "FLIP SWAP";
        case 226: return "DC CUT";
        case 242: return "NOISE SHAPE";
        }
        return *item.shortName ? juce::String::fromUTF8(item.shortName) : parameterName(item.id).toUpperCase();
    }

    juce::Colour faderColour(unsigned id) const {
        if (layout && layout->algorithm == 3) {
            for (std::size_t i = 0; i < delayControls.size(); ++i) {
                const auto& tap = delayControls[i];
                if (id == tap.delay || id == tap.level || id == tap.feedback || id == tap.pan) return skin.colours.taps[i];
            }
        }
        return skin.colours.cyan;
    }

    void configurePage() {
        shownFaders.fill(PageFader{});
        const auto& faders = layout->pages[page];
        std::copy_if(faders.begin(), faders.end(), shownFaders.begin(),
                     [](const auto& entry) { return entry.actionTitle || entry.id != larc::invalid; });
        configured = true;
        focus = 0;
        showDetail("");
        const auto count = std::min(static_cast<int>(pageKeys.size()), static_cast<int>(layout->pages.size()));
        for (int i = 0; i < static_cast<int>(pageKeys.size()); ++i) {
            auto& key = pageKeys[i];
            key.setVisible(i < count);
            if (i >= count) continue;
            const auto span = railControlWidth + gap;
            const auto x = pixel(span * i / static_cast<double>(count));
            key.setBounds(7 + x, pageRowY, pixel(span * (i + 1) / static_cast<double>(count)) - x - gap, cellHeight);
            key.setToggleState(i == page, dontSendNotification);
        }
        for (std::size_t i = 0; i < shownFaders.size(); ++i) {
            const auto& entry = shownFaders[i];
            const auto id = entry.id;
            const bool available = id != larc::invalid;
            names[i].setVisible(available || entry.actionTitle);
            values[i].setVisible(available);
            if (entry.actionTitle) {
                names[i].setButtonText(layout->algorithm == 0x12 ? "SNC" : "PLAY");
                names[i].setTitle(actionName());
                names[i].setTooltip(actionName());
                names[i].setTint(skin.colours.cyan);
            }
            const auto count = available ? choiceCount(id) : 0;
            sliders[i].setVisible(available && count == 0);
            values[i].setFace(count ? Face::Choice : Face::Parameter);
            values[i].setOpen(false);
            if (!available) continue;
            const auto& control = larc::controls[id];
            const auto name = parameterName(id);
            const auto colour = faderColour(id);
            names[i].setButtonText(caption(entry));
            names[i].setTitle(name);
            names[i].setTooltip(name);
            names[i].setEnabled(true);
            names[i].setTint(colour);
            values[i].setTint(colour);
            values[i].setBounds(faderLeft + static_cast<int>(i) * (faderWidth + gap),
                                count ? faderTop + cellHeight + gap : faderValueY, faderWidth, cellHeight);
            values[i].setTitle(name);
            sliders[i].setTitle(name);
            sliders[i].setColour(juce::Slider::thumbColourId, colour);
            const bool extra = control.factoryOnlyLabel && unit.extraPosition(id, control.last + 1);
            sliders[i].setRange(0, control.last + extra, 1);
        }
    }

    void selectControl(int index, bool readout) {
        if (!layout) return;
        const auto& entry = shownFaders[index];
        if (entry.actionTitle && !readout) {
            if (pending != larc::invalid) flushEdit();
            lex480::EditorState snapshot{};
            if (!readState(snapshot) || !samePreset(snapshot)) return;
            unit.action();
        }
        focus = index;
        updateControls();
        if (entry.id == larc::invalid || !values[index].isEnabled()) return;
        if (choiceCount(entry.id)) showChoices(index, readout);
        else if (readout) startValueInput(index);
    }

    void showChoices(int index, bool) {
        const auto id = shownFaders[index].id;
        const auto count = choiceCount(id);
        const auto currentChoice = selectedChoice(id);
        const auto opened = state;
        std::vector<CompactMenu::Item> rows{{parameterName(id).toUpperCase(), {}}};
        for (unsigned i = 0; i < count; ++i) {
            constexpr std::array channels{"+L, +R", "+L, −R", "+R, +L", "−R, +L"};
            const auto trailing = (id == 223 || id == 240) && i < channels.size()
                ? juce::String::fromUTF8(channels[i]) : juce::String{};
            rows.push_back({choiceLabel(id, i), [this, opened, id, index, i] {
                lex480::EditorState snapshot{};
                if (shownFaders[index].id != id || !readState(snapshot) || !samePreset(opened) || !samePreset(snapshot)) return;
                state.words[id] = static_cast<std::uint16_t>(choiceWord(id, i));
                pending = id;
                flushEdit();
            }, i == currentChoice, false, trailing});
        }
        constexpr int width = 184;
        const auto height = CompactMenu::heightFor(static_cast<int>(rows.size()));
        auto& value = values[index];
        const auto x = index >= 3 ? value.getRight() - width : value.getX();
        const auto below = value.getBottom() + gap;
        const auto y = below + height > getHeight() ? names[index].getY() - height - gap : below;
        menu.show(value, {x, y, width, height}, std::move(rows), true, Face::Option);
    }

    void startValueInput(int index) {
        const auto id = shownFaders[index].id;
        if (id == larc::invalid) return;
        editing = id;
        valueInput.setTitle(parameterName(id));
        valueInput.setText(values[index].getButtonText(), false);
        valueInput.setBounds(values[index].getBounds());
        valueInput.setVisible(true);
        valueInput.toFront(true);
        if (valueInput.isShowing()) {
            valueInput.grabKeyboardFocus();
            valueInput.selectAll();
        }
    }

    void finishValueInput(bool commit) {
        const auto id = std::exchange(editing, larc::invalid);
        if (id == larc::invalid) return;
        const auto input = valueInput.getText().trim().toUpperCase();
        valueInput.setVisible(false);
        if (!commit || input.isEmpty()) return;
        lex480::EditorState snapshot{};
        if (!readState(snapshot) || !samePreset(snapshot)) return;
        const auto& c = larc::controls[id];
        auto raw = larc::wordFromLabel(id, input.toRawUTF8(), displayWord(id, snapshot.words[id]), displayContext());
        if (raw == larc::invalid && c.unit == larc::milliseconds && larc::parseMilliseconds(input.toRawUTF8()) != larc::invalid
            && c.scale != larc::Scale::Index && c.scale != larc::Scale::Delay)
            raw = larc::parameterWord(id, input.getFloatValue());
        if (raw == larc::invalid) {
            showDetail("VALUE OUT OF RANGE");
            return;
        }
        if (raw != snapshot.words[id]) {
            state.words[id] = static_cast<std::uint16_t>(raw);
            pending = id;
            flushEdit();
        }
    }

    juce::String textFor(unsigned id, larc::DisplayContext context, unsigned raw = larc::invalid) const {
        char buffer[32];
        const auto word = displayWord(id, raw == larc::invalid ? state.words[id] : raw);
        juce::String text = larc::label(id, word, context, buffer);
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
        const auto selectedOutput = lex480::cascaded(mode) && state.route.monitor == lex480::Monitor::Mix
            ? lex480::Monitor::Main : state.route.monitor;
        cfg.setButtonText(configurations[std::max(1u, static_cast<unsigned>(mode)) - 1]);
        for (unsigned i = 0; i < machines.size(); ++i) {
            machines[i].setToggleState(state.machine == i, dontSendNotification);
            machines[i].setEnabled(lex480::dual(mode) || state.machine == i);
        }
        cfg.setTooltip(state.separateAux ? outputLabel(mode, lex480::Monitor::Main) + " / " + outputLabel(mode, lex480::Monitor::Aux)
                                         : outputLabel(mode, selectedOutput));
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
            program.setButtonText(juce::String::fromUTF8(current->title));
            program.setTooltip(program.getButtonText());
            refreshKeys();
        }
        if (!layout) return;
        if (moved || !configured) configurePage();
        updateControls();
    }

    void refresh() {
        lex480::EditorState snapshot{};
        if (!readState(snapshot)) return;
        if (drag >= 0) {
            if (samePreset(snapshot)) {
                const auto id = shownFaders[drag].id;
                snapshot.words[id] = state.words[id];
            } else cancelEdit();
        }
        present(snapshot);
    }

    larc::DisplayContext displayContext() const {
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
        return context;
    }

    void showDetail(const juce::String& name, const juce::String& value = {}) {
        auto available = detailBounds.reduced(gap + 1, 1);
        const auto valueWidth = std::min(7 * value.length(), pixel(.52 * available.getWidth()));
        detailReadout.setBounds(available.removeFromRight(valueWidth));
        if (valueWidth > 0) available.removeFromRight(gap);
        detail.setBounds(available);
        detail.setText(name, dontSendNotification);
        detailReadout.setText(value, dontSendNotification);
    }

    void updateControls() {
        if (!layout) return;
        const auto mix = mixID(*layout);
        kill.setToggleState(state.killDry != 0, dontSendNotification);
        const auto context = displayContext();
        const auto& faders = shownFaders;
        for (int i = 0; i < static_cast<int>(faders.size()); ++i) {
            const auto id = faders[i].id;
            if (faders[i].actionTitle) {
                names[i].setEnabled(state.romReady != 0);
                if (i == focus) showDetail(actionName().toUpperCase());
            }
            if (id == larc::invalid) continue;
            const auto& c = larc::controls[id];
            const auto raw = state.words[id];
            const auto word = raw == c.factoryOnlyWord ? c.last + 1 : raw;
            const auto count = choiceCount(id);
            sliders[i].setValue(word, dontSendNotification);
            const auto selected = selectedChoice(id);
            const auto value = id == mix ? juce::String(mixPercent(mix, raw)) + "% WET" :
                               count && selected < count ? choiceLabel(id, selected, true) : textFor(id, context);
            values[i].setButtonText(value);
            if (i == focus) {
                const auto fullValue = count && selected < count ? choiceLabel(id, selected) : value;
                showDetail(parameterName(id), fullValue);
            }
        }
        if (layout->algorithm != plotAlgorithm || state.words != plotWords || page != plotPage || focus != plotFocus) {
            plotAlgorithm = layout->algorithm;
            plotWords = state.words;
            plotPage = page;
            plotFocus = focus;
            repaint(plotBounds);
        }
        using lex480::rom::Status;
        const auto romStatus = static_cast<Status>(state.romStatus);
        romInput.setButtonText(romStatus == Status::Loading ? "LOADING" : state.romReady ? "ROM 4.10" : "LOAD ROM");
        romInput.setEnabled(romStatus != Status::Loading);
        switch (romStatus) {
        case Status::Loading: showDetail("CHECKING ROM 4.10"); break;
        case Status::Missing: showDetail("SELECT ORIGINAL 480L V4.10 ROM"); break;
        case Status::Invalid: showDetail("V4.10 ROM1 TO ROM4 REQUIRED"); break;
        case Status::CacheError: showDetail("480L PROGRAM CACHE UNAVAILABLE"); break;
        case Status::SaveError: showDetail("COULD NOT SAVE ROM LOCATION"); break;
        case Status::Ready: break;
        }
    }

    void cancelEdit() {
        stopTimer(Edit);
        pending = larc::invalid;
        editing = larc::invalid;
        valueInput.setVisible(false);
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
        const auto id = shownFaders[i].id;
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
    bool hosted = false, configured = false, monochrome = false;
    int page = 0, focus = 0, drag = -1, discardedDrag = -1;
    unsigned zoom = initialZoom, pending = larc::invalid, editing = larc::invalid, plotAlgorithm = larc::invalid;
    int plotPage = -1, plotFocus = -1;
    decltype(lex480::EditorState::words) plotWords{};
    LarcPage shownFaders{};
    std::array<int, 2> machinePages{}, viewedPrograms{-1, -1};
    retro::Look skin;
    juce::Label scaleText, mixText, detail, detailReadout;
    MixReadout wet;
    juce::TextEditor valueInput;
    PanelButton setup, smaller, bigger, romInput, drier, wetter, kill, program, bank, cfg;
    std::array<PanelButton, 5> pageKeys;
    std::array<PanelButton, 2> machines;
    std::array<PanelButton, 10> keys;
    std::array<PanelButton, 6> names, values;
    std::array<juce::Slider, 6> sliders;
    CompactMenu menu;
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
    void paint(juce::Graphics& g) override { g.fillAll(panel.background()); }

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
