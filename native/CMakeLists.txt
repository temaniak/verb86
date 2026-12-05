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
set_source_files_properties(preset_browser.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc;-Wall;-Wextra;-Werror")
set_source_files_properties(au_probe.cpp hsp.cpp pcode_cpu.cpp live_controller.cpp
    "${LEX480_STAGE}/host-specializations.cpp" "${LEX480_STAGE}/z80-specializations.cpp"
    PROPERTIES COMPILE_OPTIONS "-flto=thin;-Wall;-Wextra;-Werror")
if(LEX480_ARM64_PROFILE)
    if(NOT EXISTS "${LEX480_ARM64_PROFILE}")
        message(FATAL_ERROR "Missing emulator profile ${LEX480_ARM64_PROFILE}")
    endif()
    set_property(SOURCE au_probe.cpp hsp.cpp pcode_cpu.cpp live_controller.cpp APPEND PROPERTY
        COMPILE_OPTIONS "-Xarch_arm64" "-fprofile-instr-use=${LEX480_ARM64_PROFILE}")
    set_property(SOURCE au_probe.cpp hsp.cpp pcode_cpu.cpp live_controller.cpp APPEND PROPERTY
        OBJECT_DEPENDS "${LEX480_ARM64_PROFILE}")
endif()
target_link_libraries(Lexicon480LProbe PRIVATE juce::juce_gui_basics ZLIB::ZLIB
    "-framework AudioToolbox" "-framework AppKit" "-framework QuartzCore")
target_link_options(Lexicon480LProbe PRIVATE -flto=thin
    "LINKER:-exported_symbols_list,${CMAKE_CURRENT_SOURCE_DIR}/au.exports")
set_property(TARGET Lexicon480LProbe APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/au.exports")
set_target_properties(Lexicon480LProbe PROPERTIES
    PREFIX "" SUFFIX "" LIBRARY_OUTPUT_DIRECTORY "${LEX480_BINARY_DIR}")
