cmake_minimum_required(VERSION 3.22)
project(Verb86 VERSION 1.14.1 LANGUAGES C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(LEX480_JUCE_SOURCE "" CACHE PATH "Local JUCE source checkout")
set(LEX480_SPECIALIZATIONS "" CACHE PATH "Optional directory with locally prepared host-specializations.cpp and z80-specializations.cpp")
if(NOT EXISTS "${LEX480_JUCE_SOURCE}/CMakeLists.txt")
    message(FATAL_ERROR "Set LEX480_JUCE_SOURCE to a JUCE source checkout.")
endif()
add_subdirectory("${LEX480_JUCE_SOURCE}" juce EXCLUDE_FROM_ALL)
set(LEX480_GENERATED "" CACHE PATH "Full locally audited factory catalog and generated LARC tables")
set(LEX480_RESOURCES "" CACHE PATH "Full locally prepared runtime resources")
include(../native/factory_tables.cmake)
if(NOT EXISTS "${LEX480_RESOURCES}/prepared-paths.txt")
    message(FATAL_ERROR "Set LEX480_RESOURCES to the full prepared resource directory")
endif()
add_library(lex480_engine STATIC ../native/hsp.cpp ../native/pcode_cpu.cpp ../native/live_controller.cpp ../native/rom_v410.cpp)
target_include_directories(lex480_engine PUBLIC ../native PRIVATE ../tools)
target_compile_definitions(lex480_engine PRIVATE NOMINMAX LEX480_EXTERNAL_ROM LEX480_HALL_SIZE_CONTROL
    LEX480_HALL_RESET_PROBE LEX480_HALL_PAGE_SEAM JUCE_USE_CURL=0 JUCE_WEB_BROWSER=0)
target_link_libraries(lex480_engine PRIVATE juce::juce_cryptography)
if(NOT WIN32)
    find_package(ZLIB REQUIRED)
    target_link_libraries(lex480_engine PRIVATE ZLIB::ZLIB)
endif()
if(LEX480_SPECIALIZATIONS)
    target_sources(lex480_engine PRIVATE "${LEX480_SPECIALIZATIONS}/host-specializations.cpp"
        "${LEX480_SPECIALIZATIONS}/z80-specializations.cpp")
    target_compile_definitions(lex480_engine PRIVATE LEX480_PRECOMPILED_HOST LEX480_PRECOMPILED_Z80)
endif()

juce_add_plugin(Lex480Probe
    COMPANY_NAME "NK Stuff" BUNDLE_ID "com.nkstuff.verb86"
    PLUGIN_MANUFACTURER_CODE NkSf PLUGIN_CODE Vb86
    PRODUCT_NAME "verb86" FORMATS VST3 COPY_PLUGIN_AFTER_BUILD FALSE
    VST3_AUTO_MANIFEST FALSE)
target_sources(Lex480Probe PRIVATE Plugin.cpp ../native/larc_editor.cpp)
target_include_directories(Lex480Probe PRIVATE "${LEX480_NEUTRAL}" "${LEX480_GENERATED}")
target_compile_definitions(Lex480Probe PUBLIC JUCE_FORCE_USE_LEGACY_PARAM_IDS=1)
target_compile_definitions(Lex480Probe PRIVATE LEX480_PORTABLE_FACTORY LEX480_FACTORY_REVERBS
    LEX480_HALL_SIZE_CONTROL LEX480_EXTERNAL_ROM LEX480_EXTENDED_REVERBS)
add_custom_command(TARGET Lex480Probe_VST3 POST_BUILD
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/../tools/package_verb86_resources.py"
            "${LEX480_RESOURCES}" "$<TARGET_FILE_DIR:Lex480Probe_VST3>/../Resources"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/../native/Departure-Mono-OFL.txt"
            "$<TARGET_FILE_DIR:Lex480Probe_VST3>/../Resources/Departure-Mono-OFL.txt" VERBATIM)
if(APPLE)
    add_custom_command(TARGET Lex480Probe_VST3 POST_BUILD
        COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_DIR:Lex480Probe_VST3>" VERBATIM)
endif()
target_compile_definitions(Lex480Probe PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(Lex480Probe PRIVATE lex480_engine juce::juce_audio_processors)

juce_add_console_app(Lex480Vst3Host PRODUCT_NAME "Lex480 VST3 Test Host")
target_sources(Lex480Vst3Host PRIVATE Host.cpp)
target_compile_definitions(Lex480Vst3Host PRIVATE JUCE_PLUGINHOST_VST3=1 JUCE_MODAL_LOOPS_PERMITTED=1 JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0)
target_link_libraries(Lex480Vst3Host PRIVATE juce::juce_audio_processors)
