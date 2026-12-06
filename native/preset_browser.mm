#import <AppKit/AppKit.h>
#import <AudioToolbox/AUCocoaUIView.h>
#import <AudioToolbox/AudioUnitUtilities.h>
#import <QuartzCore/QuartzCore.h>

#include <juce_gui_basics/juce_gui_basics.h>

#include "larc_editor.hpp"
#include "preset_browser.hpp"
#include "au_view_identity.hpp"
#include "rom_v410.hpp"

#include <array>
#include <cstdlib>
#include <utility>

namespace {
class AppleEditorBackend final : public lex480::EditorBackend {
public:
    explicit AppleEditorBackend(AudioUnit au) : unit(au) {}
    bool read(lex480::EditorState& snapshot) const override {
        UInt32 bytes = sizeof(snapshot);
        return AudioUnitGetProperty(unit, lex480::editorStateProperty, kAudioUnitScope_Global, 0, &snapshot, &bytes) == noErr;
    }
    bool preset(std::int32_t number) override {
        const AUPreset item{number, nullptr};
        return AudioUnitSetProperty(unit, kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0, &item, sizeof(item)) == noErr;
    }
    bool write(unsigned id, float value, void* sender) override {
        const AudioUnitParameter parameter{unit, id, kAudioUnitScope_Global, 0};
        return AUParameterSet(nullptr, sender, &parameter, value, 0) == noErr;
    }
    bool extraPosition(unsigned id, unsigned position) const override {
        AudioUnitParameterInfo info{};
        UInt32 bytes = sizeof(info);
        return !AudioUnitGetProperty(unit, kAudioUnitProperty_ParameterInfo, kAudioUnitScope_Global, id, &info, &bytes)
            && info.maxValue == position;
    }
    void killDry(bool enabled) override {
        const UInt32 value = enabled;
        AudioUnitSetProperty(unit, lex480::killDryProperty, kAudioUnitScope_Global, 0, &value, sizeof(value));
    }
    void action() override {
        const UInt32 pressed = 1;
        AudioUnitSetProperty(unit, lex480::larcActionProperty, kAudioUnitScope_Global, 0, &pressed, sizeof(pressed));
    }
    void setRouting(lex480::Routing route) override {
        AudioUnitSetProperty(unit, lex480::routingProperty, kAudioUnitScope_Global, 0, &route, sizeof(route));
    }
    juce::String romSource() const override {
        CFStringRef path = nullptr;
        UInt32 bytes = sizeof(path);
        AudioUnitGetProperty(unit, lex480::romSourceProperty, kAudioUnitScope_Global, 0, &path, &bytes);
        if (!path) return {};
        auto text = juce::String::fromCFString(path);
        CFRelease(path);
        return text;
    }
    void chooseRom(const juce::String& text) override {
        if (const auto path = text.toCFString()) {
            AudioUnitSetProperty(unit, lex480::romSourceProperty, kAudioUnitScope_Global, 0, &path, sizeof(path));
            CFRelease(path);
        }
    }
private:
    AudioUnit unit;
};
}

@interface LEX480_NATIVE_VIEW : NSView
- (instancetype)initWithAudioUnit:(AudioUnit)unit;
@end

@implementation LEX480_NATIVE_VIEW {
    std::unique_ptr<juce::ScopedJuceInitialiser_GUI> _juce;
    std::unique_ptr<AppleEditorBackend> _backend;
    std::unique_ptr<lex480::LarcEditor> _editor;
}

- (instancetype)initWithAudioUnit:(AudioUnit)unit {
    const auto size = lex480::initialEditorSize();
    self = [super initWithFrame:NSMakeRect(0, 0, size.width, size.height)];
    if (!self) return nil;
    self.postsFrameChangedNotifications = YES;
    _juce = std::make_unique<juce::ScopedJuceInitialiser_GUI>();
    __weak LEX480_NATIVE_VIEW* weakSelf = self;
    _backend = std::make_unique<AppleEditorBackend>(unit);
    _editor = lex480::makeLarcEditor(*_backend, [weakSelf](lex480::EditorSize requested) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [weakSelf setFrameSize:NSMakeSize(requested.width, requested.height)];
        [CATransaction commit];
    });
    _editor->addToDesktop(0, (__bridge void*)self);
    _editor->setVisible(true);
    return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (BOOL)clipsToBounds { return YES; }

- (void)syncSize {
    if (!_editor) return;
    const auto extent = self.bounds.size;
    _editor->setBounds(0, 0, static_cast<int>(std::lround(extent.width)), static_cast<int>(std::lround(extent.height)));
}

- (void)setFrame:(NSRect)frame {
    [super setFrame:frame];
    [self syncSize];
}

- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    [self syncSize];
}

- (void)viewDidMoveToWindow {
    [super viewDidMoveToWindow];
    if (!_editor) return;
    _editor->watch(self.window != nil);
    if (self.window) [self.window setAcceptsMouseMovedEvents:YES];
}

- (void)dealloc {
    if (_editor) {
        _editor->watch(false);
        _editor->removeFromDesktop();
        _editor.reset();
    }
}

@end

@interface LEX480_VIEW_FACTORY : NSObject <AUCocoaUIBase>
@end

@implementation LEX480_VIEW_FACTORY
- (unsigned)interfaceVersion { return 0; }
- (NSString*)description { return @"480"; }
- (NSView*)uiViewForAudioUnit:(AudioUnit)unit withSize:(NSSize)size {
    (void)size;
    return [[LEX480_NATIVE_VIEW alloc] initWithAudioUnit:unit];
}
@end
