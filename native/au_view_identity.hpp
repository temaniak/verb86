#pragma once

// Cocoa looks up these classes process-wide, including when both AUs are loaded.
#ifdef LEX480_VERB86
#define LEX480_NATIVE_VIEW NKStuffVerb86View
#define LEX480_VIEW_FACTORY NKStuffVerb86ViewFactory
#else
#define LEX480_NATIVE_VIEW Lex480JuceView
#define LEX480_VIEW_FACTORY Lex480PresetViewFactory
#endif

#define LEX480_STRINGIFY_IMPL(x) #x
#define LEX480_STRINGIFY(x) LEX480_STRINGIFY_IMPL(x)
