cmake_minimum_required(VERSION 3.22)
project(Lex480AU LANGUAGES C CXX OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_OBJCXX_STANDARD 20)
set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
set(CMAKE_OBJCXX_EXTENSIONS OFF)

# The builder writes the AU bundle and its Info.plist. JUCE owns the editor
# components and their native peer, while the existing AU owns the audio unit.
set(JUCE_MODULES_ONLY ON CACHE BOOL "Use JUCE's module targets" FORCE)
add_subdirectory("${LEX480_JUCE_SOURCE}" juce EXCLUDE_FROM_ALL)
find_package(ZLIB REQUIRED)
include(factory_tables.cmake)

add_library(Lexicon480LProbe MODULE
    au_probe.cpp hsp.cpp pcode_cpu.cpp live_controller.cpp preset_browser.mm larc_editor.cpp rom_v410.cpp
    "${LEX480_STAGE}/host-specializations.cpp"
    "${LEX480_STAGE}/z80-specializations.cpp")
target_include_directories(Lexicon480LProbe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}"
    "${LEX480_GENERATED}" "${LEX480_NEUTRAL}" "${CMAKE_CURRENT_SOURCE_DIR}/../tools")
target_compile_definitions(Lexicon480LProbe PRIVATE
    LEX480_HALL_SIZE_CONTROL LEX480_FACTORY_REVERBS LEX480_PRECOMPILED_HOST
    LEX480_PRECOMPILED_Z80 LEX480_HALL_RESET_PROBE LEX480_HALL_PAGE_SEAM LEX480_EXTERNAL_ROM
    JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=0)
option(LEX480_VERB86 "Build the full instrument as NK Stuff verb86" OFF)
if(LEX480_VERB86)
    target_compile_definitions(Lexicon480LProbe PRIVATE LEX480_VERB86)
    set_target_properties(Lexicon480LProbe PROPERTIES OUTPUT_NAME verb86)
endif()
if(LEX480_EXTENDED_REVERBS)
    target_compile_definitions(Lexicon480LProbe PRIVATE LEX480_EXTENDED_REVERBS)
endif()
option(LEX480_SMOOTH_DELAY_ADDRESSES "Smooth tested delay address changes in Large Hall and Random Hall" OFF)
if(LEX480_SMOOTH_DELAY_ADDRESSES)
    target_compile_definitions(Lexicon480LProbe PRIVATE LEX480_SMOOTH_DELAY_ADDRESSES)
endif()
option(LEX480_SMOOTH_PARAMETER_STEPS "De-click live parameter edits in verb86" OFF)
if(LEX480_SMOOTH_PARAMETER_STEPS)
    target_compile_definitions(Lexicon480LProbe PRIVATE LEX480_SMOOTH_PARAMETER_STEPS)
endif()
set(LEX480_HSP_AOT_DIR "" CACHE PATH "Directory with generated HSP kernels")
if(LEX480_HSP_AOT_DIR)
    if(NOT EXISTS "${LEX480_HSP_AOT_DIR}/hsp_kernels.inc")
        message(FATAL_ERROR "Generate hsp_kernels.inc before enabling HSP AOT")
    endif()
    target_include_directories(Lexicon480LProbe PRIVATE "${LEX480_HSP_AOT_DIR}")
    target_compile_definitions(Lexicon480LProbe PRIVATE LEX480_HSP_AOT)
endif()
set_source_files_properties(preset_browser.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wall;-Wextra;-Werror")
set_source_files_properties(au_probe.cpp hsp.cpp pcode_cpu.cpp live_controller.cpp
    "${LEX480_STAGE}/host-specializations.cpp" "${LEX480_STAGE}/z80-specializations.cpp"
    PROPERTIES COMPILE_OPTIONS "-flto=thin;-Wall;-Wextra;-Werror")
option(LEX480_TRAIN_PROFILE "Instrument the native macOS build to train PGO" OFF)
if(LEX480_TRAIN_PROFILE)
    if(LEX480_ARM64_PROFILE)
        message(FATAL_ERROR "Use a separate build to train a new profile")
    endif()
    set_property(SOURCE au_probe.cpp hsp.cpp pcode_cpu.cpp live_controller.cpp APPEND PROPERTY
        COMPILE_OPTIONS -fprofile-instr-generate)
    target_link_options(Lexicon480LProbe PRIVATE -fprofile-instr-generate)
endif()
if(LEX480_ARM64_PROFILE)
    if(NOT EXISTS "${LEX480_ARM64_PROFILE}")
        message(FATAL_ERROR "Missing emulator profile ${LEX480_ARM64_PROFILE}")
    endif()
    set_property(SOURCE au_probe.cpp hsp.cpp pcode_cpu.cpp live_controller.cpp APPEND PROPERTY
        COMPILE_OPTIONS "-Xarch_arm64" "-fprofile-instr-use=${LEX480_ARM64_PROFILE}")
    set_property(SOURCE au_probe.cpp hsp.cpp pcode_cpu.cpp live_controller.cpp APPEND PROPERTY
        OBJECT_DEPENDS "${LEX480_ARM64_PROFILE}")
    # The control and mix changes invalidate only the matching AU wrapper counters.
    set_property(SOURCE au_probe.cpp APPEND PROPERTY COMPILE_OPTIONS
        "-Xarch_arm64" "-Wno-error=profile-instr-out-of-date")
endif()
target_link_libraries(Lexicon480LProbe PRIVATE juce::juce_gui_basics ZLIB::ZLIB
    "-framework AudioToolbox" "-framework AppKit" "-framework QuartzCore")
target_link_options(Lexicon480LProbe PRIVATE -flto=thin
    "LINKER:-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/au.exports")
set_property(TARGET Lexicon480LProbe APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/au.exports")
set_target_properties(Lexicon480LProbe PROPERTIES
    PREFIX "" SUFFIX "" LIBRARY_OUTPUT_DIRECTORY "${LEX480_BINARY_DIR}")
