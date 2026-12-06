// Inspect the macOS AU views in a separate process.
// No Logic session, hardware audio device or global component registration.
#import <AppKit/AppKit.h>
#import <AudioToolbox/AUCocoaUIView.h>
#import <CoreAudioKit/AUGenericView.h>
#import <objc/runtime.h>
#include "../native/preset_browser.hpp"
#include <AudioToolbox/AudioToolbox.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <new>
#include <stdexcept>
#include <thread>

using namespace std::chrono_literals;

struct EditMetrics {
    unsigned properties = 0, parameters = 0, writes = 0;
    std::chrono::microseconds readDelay{};
};
static thread_local EditMetrics* editMetrics = nullptr;

struct EditorProxy {
    AudioComponentPlugInInterface interface;
    AudioUnit inner;
};
static AudioUnit proxyTarget = nullptr;

static OSStatus proxyGetProperty(void* instance, AudioUnitPropertyID id_, AudioUnitScope scope,
                                 AudioUnitElement element, void* data, UInt32* size) {
    if (editMetrics) {
        ++editMetrics->properties;
        if (editMetrics->readDelay.count()) std::this_thread::sleep_for(editMetrics->readDelay);
    }
    return AudioUnitGetProperty(static_cast<EditorProxy*>(instance)->inner, id_, scope, element, data, size);
}

static OSStatus proxyGetPropertyInfo(void* instance, AudioUnitPropertyID id_, AudioUnitScope scope,
                                     AudioUnitElement element, UInt32* size, Boolean* writable) {
    return AudioUnitGetPropertyInfo(static_cast<EditorProxy*>(instance)->inner, id_, scope, element, size, writable);
}

static OSStatus proxyGetParameter(void* instance, AudioUnitParameterID id_, AudioUnitScope scope,
                                  AudioUnitElement element, AudioUnitParameterValue* value) {
    if (editMetrics) {
        ++editMetrics->parameters;
        if (editMetrics->readDelay.count()) std::this_thread::sleep_for(editMetrics->readDelay);
    }
    return AudioUnitGetParameter(static_cast<EditorProxy*>(instance)->inner, id_, scope, element, value);
}

static OSStatus proxySetParameter(void* instance, AudioUnitParameterID id_, AudioUnitScope scope,
                                  AudioUnitElement element, AudioUnitParameterValue value, UInt32 offset) {
    if (editMetrics) ++editMetrics->writes;
    return AudioUnitSetParameter(static_cast<EditorProxy*>(instance)->inner, id_, scope, element, value, offset);
}

static AudioComponentMethod proxyMethod(SInt16 selector) {
    switch (selector) {
    case kAudioUnitGetPropertyInfoSelect: return reinterpret_cast<AudioComponentMethod>(proxyGetPropertyInfo);
    case kAudioUnitGetPropertySelect: return reinterpret_cast<AudioComponentMethod>(proxyGetProperty);
    case kAudioUnitGetParameterSelect: return reinterpret_cast<AudioComponentMethod>(proxyGetParameter);
    case kAudioUnitSetParameterSelect: return reinterpret_cast<AudioComponentMethod>(proxySetParameter);
    default: return nullptr;
    }
}

static AudioComponentPlugInInterface* createProxy(const AudioComponentDescription*) {
    const auto open = [](void*, AudioComponentInstance) -> OSStatus { return noErr; };
    const auto close = [](void* instance) -> OSStatus { delete static_cast<EditorProxy*>(instance); return noErr; };
    auto* proxy = new (std::nothrow) EditorProxy{{open, close, proxyMethod, nullptr}, proxyTarget};
    return proxy ? &proxy->interface : nullptr;
}

@protocol Lex480Menus
- (NSMenu*)programMenu;
- (NSMenu*)bankMenu;
@end

static NSPopUpButton* programControl(NSView* view, NSArray<NSString*>* names) {
    if ([view isKindOfClass:[NSPopUpButton class]]) {
        NSPopUpButton* button = (NSPopUpButton*)view;
        if ([button.itemTitles isEqualToArray:names]) return button;
    }
    for (NSView* child in view.subviews) {
        NSPopUpButton* found = programControl(child, names);
        if (found) return found;
    }
    return nil;
}

static NSView* identified(NSView* view, NSString* name) {
    if ([view.identifier isEqualToString:name]) return view;
    for (NSView* child in view.subviews)
        if (NSView* found = identified(child, name)) return found;
    return nil;
}

static void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

static SInt32 presetNumber(AudioUnit au) {
    AUPreset preset{};
    UInt32 size = sizeof(preset);
    require(AudioUnitGetProperty(au, kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0, &preset, &size) == noErr,
            "Read PresentPreset");
    if (preset.presetName) CFRelease(preset.presetName);
    return preset.presetNumber;
}

static NSButton* button(NSView* view, NSString* name) {
    NSView* found = identified(view, name);
    require([found isKindOfClass:[NSButton class]], "Expected a LARC button");
    return (NSButton*)found;
}

static void chooseItem(NSMenuItem* item) {
    require(item.action && [NSApp sendAction:item.action to:item.target from:item], "Menu action was not delivered");
}

static void act(NSControl* sender) {
    require(sender.enabled && [sender sendAction:sender.action to:sender.target], "Control action was not delivered");
}

static float parameter(AudioUnit au, AudioUnitParameterID id_) {
    float value = 0;
    require(AudioUnitGetParameter(au, id_, kAudioUnitScope_Global, 0, &value) == noErr, "Read AU parameter");
    return value;
}

static void tick() {
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.16]];
}

static id<AUCocoaUIBase> cocoaFactory(AudioUnit au) {
    AudioUnitCocoaViewInfo info{};
    UInt32 size = sizeof(info);
    require(AudioUnitGetProperty(au, kAudioUnitProperty_CocoaUI, kAudioUnitScope_Global, 0, &info, &size) == noErr,
            "Read the AU editor factory");
    NSURL* url = CFBridgingRelease(info.mCocoaAUViewBundleLocation);
    NSString* name = CFBridgingRelease(info.mCocoaAUViewClass[0]);
    Class factoryClass = [[NSBundle bundleWithURL:url] classNamed:name];
    require(factoryClass != Nil, "Load the Cocoa UI class from the published bundle");
    id<AUCocoaUIBase> factory = [[factoryClass alloc] init];
    require([(NSObject*)factory conformsToProtocol:@protocol(AUCocoaUIBase)], "AU Cocoa UI protocol");
    return factory;
}

static void auditZoom(NSView* view) {
    require(NSEqualSizes(view.frame.size, NSMakeSize(576, 384)), "Compact default frame");
    NSButton* smaller = button(view, @"lex480-scale-down");
    NSButton* bigger = button(view, @"lex480-scale-up");
    NSTextField* caption = (NSTextField*)identified(view, @"lex480-scale");
    require([caption.stringValue isEqualToString:@"75%"], "Default zoom readout");
    __block unsigned notifications = 0;
    const id observer = [NSNotificationCenter.defaultCenter addObserverForName:NSViewFrameDidChangeNotification object:view
        queue:nil usingBlock:^(NSNotification*) { ++notifications; }];
    act(smaller);
    const auto minimum = view.frame.size;
    require(NSEqualSizes(minimum, NSMakeSize(461, 307)) && !smaller.enabled, "Zoom out to 60%");
    for (unsigned i = 0; i < 4; ++i) act(bigger);
    require(NSEqualSizes(view.frame.size, NSMakeSize(960, 640)) && !bigger.enabled, "Zoom in to 125%");
    for (unsigned i = 0; i < 3; ++i) act(smaller);
    [NSNotificationCenter.defaultCenter removeObserver:observer];
    require(NSEqualSizes(view.frame.size, NSMakeSize(576, 384)) && notifications >= 8, "Zoom returns to default and notifies the host");
    [view layoutSubtreeIfNeeded];
    const NSRect fader = [identified(view, @"lex480-fader-0") convertRect:identified(view, @"lex480-fader-0").bounds toView:nil];
    require(NSHeight(fader) == 114, "Zoom scales the fader along with the panel");
    std::printf("Zoom: %g×%g to %g×%g points; default 576×384\n", minimum.width, minimum.height, 960.0, 640.0);
}

static void auditPages(NSView* view, NSArray<NSArray*>* pages) {
    NSTextField* pageLabel = (NSTextField*)identified(view, @"lex480-page");
    NSButton* forward = button(view, @"lex480-page-next");
    NSButton* back = button(view, @"lex480-page-back");
    act(back);
    require([pageLabel.stringValue isEqualToString:[NSString stringWithFormat:@"PAGE %lu / %lu",
          (unsigned long)pages.count, (unsigned long)pages.count]], "Previous page must wrap");
    act(forward);
    for (NSUInteger p = 0; p < pages.count; ++p) {
        require([pageLabel.stringValue isEqualToString:[NSString stringWithFormat:@"PAGE %lu / %lu",
                (unsigned long)p+1, (unsigned long)pages.count]], "Forward page and wrap");
        for (NSUInteger f = 0; f < pages[p].count; ++f) {
            id slot = pages[p][f];
            NSButton* name = button(view, [NSString stringWithFormat:@"lex480-name-%lu", (unsigned long)f]);
            NSView* slider = identified(view, [NSString stringWithFormat:@"lex480-fader-%lu", (unsigned long)f]);
            const bool empty = slot == [NSNull null];
            require(slider && name.hidden == empty && slider.hidden == empty, "Physical LARC fader positions");
            if (!empty) require([name.title isEqualToString:slot[@"label"]], "ROM fader label");
        }
        act(forward);
    }
    require([pageLabel.stringValue hasPrefix:@"PAGE 1 /"], "Next page must wrap");
}

static void auditBanks(AudioUnit au, const char* manifestPath, UInt32 version) {
    @autoreleasepool {
        NSData* manifest = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:manifestPath]];
        require(manifest != nil, "Read expected banks");
        NSArray<NSDictionary*>* expected = [NSJSONSerialization JSONObjectWithData:manifest options:0 error:nullptr];
        require([expected isKindOfClass:[NSArray class]] && expected.count > 0, "Decode expected banks");
        require(AudioUnitInitialize(au) == noErr, "Initialize the AU for program recall");
        id<AUCocoaUIBase> factory = cocoaFactory(au);
        // A host may request the legacy size when asking for a new view.
        NSView* view = [factory uiViewForAudioUnit:au withSize:NSMakeSize(768, 512)];
        require(view != nil, "Instantiate the LARC view");
        id<Lex480Menus> editor = (id<Lex480Menus>)view;
        NSWindow* window = [[NSWindow alloc] initWithContentRect:view.frame styleMask:NSWindowStyleMaskBorderless
                                                       backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        [window.contentView addSubview:view];
        [view layoutSubtreeIfNeeded];
        if (version >= 0x10701) auditZoom(view);
        NSTextField* heading = (NSTextField*)identified(view, @"lex480-heading");
        require([heading.stringValue isEqualToString:@"480"], "Editor title must be 480");
        NSButton* banks = button(view, @"lex480-bank");
        NSButton* programs = button(view, @"lex480-program");
        NSMenu* menu = [editor programMenu];
        require(menu.itemArray.count == expected.count && [editor bankMenu].itemArray.count == expected.count, "ROM bank menus");
        CFArrayRef names = nullptr;
        UInt32 size = sizeof(names);
        require(AudioUnitGetProperty(au, kAudioUnitProperty_ParameterValueStrings, kAudioUnitScope_Global, 1, &names, &size) == noErr,
                "Read legacy Program names");
        NSArray* legacyNames = CFBridgingRelease(names);
        NSString* folder = [[NSString stringWithUTF8String:manifestPath] stringByDeletingLastPathComponent];
        NSData* pageData = [NSData dataWithContentsOfFile:[folder stringByAppendingPathComponent:@"larc-pages.json"]];
        require(pageData != nil, "Read expected LARC pages");
        NSDictionary* layouts = [NSJSONSerialization JSONObjectWithData:pageData options:0 error:nullptr];
        require(layouts.count == 5, "Decode expected LARC pages");

        require(AudioUnitSetParameter(au, 0, kAudioUnitScope_Global, 0, 48, 0) == noErr, "Edit Hall Pre-Delay");
        chooseItem([[editor bankMenu] itemWithTag:[expected.lastObject[@"bank"] integerValue]]);
        require(parameter(au, 0) == 48, "Preview must keep live parameter edits");

        unsigned selected = 0, byKey = 0;
        NSMutableSet* inspected = [NSMutableSet set];
        for (NSUInteger b = 0; b < expected.count; ++b) {
            NSDictionary* bank = expected[b];
            const auto bankNumber = [bank[@"bank"] integerValue];
            const auto before = presetNumber(au);
            NSMenuItem* group = menu.itemArray[b];
            require(group.tag == bankNumber && [group.title isEqualToString:bank[@"label"]], "ROM bank order and label");
            chooseItem([[editor bankMenu] itemWithTag:bankNumber]);
            require(presetNumber(au) == before && [banks.title hasPrefix:[NSString stringWithFormat:@"BANK %ld ·", (long)bankNumber]],
                    "Bank preview loaded a preset or did not update the keypad");
            NSArray<NSDictionary*>* slots = bank[@"programs"];
            require(group.submenu.itemArray.count == slots.count, "Wrong number of programs in the bank");
            for (NSUInteger key = 0; key < 10; ++key) {
                bool available = false;
                for (NSDictionary* slot in slots) available |= [slot[@"key"] unsignedIntegerValue] == key;
                require(button(view, [NSString stringWithFormat:@"lex480-digit-%lu", (unsigned long)key]).enabled == available,
                        "Key availability must follow ROM slots, including 0 as the tenth slot");
            }
            for (NSUInteger i = 0; i < slots.count; ++i) {
                NSDictionary* slot = slots[i];
                const auto number = [slot[@"number"] intValue];
                NSMenuItem* item = group.submenu.itemArray[i];
                require([item.title isEqualToString:slot[@"title"]] && item.tag == number, "ROM program order, title and number");
                NSButton* key = button(view, [NSString stringWithFormat:@"lex480-digit-%@", slot[@"key"]]);
                if (b % 2 == 0) { act(key); ++byKey; }
                else chooseItem(item);
                require(presetNumber(au) == number && [programs.title hasPrefix:slot[@"title"]] &&
                        [[key valueForKey:@"lit"] boolValue], "Preset recall and current slot indication");
                const NSUInteger index = [slot[@"program_index"] unsignedIntegerValue];
                require(parameter(au, 1) == index && [legacyNames[index] isEqualToString:slot[@"title"]],
                        "Legacy Program coordinate after recall by bank");
                NSString* alg = [slot[@"algorithm"] stringValue];
                if (![inspected containsObject:alg]) {
                    auditPages(view, layouts[alg]);
                    [inspected addObject:alg];
                }
                ++selected;
            }
            std::printf("%s: %lu programs\n", [bank[@"label"] UTF8String], (unsigned long)slots.count);
        }
        require(inspected.count == layouts.count && selected == legacyNames.count, "Complete LARC and Program coverage");

        require(AudioUnitSetParameter(au, 1, kAudioUnitScope_Global, 0, 0, 0) == noErr, "Host automation of legacy Program");
        tick();
        NSDictionary* initial = expected[0][@"programs"][0];
        require([banks.title hasPrefix:@"BANK 1 ·"] && [programs.title hasPrefix:initial[@"title"]],
                "The browser did not follow the host's external Program recall");

        NSButton* next = button(view, @"lex480-page-next");
        NSButton* previous = button(view, @"lex480-page-back");
        act(next);
        NSSlider* mix = (NSSlider*)identified(view, @"lex480-fader-5");
        require(mix.vertical && mix.maxValue == 255, "Native Hall Mix range and vertical fader");
        mix.intValue = 90;
        act(mix);
        NSButton* percent = button(view, @"lex480-wet-percent");
        require([percent.title isEqualToString:@"35% WET"] && parameter(au, 19) == 90, "Hall Mix fader and top control share native ID 19");
        act(previous);
        act(next);
        require(mix.intValue == 90, "Page changes lost a fader edit");
        act(button(view, @"lex480-value-5"));
        NSTextField* detail = (NSTextField*)identified(view, @"lex480-detail");
        require([detail.stringValue isEqualToString:@"WET/DRY MIX  35% WET"], "Value detail on the LCD");

        NSButton* kill = button(view, @"lex480-kill");
        [kill performClick:nil];
        require([percent.title isEqualToString:@"100% WET"] && !mix.enabled && parameter(au, 19) == 90,
                "Kill Dry must preserve the underlying 35% value");
        [kill performClick:nil];
        require([percent.title isEqualToString:@"35% WET"] && mix.enabled && mix.intValue == 90,
                "Kill Dry must restore the exact previous mix setting");
        act(button(view, @"lex480-drier"));
        require([percent.title isEqualToString:@"34% WET"] && parameter(au, 19) < 90, "DRY adjusts native Hall Mix");
        act(button(view, @"lex480-wetter"));
        require([percent.title isEqualToString:@"35% WET"], "WET adjusts native Hall Mix");
        mix.intValue = 253;
        act(mix);
        require([percent.title isEqualToString:@"98% WET"], "Last partial step of the real ROM scale");
        act(button(view, @"lex480-wetter"));
        require([percent.title isEqualToString:@"100% WET"] && parameter(au, 19) == 255, "WET reaches the ROM end stop");
        act(button(view, @"lex480-drier"));
        require([percent.title isEqualToString:@"98% WET"], "DRY skips a percentage absent from the ROM scale");

        mix.intValue = 90;
        act(mix);
        act(previous);
        act(button(view, @"lex480-value-3"));
        [view layoutSubtreeIfNeeded];
        NSBitmapImageRep* bitmap = [view bitmapImageRepForCachingDisplayInRect:view.bounds];
        require(bitmap != nil, "Prepare LARC editor preview");
        [view cacheDisplayInRect:view.bounds toBitmapImageRep:bitmap];
        NSData* png = [bitmap representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        require([png writeToFile:[folder stringByAppendingPathComponent:@"larc-preview.png"] atomically:YES], "Save LARC editor preview");

        chooseItem([[editor bankMenu] itemWithTag:[expected.lastObject[@"bank"] integerValue]]);
        NSView* reopened = [factory uiViewForAudioUnit:au withSize:NSZeroSize];
        require([button(reopened, @"lex480-bank").title hasPrefix:@"BANK 1 ·"] &&
                presetNumber(au) == [initial[@"number"] intValue], "Reopening the browser after preview");

        chooseItem([[[editor programMenu] itemWithTag:6].submenu itemAtIndex:0]);
        require(AudioUnitSetParameter(au, 32, kAudioUnitScope_Global, 0, 1, 0) == noErr, "Set lowest nonzero left dry level");
        require(AudioUnitSetParameter(au, 33, kAudioUnitScope_Global, 0, 0, 0) == noErr, "Mute right dry level");
        tick();
        require([percent.title isEqualToString:@"99% WET"], "A nonzero dry level cannot display as all wet");
        [kill performClick:nil];
        require([percent.title isEqualToString:@"100% WET"] && parameter(au, 32) == 1 && parameter(au, 33) == 0,
                "Double Delay Kill Dry retains both native dry settings");
        [kill performClick:nil];
        require([percent.title isEqualToString:@"99% WET"], "Double Delay Kill Dry restores both native dry settings");
        act(button(view, @"lex480-wetter"));
        require([percent.title isEqualToString:@"100% WET"] && parameter(au, 32) == 0 && parameter(au, 33) == 0,
                "The Double Delay wet end stop disables both native dry channels");
        [window close];
        std::printf("Cocoa AU 0x%x: %lu banks, %u recalls (%u keypad), %lu LARC layouts; Mix 35%% -> 100%% -> 35%%\n",
                    version, (unsigned long)expected.count, selected, byKey, (unsigned long)inspected.count);
    }
}

constexpr UInt32 audioBlock = 256;
constexpr double audioRate = 48000;

static OSStatus impulse(void*, AudioUnitRenderActionFlags*, const AudioTimeStamp* timestamp,
                        UInt32, UInt32 frames, AudioBufferList* input) {
    for (UInt32 channel = 0; channel < input->mNumberBuffers; ++channel) {
        auto* data = static_cast<float*>(input->mBuffers[channel].mData);
        std::fill_n(data, frames, 0.0f);
        if (static_cast<UInt64>(timestamp->mSampleTime) % (48 * audioBlock) == 0) data[0] = 0.25f;
    }
    return noErr;
}

static NSEvent* atFader(NSSlider* slider, NSEventType type, CGFloat fraction) {
    const auto bounds = slider.bounds;
    const auto y = NSMinY(bounds) + NSHeight(bounds) * (slider.isFlipped ? 1 - fraction : fraction);
    return [NSEvent mouseEventWithType:type location:[slider convertPoint:NSMakePoint(NSMidX(bounds), y) toView:nil]
        modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:slider.window.windowNumber
        context:nil eventNumber:0 clickCount:1 pressure:1];
}

static void exerciseGesture(AudioUnit au, NSSlider* slider, AudioUnitParameterID id_, float expect,
                            NSUInteger delay, const char* label) {
    EditMetrics metrics{.readDelay = std::chrono::microseconds(delay)};
    __block unsigned pulses = 0;
    NSTimer* heartbeat = [NSTimer scheduledTimerWithTimeInterval:.01 repeats:YES block:^(NSTimer*) { ++pulses; }];
    editMetrics = &metrics;
    [slider mouseDown:atFader(slider, NSEventTypeLeftMouseDown, .3)];
    for (unsigned batch = 0; batch < 10; ++batch) {
        @autoreleasepool {
            const auto peak = .3 + .6 * batch / 9;
            for (unsigned step = 0; step < 24; ++step)
                [slider mouseDragged:atFader(slider, NSEventTypeLeftMouseDragged, peak * step / 23)];
            [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.018]];
        }
    }
    const auto liveWrites = metrics.writes;
    [slider mouseUp:atFader(slider, NSEventTypeLeftMouseUp, 1.1)];
    editMetrics = nullptr;
    [heartbeat invalidate];
    require(pulses >= 10, "The UI run loop must advance while the mouse is down");
    require(liveWrites > 1 && metrics.writes < 20 && metrics.parameters == 0 && metrics.properties < 24,
            "Coalesce drag traffic and use one snapshot per delivered edit");
    require(parameter(au, id_) == expect, "Release must deliver the exact final fader value");
    std::printf("%s: 240 drag positions, %u host writes, %u state reads, %u UI pulses\n",
                label, metrics.writes, metrics.properties, pulses);
}

static void auditDrags(AudioUnit au, UInt32 version, unsigned delay) {
    const AURenderCallbackStruct pull{impulse, nullptr};
    require(AudioUnitSetProperty(au, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input,
            0, &pull, sizeof(pull)) == noErr, "Connect the audit impulse train");
    require(AudioUnitInitialize(au) == noErr, "Initialize the AU for concurrent editing");
    // Measure real AU calls through a process-local Core Audio component.
    // Synthetic latency, when requested, affects only calls from the view.
    AudioComponentDescription description{kAudioUnitType_Effect, 'E48P', 'Loc4', 0, 0};
    proxyTarget = au;
    const auto component = AudioComponentRegister(&description, CFSTR("Local DSP: Editor timing proxy"), version, createProxy);
    AudioUnit instance = nullptr;
    require(component && AudioComponentInstanceNew(component, &instance) == noErr, "Instantiate the editor timing proxy");
    const auto proxy = std::unique_ptr<ComponentInstanceRecord, decltype(&AudioComponentInstanceDispose)>(
        instance, AudioComponentInstanceDispose);
    NSView* view = [cocoaFactory(au) uiViewForAudioUnit:proxy.get() withSize:NSZeroSize];
    NSWindow* window = [[NSWindow alloc] initWithContentRect:view.frame styleMask:NSWindowStyleMaskBorderless
                                                   backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    [window.contentView addSubview:view];
    [view layoutSubtreeIfNeeded];
    std::atomic<OSStatus> renderStatus{noErr};
    std::atomic<unsigned> rendered{0}, wet{0};
    std::jthread audio([&](std::stop_token stop) {
        std::array<float, 2 * audioBlock> samples{};
        struct { UInt32 count; AudioBuffer buffers[2]; } output{2, {
            {1, audioBlock * UInt32(sizeof(float)), samples.data()},
            {1, audioBlock * UInt32(sizeof(float)), samples.data() + audioBlock}}};
        const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(audioBlock / audioRate));
        auto next = std::chrono::steady_clock::now();
        for (UInt64 block = 0; !stop.stop_requested(); ++block) {
            AudioTimeStamp time{};
            time.mFlags = kAudioTimeStampSampleTimeValid;
            time.mSampleTime = block * audioBlock;
            AudioUnitRenderActionFlags flags = 0;
            const auto code = AudioUnitRender(au, &flags, &time, 0, audioBlock, reinterpret_cast<AudioBufferList*>(&output));
            if (code != noErr) { renderStatus = code; return; }
            if (!(flags & kAudioUnitRenderAction_OutputIsSilence)) ++wet;
            ++rendered;
            next += period;
            std::this_thread::sleep_until(next);
        }
    });
    tick();
    NSSlider* preDelay = (NSSlider*)identified(view, @"lex480-fader-5");
    require(preDelay != nil, "Find Hall Pre-Delay");
    EditMetrics metrics{.readDelay = std::chrono::microseconds(delay)};
    constexpr unsigned actions = 120;
    std::array<double, actions> wall{};
    editMetrics = &metrics;
    for (unsigned i = 0; i < actions; ++i) {
        @autoreleasepool {
            const auto start = std::chrono::steady_clock::now();
            preDelay.intValue = 15 + i;
            act(preDelay);
            wall[i] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        }
    }
    editMetrics = nullptr;
    std::sort(wall.begin(), wall.end());
    require(parameter(au, 0) == 2 * (14 + actions), "The final Pre-Delay edit reaches AU");
    require(metrics.writes == actions, "The timing proxy forwards every discrete edit");
    std::printf("Cocoa AU 0x%x, %u edits, %u us per host read: %u property reads, %u parameter reads, %u writes; p50 %.3f ms, p99 %.3f ms, max %.3f ms\n",
        version, actions, delay, metrics.properties, metrics.parameters, metrics.writes, wall[actions/2], wall[actions*99/100], wall.back());
    if (version >= 0x10701) {
        require(metrics.properties == actions && metrics.parameters == 0, "One snapshot per discrete edit");
        exerciseGesture(au, preDelay, 0, 510, delay, "Hall Pre-Delay");
        auto* size = (NSSlider*)identified(view, @"lex480-fader-3");
        exerciseGesture(au, size, 45, size.maxValue, delay, "Hall Size");

        [preDelay mouseDown:atFader(preDelay, NSEventTypeLeftMouseDown, .3)];
        [preDelay mouseDragged:atFader(preDelay, NSEventTypeLeftMouseDragged, .7)];
        const AUPreset plate{31, nullptr};
        require(AudioUnitSetProperty(au, kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0,
                                    &plate, sizeof(plate)) == noErr, "Host recalls a new preset during a drag");
        const float plateDelay = parameter(au, 0);
        tick();
        [preDelay mouseDragged:atFader(preDelay, NSEventTypeLeftMouseDragged, .9)];
        [preDelay mouseUp:atFader(preDelay, NSEventTypeLeftMouseUp, 1.1)];
        require(parameter(au, 0) == plateDelay && [button(view, @"lex480-program").title hasPrefix:@"4.1 A PLATE"],
                "A pending edit cannot leak into a newly recalled patch");
        std::puts("Program recall cancels the previous patch's pending drag");
    }
    audio.request_stop();
    audio.join();
    require(renderStatus == noErr && rendered > 15 && wet > 0, "Audio renders throughout editing and produces wet signal");
    std::printf("48 kHz / 256: %u blocks, %u with signal, render errors %d\n", rendered.load(), wet.load(), renderStatus.load());
    [view removeFromSuperview];
    [window close];
}

static void pumpUI(double seconds) {
    [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]];
}

static NSData* editorPNG(NSView* view) {
    [view layoutSubtreeIfNeeded];
    NSBitmapImageRep* bitmap = [view bitmapImageRepForCachingDisplayInRect:view.bounds];
    require(bitmap != nil, "Capture the displayed JUCE peer");
    [view cacheDisplayInRect:view.bounds toBitmapImageRep:bitmap];
    return [bitmap representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
}

static void peerEvent(NSView* wrapper, NSView* peer, NSEventType type, CGFloat designX, CGFloat designY,
                      NSInteger clickCount = 1) {
    const auto size = wrapper.bounds.size;
    const auto scale = std::min(size.width / 768, size.height / 512);
    const auto point = NSMakePoint((size.width - 768 * scale) / 2 + scale * designX,
                                   (size.height - 512 * scale) / 2 + scale * designY);
    NSEvent* event = [NSEvent mouseEventWithType:type location:[wrapper convertPoint:point toView:nil]
        modifierFlags:0 timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:wrapper.window.windowNumber
        context:nil eventNumber:0 clickCount:clickCount pressure:1];
    switch (type) {
    case NSEventTypeLeftMouseDown: [peer mouseDown:event]; break;
    case NSEventTypeLeftMouseDragged: [peer mouseDragged:event]; break;
    case NSEventTypeLeftMouseUp: [peer mouseUp:event]; break;
    default: throw std::runtime_error("Unexpected JUCE peer event");
    }
    pumpUI(.035);
}

static void clickPeer(NSView* view, NSView* peer, CGFloat x, CGFloat y) {
    peerEvent(view, peer, NSEventTypeLeftMouseDown, x, y);
    peerEvent(view, peer, NSEventTypeLeftMouseUp, x, y);
}

// Let synthetic input reach the real native peer without bringing the private
// test window over the user's apps. JUCE still runs its own view hit testing.
static __weak NSWindow* syntheticInputWindow;
static IMP originalWindowAtPoint;

static NSInteger windowAtPoint(id receiver, SEL selector, NSPoint point, NSInteger below) {
    NSWindow* window = syntheticInputWindow;
    if (below == 0 && window && NSPointInRect(point, window.frame)) return window.windowNumber;
    using Query = NSInteger (*)(id, SEL, NSPoint, NSInteger);
    return reinterpret_cast<Query>(originalWindowAtPoint)(receiver, selector, point, below);
}

class ScopedSyntheticHitTest {
public:
    explicit ScopedSyntheticHitTest(NSWindow* window)
        : method(class_getClassMethod([NSWindow class], @selector(windowNumberAtPoint:belowWindowWithWindowNumber:))) {
        require(method != nullptr, "Get native window hit testing");
        syntheticInputWindow = window;
        originalWindowAtPoint = method_setImplementation(method, reinterpret_cast<IMP>(windowAtPoint));
    }
    ~ScopedSyntheticHitTest() {
        method_setImplementation(method, originalWindowAtPoint);
        syntheticInputWindow = nil;
    }
private:
    Method method;
};

static id<NSAccessibility> menuItem(id<NSAccessibility> element, NSString* title, unsigned depth = 0) {
    if (!element || depth > 12) return nil;
    if ([element respondsToSelector:@selector(accessibilityRole)] &&
        ([element.accessibilityRole isEqualToString:NSAccessibilityMenuItemRole] ||
         [element.accessibilityRole isEqualToString:NSAccessibilityButtonRole]) &&
        ([element.accessibilityTitle isEqualToString:title] || [element.accessibilityLabel isEqualToString:title])) return element;
    if ([element respondsToSelector:@selector(accessibilityChildren)])
        for (id<NSAccessibility> child in element.accessibilityChildren)
            if (auto match = menuItem(child, title, depth + 1)) return match;
    return nil;
}

static void chooseJuceMenuItem(NSView* peer, NSString* title, bool settle = true) {
    id<NSAccessibility> item = menuItem((id<NSAccessibility>)peer, title);
    if (!item) std::fprintf(stderr, "Could not find JUCE menu item %s\n", title.UTF8String);
    require(item && [item accessibilityPerformPress], "Choose the item from JUCE's native accessibility tree");
    if (settle) pumpUI(.12);
}

static void auditRoutingAndMix(AudioUnit au, NSView* view, NSView* peer, NSString* folder) {
    constexpr AudioUnitParameterID wetID = 247;
    float initial = -1;
    if (AudioUnitGetParameter(au, wetID, kAudioUnitScope_Global, 0, &initial) != noErr) return;
    require(initial == 100, "New session starts fully Wet");
    const auto editorState = [&] {
        lex480::EditorState state{};
        UInt32 bytes = sizeof(state);
        require(AudioUnitGetProperty(au, lex480::editorStateProperty, kAudioUnitScope_Global, 0, &state, &bytes) == noErr,
                "Read selected machine");
        return state;
    };
    const auto aPreset = presetNumber(au);
    const auto ownMix = parameter(au, 19);
    const lex480::Routing split{lex480::Configuration::StereoSplit, lex480::Monitor::Aux, 1};
    require(AudioUnitSetProperty(au, lex480::routingProperty, kAudioUnitScope_Global, 0, &split, sizeof(split)) == noErr,
            "Set Split with Aux monitored");
    const auto bPreset = presetNumber(au);
    require(bPreset != aPreset, "A and B carry different presets for the editor test");
    pumpUI(.16);
    clickPeer(view, peer, 105, 207);
    chooseJuceMenuItem(peer, @"Cascade");
    const auto cascade = editorState();
    require(cascade.route.mode == lex480::Configuration::Cascade && cascade.route.monitor == lex480::Monitor::Main &&
            cascade.machine == 1, "Entering Cascade did not pick Main and keep the selected B editor");
    clickPeer(view, peer, 375, 207);
    chooseJuceMenuItem(peer, @"Aux · A");
    require(editorState().route.monitor == lex480::Monitor::Aux, "The editor did not monitor the A tap");
    clickPeer(view, peer, 375, 207);
    chooseJuceMenuItem(peer, @"Main · A → B");

    clickPeer(view, peer, 218, 207);
    require(editorState().machine == 0 && presetNumber(au) == aPreset && parameter(au, 19) == ownMix,
            "A button changed the selected program or lost its own Mix");
    clickPeer(view, peer, 271, 207);
    require(editorState().machine == 1 && presetNumber(au) == bPreset &&
            editorState().route.monitor == lex480::Monitor::Main, "B button changed the signal route or lost the B program");

    clickPeer(view, peer, 463, 30);
    require(parameter(au, wetID) == 99, "Global minus button did not make a one-percent step");
    clickPeer(view, peer, 603, 30);
    require(parameter(au, wetID) == 100, "Global plus button did not make a one-percent step");
    peerEvent(view, peer, NSEventTypeLeftMouseDown, 533, 30);
    peerEvent(view, peer, NSEventTypeLeftMouseDragged, 533, 90);
    peerEvent(view, peer, NSEventTypeLeftMouseUp, 533, 90);
    require(std::abs(parameter(au, wetID) - 70.0f) <= 1, "Dragging the Global Dry/Wet number did not change it");

    peerEvent(view, peer, NSEventTypeLeftMouseDown, 533, 30, 2);
    peerEvent(view, peer, NSEventTypeLeftMouseUp, 533, 30, 2);
    const auto press = [&](NSString* characters, unsigned short key) {
        auto* event = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint modifierFlags:0
            timestamp:NSProcessInfo.processInfo.systemUptime windowNumber:view.window.windowNumber context:nil
            characters:characters charactersIgnoringModifiers:characters isARepeat:NO keyCode:key];
        [peer keyDown:event];
        pumpUI(.035);
    };
    press(@"3", 20);
    press(@"7", 26);
    press(@"\r", 36);
    require(parameter(au, wetID) == 37, "Double-click and numeric entry did not set Global Dry/Wet to 37%");
    clickPeer(view, peer, 218, 207);
    require(editorState().machine == 0 && parameter(au, 19) == ownMix && parameter(au, wetID) == 37,
            "Global mix or A/B focus altered the algorithm's Mix");
    require([editorPNG(view) writeToFile:[folder stringByAppendingPathComponent:@"cascade-a.png"] atomically:YES],
            "Save Cascade with Machine A and the editable mix");
    clickPeer(view, peer, 271, 207);
    require([editorPNG(view) writeToFile:[folder stringByAppendingPathComponent:@"cascade-b.png"] atomically:YES],
            "Save Cascade with Machine B");
    std::puts("JUCE cascade: Main selected from Aux, A/B recall, full labels, 1% steps, mouse drag and numeric entry.");
}

static void auditJuce(AudioUnit au, const char* outputFolder, UInt32 version, bool masteringOnly = false) {
    require(AudioUnitInitialize(au) == noErr, "Initialize the AU for the JUCE editor");
    const auto factory = cocoaFactory(au);
    NSView* view = [factory uiViewForAudioUnit:au withSize:NSMakeSize(768, 512)];
    require(view && NSEqualSizes(view.frame.size, NSMakeSize(576, 384)), "Compact JUCE editor at 75%");
    NSView* peer = view.subviews.firstObject;
    require([NSStringFromClass(peer.class) hasPrefix:@"JUCEView_"], "Use JUCE's actual native peer");
    NSWindow* window = [[NSWindow alloc] initWithContentRect:view.frame styleMask:NSWindowStyleMaskBorderless
                                                   backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    window.alphaValue = 0;
    [window.contentView addSubview:view];
    [window orderBack:nil];
    const ScopedSyntheticHitTest hitTest(window);
    if (masteringOnly) {
        pumpUI(.16);
        clickPeer(view, peer, 134, 180);
        chooseJuceMenuItem(peer, @"9 MASTERING");
        clickPeer(view, peer, 473, 161);
        require(presetNumber(au) == 81, "Mastering key 1 recalls In/Out");
        clickPeer(view, peer, 534, 161);
        require(presetNumber(au) == 81, "Mastering key 2 is unavailable");
        clickPeer(view, peer, 595, 161);
        require(presetNumber(au) == 83, "Mastering key 3 recalls PONS Adjust");
        clickPeer(view, peer, 174, 76);
        for (NSString* title in @[@"9.1 THE IN_OUT", @"9.3 PONS ADJUST", @"9.4 MS DECODE",
                                  @"9.5 INVERT L-R", @"9.6 CHANNEL SWAP", @"9.0 PANORAMA"])
            require(menuItem((id<NSAccessibility>)peer, title) != nil, "Missing Mastering picker entry");
        require(!menuItem((id<NSAccessibility>)peer, @"9.2 STEREO ADJST"), "Picker exposes Stereo Adjust");
        [view removeFromSuperview];
        [window close];
        std::puts("Mastering picker: 9.1, 9.3, 9.4, 9.5, 9.6, 9.0. Key 2 retained 9.1.");
        return;
    }
    __block bool resizing = false;
    __block unsigned notifications = 0;
    const id observer = [NSNotificationCenter.defaultCenter addObserverForName:NSViewFrameDidChangeNotification object:view
        queue:nil usingBlock:^(NSNotification*) {
            if (resizing) return;
            resizing = true;
            ++notifications;
            [window setContentSize:view.frame.size];
            view.frame = window.contentView.bounds;
            resizing = false;
        }];
    pumpUI(.16);
    NSData* base = editorPNG(view);
    require(base.length > 10000, "The native JUCE editor draws a populated panel");
    NSString* folder = [NSString stringWithUTF8String:outputFolder];
    constexpr std::array<NSSize, 5> zoomSizes{{{461, 307}, {576, 384}, {691, 461}, {768, 512}, {960, 640}}};
    auto verifyFrame = [&](unsigned index) {
        if (!NSEqualSizes(view.frame.size, zoomSizes[index]))
            std::fprintf(stderr, "Zoom frame %g×%g, expected %g×%g\n", view.frame.size.width, view.frame.size.height,
                         zoomSizes[index].width, zoomSizes[index].height);
        require(NSEqualSizes(view.frame.size, zoomSizes[index]), "JUCE zoom changes the host frame");
        require(NSEqualRects(peer.frame, view.bounds), "The JUCE peer fills the host's available frame");
    };
    for (unsigned pass = 0; pass < 3; ++pass) {
        for (unsigned i = 2; i < zoomSizes.size(); ++i) { clickPeer(view, peer, 224, 30); verifyFrame(i); }
        for (int i = 3; i >= 0; --i) { clickPeer(view, peer, 136, 30); verifyFrame(static_cast<unsigned>(i)); }
        clickPeer(view, peer, 224, 30);
        verifyFrame(1);
        require([base isEqualToData:editorPNG(view)], "The complete frame is pixel-identical after a zoom round trip");
    }
    require(notifications >= 24, "The host sees every zoom request");
    view.frame = NSMakeRect(0, 0, 807, 415);
    require(NSEqualRects(peer.frame, view.bounds), "JUCE follows a nonproportional frame set by the host");
    NSData* wider = editorPNG(view);
    clickPeer(view, peer, 713, 79);
    require(![wider isEqualToData:editorPNG(view)], "Page controls keep their mouse hit areas after a host-driven resize");
    clickPeer(view, peer, 490, 79);
    view.frame = NSMakeRect(0, 0, 576, 384);
    pumpUI(.16);
    require([base isEqualToData:editorPNG(view)], "The complete frame returns after a host-driven resize");
    std::printf("JUCE AU 0x%x: three 75→125→60→75%% cycles and a host-driven resize, pixel-identical on return\n", version);

    pumpUI(1.0);
    const auto beforeDelay = parameter(au, 0);
    peerEvent(view, peer, NSEventTypeLeftMouseDown, 691, 379);
    peerEvent(view, peer, NSEventTypeLeftMouseDragged, 691, 323);
    peerEvent(view, peer, NSEventTypeLeftMouseUp, 691, 323);
    require(parameter(au, 0) > beforeDelay && ![base isEqualToData:editorPNG(view)], "Fader input and the painted frame still update after idle");
    const NSData* dragged = editorPNG(view);
    require(AudioUnitSetParameter(au, 0, kAudioUnitScope_Global, 0, beforeDelay, 0) == noErr, "Send a host-side parameter update");
    pumpUI(.26);
    require(![dragged isEqualToData:editorPNG(view)], "Host-side edits update the drawn JUCE fader");

    const auto beforePreset = presetNumber(au);
    clickPeer(view, peer, 534, 161);
    require(presetNumber(au) != beforePreset, "JUCE keypad recalls the physical bank slot");
    clickPeer(view, peer, 473, 161);
    require(presetNumber(au) == beforePreset, "JUCE keypad recalls Large Hall again");
    clickPeer(view, peer, 134, 180);
    chooseJuceMenuItem(peer, @"2 ROOMS");
    require(presetNumber(au) == beforePreset, "Bank preview preserves the active program");
    clickPeer(view, peer, 473, 161);
    require(presetNumber(au) != beforePreset, "The keypad uses the previewed bank");
    NSData* playing = editorPNG(view);
    clickPeer(view, peer, 174, 76);
    NSData* pickerFrame = editorPNG(view);
    require(![playing isEqualToData:pickerFrame], "The JUCE bank and program panel is drawn");
    require([pickerFrame writeToFile:[folder stringByAppendingPathComponent:@"larc-program-picker.png"] atomically:YES], "Save the JUCE program picker preview");
    const auto room = presetNumber(au);
    clickPeer(view, peer, 102, 128);
    require(presetNumber(au) == room, "Changing the highlighted bank keeps the active preset");
    clickPeer(view, peer, 315, 128);
    require(presetNumber(au) == beforePreset, "The program menu recalls the requested bank and slot");
    if (version >= 0x10a00) {
        clickPeer(view, peer, 174, 76);
        clickPeer(view, peer, 386, 106);
        chooseJuceMenuItem(peer, @"Effects", false);
        chooseJuceMenuItem(peer, @"5.8 SUDDEN STOP");
        require(presetNumber(au) == 48, "The algorithm submenu recalls the original factory slot");
        clickPeer(view, peer, 174, 76);
        clickPeer(view, peer, 386, 106);
        chooseJuceMenuItem(peer, @"Binaural Simulator", false);
        chooseJuceMenuItem(peer, @"17.0 BINAURAL SIM");
        require(presetNumber(au) == 170, "The algorithm submenu can recall a program from the last bank");
        clickPeer(view, peer, 655, 201);
        require(presetNumber(au) == 169, "The keypad follows the bank selected through the algorithm menu");
        const AUPreset hall{beforePreset, nullptr};
        require(AudioUnitSetProperty(au, kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0, &hall, sizeof(hall)) == noErr,
                "Restore Large Hall after the algorithm picker checks");
        std::puts("JUCE algorithm menu: Effects → 5.8 and Binaural Simulator → 17.0 recalled");
    }
    if (version >= 0x10b00) {
        clickPeer(view, peer, 174, 76);
        clickPeer(view, peer, 386, 106);
        chooseJuceMenuItem(peer, @"Pitch Effects", false);
        chooseJuceMenuItem(peer, @"8.3 1% UP 1% DWN");
        require(presetNumber(au) == 73, "The Pitch Effects algorithm recalls the original slot");
        const auto beforeSync = editorPNG(view);
        clickPeer(view, peer, 203, 270);
        const auto afterSync = editorPNG(view);
        require(![beforeSync isEqualToData:afterSync], "SNC takes focus on the Pitch page");
        const AUPreset hall{beforePreset, nullptr};
        require(AudioUnitSetProperty(au, kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0, &hall, sizeof(hall)) == noErr,
                "Restore Large Hall after the Pitch picker check");
        std::puts("JUCE Pitch Effects menu: 8.3 recalled, SNC focused");
    }
    require(AudioUnitSetParameter(au, 19, kAudioUnitScope_Global, 0, 90, 0) == noErr, "Set Hall Mix to 35% for the preview");
    pumpUI(.16);
    const auto dryFrame = editorPNG(view);
    clickPeer(view, peer, 702, 29);
    UInt32 kill = 0, bytes = sizeof(kill);
    require(AudioUnitGetProperty(au, lex480::killDryProperty, kAudioUnitScope_Global, 0, &kill, &bytes) == noErr && kill == 1,
            "JUCE Kill Dry activates the native AU property");
    require(parameter(au, 19) == 90 && ![dryFrame isEqualToData:editorPNG(view)], "The switch updates the paint and retains the native Mix");
    clickPeer(view, peer, 702, 29);
    require(AudioUnitGetProperty(au, lex480::killDryProperty, kAudioUnitScope_Global, 0, &kill, &bytes) == noErr && !kill,
            "JUCE Kill Dry restores the Mix display");

    require([editorPNG(view) writeToFile:[folder stringByAppendingPathComponent:@"larc-preview.png"] atomically:YES], "Save the JUCE editor preview");
    auditRoutingAndMix(au, view, peer, folder);
    [NSNotificationCenter.defaultCenter removeObserver:observer];
    [view removeFromSuperview];
    [window close];
    std::puts("JUCE native peer: fader drag after idle, host automation, Bank → Program, keypad and Kill Dry updated without reopening");
}

int main(int argc, char** argv) {
    if (argc != 2 && argc != 4) return 2;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    @autoreleasepool {
        const bool bankAudit = argc == 4 && std::strcmp(argv[1], "--banks") == 0;
        const bool dragAudit = argc == 4 && std::strcmp(argv[1], "--drag") == 0;
        const bool masteringAudit = argc == 4 && std::strcmp(argv[1], "--mastering") == 0;
        const bool juceAudit = masteringAudit || (argc == 4 && std::strcmp(argv[1], "--juce") == 0);
        const char* binaryPath = argv[bankAudit || dragAudit || juceAudit ? 2 : 1];
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        const bool installed = std::strcmp(binaryPath, "--installed") == 0;
        const OSType subtype = installed ? 'L48P' : 'T48P';
        AudioComponentDescription desc{kAudioUnitType_Effect, subtype, 'Loc4', 0, 0};
        AudioComponent component = nullptr;
        if (installed) component = AudioComponentFindNext(nullptr, &desc);
        else {
            void* image = dlopen(binaryPath, RTLD_NOW | RTLD_LOCAL);
            if (!image) { std::fprintf(stderr, "%s\n", dlerror()); return 2; }
            auto factory = reinterpret_cast<AudioComponentFactoryFunction>(dlsym(image, "Lex480ProbeFactory"));
            NSURL* binary = [NSURL fileURLWithPath:[NSString stringWithUTF8String:binaryPath]];
            NSURL* plist = [[binary.URLByDeletingLastPathComponent URLByDeletingLastPathComponent]
                            URLByAppendingPathComponent:@"Info.plist"];
            NSDictionary* info = [NSDictionary dictionaryWithContentsOfURL:plist];
            NSNumber* version = [info[@"AudioComponents"] firstObject][@"version"];
            if (factory && version)
                component = AudioComponentRegister(&desc, CFSTR("Local DSP: Program UI Test"), version.unsignedIntValue, factory);
        }
        AudioUnit au = nullptr;
        if (!component) {
            std::fprintf(stderr, "Core Audio registration is unavailable for the component\n"); return 3;
        }
        if (const auto status = AudioComponentInstanceNew(component, &au); status != noErr) {
            std::fprintf(stderr, "Core Audio could not instantiate the component (%d)\n", status); return 3;
        }
        UInt32 version = 0;
        AudioComponentGetVersion(component, &version);
        if (bankAudit || dragAudit || juceAudit) {
            int status = 0;
            try {
                if (bankAudit) auditBanks(au, argv[3], version);
                else if (dragAudit) auditDrags(au, version, static_cast<unsigned>(std::strtoul(argv[3], nullptr, 10)));
                else auditJuce(au, argv[3], version, masteringAudit);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "%s\n", error.what());
                status = 9;
            }
            AudioComponentInstanceDispose(au);
            return status;
        }
        NSString* title = argc == 4 ? [NSString stringWithUTF8String:argv[2]] : @"4.1 A PLATE";
        const auto factoryNumber = argc == 4 ? std::strtol(argv[3], nullptr, 10) : 31L;
        if (!title) return 2;
        CFArrayRef names = nullptr;
        UInt32 bytes = sizeof(names);
        if (AudioUnitGetProperty(au, kAudioUnitProperty_ParameterValueStrings, kAudioUnitScope_Global, 1, &names, &bytes) || !names)
            return 4;
        NSArray<NSString*>* expected = CFBridgingRelease(names);
        AUGenericView* view = [[AUGenericView alloc] initWithAudioUnit:au displayFlags:AUViewParametersDisplayFlag];
        view.showsExpertParameters = YES;
        [view layoutSubtreeIfNeeded];
        [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.15]];
        NSPopUpButton* button = programControl(view, expected);
        const auto position = [expected indexOfObject:title];
        if (!button || position == NSNotFound) {
            std::fprintf(stderr, "Standard Program popup missing, unit version 0x%x, %lu parameter names\n",
                         version, (unsigned long)expected.count);
            return 5;
        }
        [button selectItemAtIndex:position];
        if (![button sendAction:button.action to:button.target]) return 6;
        [[NSRunLoop mainRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.1]];
        float selected = -1;
        AUPreset preset{};
        bytes = sizeof(preset);
        if (AudioUnitGetParameter(au, 1, kAudioUnitScope_Global, 0, &selected) ||
            AudioUnitGetProperty(au, kAudioUnitProperty_PresentPreset, kAudioUnitScope_Global, 0, &preset, &bytes)) return 7;
        const bool ok = selected == static_cast<float>(position) && preset.presetNumber == factoryNumber &&
                        preset.presetName && CFEqual(preset.presetName, (__bridge CFStringRef)title);
        std::printf("AUGenericView version 0x%x, %ld entries, selected %s, Program %.0f, ROM preset %d\n",
                    version, (long)button.numberOfItems, button.titleOfSelectedItem.UTF8String, selected, (int)preset.presetNumber);
        if (preset.presetName) CFRelease(preset.presetName);
        button = nil;
        view = nil;
        AudioComponentInstanceDispose(au);
        return ok ? 0 : 8;
    }
}
