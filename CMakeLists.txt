cmake_minimum_required(VERSION 3.22)
if(NOT DEFINED RESYNTH_BUILD)
  set(RESYNTH_BUILD 0)
endif()
project(Resynth VERSION 0.1.${RESYNTH_BUILD} LANGUAGES C CXX)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
if(MSVC)
  add_compile_definitions(_USE_MATH_DEFINES NOMINMAX)
  add_compile_options(/permissive- /utf-8 /bigobj /MP)
  set(RESYNTH_WARN /W3)
else()
  set(RESYNTH_WARN -Wall -Wextra)
endif()

add_library(resynth_engine STATIC engine/audio.cpp engine/synth.cpp engine/analyze.cpp engine/json.cpp)
target_compile_options(resynth_engine PRIVATE ${RESYNTH_WARN})

# target name differs from the plug-in's "Resynth" beyond case: Windows file names ignore case, and the two
# Visual Studio projects would overwrite each other. The program is still called resynth.
add_executable(resynth_cli cli/resynth.cpp)
set_target_properties(resynth_cli PROPERTIES OUTPUT_NAME resynth)
target_link_libraries(resynth_cli resynth_engine)
add_executable(engine_tests tests/engine_tests.cpp)
target_link_libraries(engine_tests resynth_engine)
add_executable(seedcheck tools/seedcheck.cpp)
target_link_libraries(seedcheck resynth_engine)

# ---------- plug-in (JUCE) ----------
option(RESYNTH_PLUGIN "Build the JUCE plug-in and tools" ON)
if(RESYNTH_PLUGIN)
  add_subdirectory(third_party/JUCE EXCLUDE_FROM_ALL)
  if(APPLE)
    set(RESYNTH_FORMATS AU VST3)
  else()
    set(RESYNTH_FORMATS VST3)
  endif()
  juce_add_plugin(Resynth
    COMPANY_NAME "Jackysheitan"
    COMPANY_WEBSITE "https://jackysheitan.tailbe95bb.ts.net/hub/resynth/"
    PRODUCT_NAME "RESYNTH"
    PLUGIN_MANUFACTURER_CODE Jksh
    PLUGIN_CODE Rsy1
    FORMATS ${RESYNTH_FORMATS}
    IS_SYNTH TRUE NEEDS_MIDI_INPUT TRUE NEEDS_MIDI_OUTPUT FALSE IS_MIDI_EFFECT FALSE
    VST3_CATEGORIES Instrument Synth
    AU_MAIN_TYPE kAudioUnitType_MusicDevice
    COPY_PLUGIN_AFTER_BUILD FALSE)
  target_sources(Resynth PRIVATE plugin/Processor.cpp plugin/Editor.cpp)
  target_compile_definitions(Resynth PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
  target_link_libraries(Resynth PRIVATE resynth_engine juce::juce_audio_utils juce::juce_audio_formats
    PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)

  # screenshot + smoke test of the plug-in (load a sample, analyse, play notes, save/restore state, render the window)
  juce_add_console_app(resynth_plugin_test PRODUCT_NAME "resynth_plugin_test")
  target_sources(resynth_plugin_test PRIVATE tools/plugin_test.cpp plugin/Processor.cpp plugin/Editor.cpp)
  target_compile_definitions(resynth_plugin_test PRIVATE JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_MODAL_LOOPS_PERMITTED=1
    JucePlugin_Name="RESYNTH" JucePlugin_IsSynth=1 JucePlugin_WantsMidiInput=1 JucePlugin_ProducesMidiOutput=0 JucePlugin_IsMidiEffect=0)
  target_link_libraries(resynth_plugin_test PRIVATE resynth_engine juce::juce_audio_utils juce::juce_audio_formats)
endif()
