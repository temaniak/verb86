#pragma once

#include "editor_state.hpp"
#include <juce_gui_basics/juce_gui_basics.h>
#include <functional>
#include <memory>

namespace lex480 {
struct EditorSize { int width, height; };
class EditorBackend {
public:
    virtual ~EditorBackend() = default;
    virtual bool read(EditorState&) const = 0;
    virtual bool preset(std::int32_t number) = 0;
    virtual bool write(unsigned id, float value, void* sender) = 0;
    virtual bool extraPosition(unsigned id, unsigned position) const = 0;
    virtual void killDry(bool enabled) = 0;
    virtual void action() = 0;
    virtual void setRouting(Routing) = 0;
    virtual juce::String romSource() const = 0;
    virtual void chooseRom(const juce::String&) = 0;
};
class LarcEditor : public juce::Component {
public:
    virtual void watch(bool visible) = 0;
};

EditorSize initialEditorSize();
std::unique_ptr<LarcEditor> makeLarcEditor(EditorBackend&, std::function<void(EditorSize)> resize);
}
