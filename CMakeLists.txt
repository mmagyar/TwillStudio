cmake_minimum_required(VERSION 3.20)
project(TwillStudio VERSION 0.9.7 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(VITA)
  add_compile_definitions(_DEFAULT_SOURCE)
endif()

option(TWILL_HANDHELD "Build for a handheld: full-screen at the panel's resolution" OFF)
option(TWILL_PERF "Build the reproducible performance cases and their work counters" OFF)
# sndstation (BUILDING.md): sound, buttons and MIDI through the sndstation SDK, built from its source
# in SNDSTATION_DIR. Off unless asked for; the SDK isn't part of this repository.
option(TWILL_SNDSTATION "Build for sndstation, with its SDK (SNDSTATION_DIR)" OFF)
# Where the SDK is: -DSNDSTATION_DIR, else $SNDSTATION_DIR in the environment, else the usual
# checkouts. A leading ~ is expanded, and a folder that holds a sndstation/ tree is followed into it.
set(SNDSTATION_DIR "" CACHE PATH "The sndstation SDK's source tree")
if(TWILL_SNDSTATION)
  set(_snd_candidates)
  if(SNDSTATION_DIR)
    list(APPEND _snd_candidates "${SNDSTATION_DIR}")
  elseif(DEFINED ENV{SNDSTATION_DIR} AND NOT "$ENV{SNDSTATION_DIR}" STREQUAL "")
    list(APPEND _snd_candidates "$ENV{SNDSTATION_DIR}")
  else()
    list(APPEND _snd_candidates "$ENV{HOME}/github_sndstation/sndstation" "$ENV{HOME}/src/sndstation"
         "$ENV{HOME}/sndstation" "$ENV{HOME}/SDKs/sndstation")
  endif()
  set(_snd_found "")
  foreach(_c IN LISTS _snd_candidates)
    string(REGEX REPLACE "^~" "$ENV{HOME}" _c "${_c}")
    get_filename_component(_c "${_c}" ABSOLUTE BASE_DIR "$ENV{PWD}")
    foreach(_d "${_c}" "${_c}/sndstation")
      if(NOT _snd_found AND EXISTS "${_d}/CMakeLists.txt" AND EXISTS "${_d}/include/sndstation/audioout.h")
        set(_snd_found "${_d}")
      endif()
    endforeach()
  endforeach()
  if(NOT _snd_found)
    list(JOIN _snd_candidates "\n  " _tried)
    message(FATAL_ERROR "TWILL_SNDSTATION: no sndstation SDK in:\n  ${_tried}\nSet SNDSTATION_DIR (-D or the environment)")
  endif()
  set(SNDSTATION_DIR "${_snd_found}" CACHE PATH "The sndstation SDK's source tree" FORCE)
  message(STATUS "sndstation SDK: ${SNDSTATION_DIR}")
endif()

# Vendored macro-oscillator DSP (third_party/eurorack/README.md). TEST selects portable C over the
# module's 32-bit ARM assembly and disables its flash-based user data.
file(GLOB_RECURSE EURORACK_SOURCES CONFIGURE_DEPENDS
  third_party/eurorack/plaits/*.cc third_party/eurorack/stmlib/*.cc)
add_library(eurorack STATIC ${EURORACK_SOURCES})
target_include_directories(eurorack SYSTEM PUBLIC third_party/eurorack)
target_include_directories(eurorack PRIVATE src)
target_compile_definitions(eurorack PUBLIC TEST)
target_compile_options(eurorack PRIVATE -w)  # upstream code, built as is
# user_data.h calls printf without including stdio.h. Some compilers' headers happen to bring it
# in; Emscripten's and GCC 13's libstdc++ (Ubuntu 24.04, Debian 13) don't.
target_compile_options(eurorack PRIVATE -include cstdio)

set(PLAITS_RATE_SOURCES ${EURORACK_SOURCES})
list(FILTER PLAITS_RATE_SOURCES INCLUDE REGEX "/plaits/dsp/")
foreach(rate 24000 32000)
  add_library(plaits_${rate} STATIC ${PLAITS_RATE_SOURCES} src/engine/PlaitsDspRate.cpp)
  target_link_libraries(plaits_${rate} PUBLIC eurorack)
  target_include_directories(plaits_${rate} PRIVATE src)
  target_compile_definitions(plaits_${rate} PRIVATE PLAITS_SAMPLE_RATE=${rate})
  target_compile_options(plaits_${rate} PRIVATE -w -include ${CMAKE_CURRENT_SOURCE_DIR}/src/engine/PlaitsRate.h)
endforeach()

set_property(SOURCE src/engine/PlaitsVoice.cpp src/engine/PlaitsDspRate.cpp src/engine/Effects.cpp
  APPEND PROPERTY COMPILE_OPTIONS "$<$<CXX_COMPILER_ID:GNU>:-fno-lifetime-dse>")

# XML, for sample library presets (third_party/pugixml/README.md).
add_library(pugixml STATIC third_party/pugixml/pugixml.cpp)
target_include_directories(pugixml SYSTEM PUBLIC third_party/pugixml)
target_compile_definitions(pugixml PUBLIC PUGIXML_NO_EXCEPTIONS PUGIXML_NO_XPATH)
target_compile_options(pugixml PRIVATE -w)

# Portable core: no OS or SDL headers in here (design §4).
add_library(twill_core STATIC
  src/engine/Dispatch.cpp
  src/engine/Effects.cpp
  src/engine/Engine.cpp
  src/engine/Sample.cpp
  src/engine/PlaitsVoice.cpp
  src/engine/Resampler.cpp
  src/engine/Snapshot.cpp
  src/model/Edit.cpp
  src/model/Project.cpp
  src/model/ProjectFile.cpp
  src/model/Scale.cpp
  src/model/DsPreset.cpp
  src/model/Multisample.cpp
  src/model/SfzPreset.cpp
  src/platform/Midi.cpp
  src/app/App.cpp
  src/app/Benchmark.cpp
  src/app/BenchmarkProjects.cpp
  src/app/PresetLoader.cpp
  src/app/MidiSender.cpp
  src/app/ClockFollower.cpp
  src/app/SongNames.cpp
  src/app/ArrangementView.cpp
  src/app/DemoSong.cpp
  src/app/FactorySounds.cpp
  src/app/InstrumentView.cpp
  src/app/MixerView.cpp
  src/app/PianoRollView.cpp
  src/app/InputTracker.cpp
  src/app/Pointer.cpp
  src/app/Recorder.cpp
  src/app/AppPointer.cpp
  src/app/PianoKeys.cpp
  src/app/Paper.cpp
  src/app/Splash.cpp
  src/app/gen/logo.cpp
  src/gfx/Canvas.cpp
  src/gfx/Font.cpp
  src/gfx/gen/fonts.cpp
  src/perf/AuditWrappers.cpp
  src/perf/Counters.cpp
  src/perf/RealtimeAudit.cpp
  src/perf/RenderTrace.cpp
  ${CMAKE_BINARY_DIR}/gen/factory_data.cpp
)
target_include_directories(twill_core PUBLIC src)
# The factory kit's samples (assets/factory/), built into the binary.
file(GLOB TWILL_FACTORY_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/assets/factory/*.wav)
add_custom_command(
  OUTPUT ${CMAKE_BINARY_DIR}/gen/factory_data.cpp
  COMMAND ${CMAKE_COMMAND} -DDIR=${CMAKE_CURRENT_SOURCE_DIR}/assets/factory -DOUT=${CMAKE_BINARY_DIR}/gen/factory_data.cpp
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
  DEPENDS ${TWILL_FACTORY_FILES} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed.cmake
  COMMENT "Embedding the factory kit")
# Version.h (version, commit, build date) for the About panel, refreshed at every build.
set(TWILL_GEN_DIR "${CMAKE_BINARY_DIR}/gen")
add_custom_target(twill_version
  COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${TWILL_GEN_DIR}/Version.h
          -DVERSION=${PROJECT_VERSION} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/version.cmake
  BYPRODUCTS ${TWILL_GEN_DIR}/Version.h)
add_dependencies(twill_core twill_version)
target_include_directories(twill_core PUBLIC ${TWILL_GEN_DIR})
target_include_directories(twill_core SYSTEM PRIVATE third_party/dr_libs)
if(VITA)
  set(THREADS_PREFER_PTHREAD_FLAG TRUE)
endif()
find_package(Threads REQUIRED)
target_link_libraries(twill_core PUBLIC plaits_24000 plaits_32000 eurorack pugixml Threads::Threads)
set(TWILL_EXCEPTION_FLAG -fno-exceptions)
if(VITA)
  set(TWILL_EXCEPTION_FLAG -fexceptions)
endif()
target_compile_options(twill_core PRIVATE -Wall -Wextra ${TWILL_EXCEPTION_FLAG} -fno-rtti)
if(TWILL_PERF)
  target_compile_definitions(twill_core PUBLIC TWILL_PERF_COUNTERS=1)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_compile_definitions(twill_core PUBLIC TWILL_PERF_AUDIT_WRAPS=1)
    target_link_options(twill_core INTERFACE
      -Wl,--wrap=pthread_mutex_lock
      -Wl,--wrap=pthread_cond_wait
      -Wl,--wrap=pthread_cond_timedwait
      -Wl,--wrap=_ZNSt18condition_variable4waitERSt11unique_lockISt5mutexE
      -Wl,--wrap=nanosleep
      -Wl,--wrap=sleep
      -Wl,--wrap=usleep
      -Wl,--wrap=sem_wait
      -Wl,--wrap=malloc
      -Wl,--wrap=calloc
      -Wl,--wrap=realloc
      -Wl,--wrap=free
      -Wl,--wrap=read
      -Wl,--wrap=write
      -Wl,--wrap=open
      -Wl,--wrap=close
      -Wl,--wrap=fopen
      -Wl,--wrap=fread
      -Wl,--wrap=fwrite
      -Wl,--wrap=fclose)
  endif()
endif()

# SDL2 platform. On macOS, prefer a package manager's SDL2 (Homebrew) over any SDL2.framework
# installed in /Library/Frameworks. The web build uses Emscripten's own SDL2 port instead.
set(CMAKE_FIND_FRAMEWORK LAST)
if(VITA)
  find_package(SDL2 CONFIG REQUIRED COMPONENTS SDL2-static)
  set(TWILL_SDL2_TARGET SDL2::SDL2-static)
elseif(EMSCRIPTEN)
  add_library(sdl2_emscripten INTERFACE)
  target_compile_options(sdl2_emscripten INTERFACE -sUSE_SDL=2)
  target_link_options(sdl2_emscripten INTERFACE -sUSE_SDL=2)
  # Emscripten's stack is 64 KB unless asked; the app is written for desktop stacks (8 MB), and
  # reading a file alone takes 64 KB of it. Overflowing it corrupts memory without a word.
  add_link_options(-sSTACK_SIZE=4MB)
  set(TWILL_SDL2_TARGET sdl2_emscripten)
else()
  find_package(SDL2 CONFIG QUIET)
  if(SDL2_FOUND)
    set(TWILL_SDL2_TARGET SDL2::SDL2)
  else()
    # Cross builds: headers and library come from the sysroot (see cmake/toolchains/).
    find_path(SDL2_INCLUDE_DIR SDL.h PATH_SUFFIXES SDL2 REQUIRED)
    find_library(SDL2_LIBRARY NAMES SDL2 SDL2-2.0 REQUIRED)
    add_library(sdl2_imported UNKNOWN IMPORTED)
    set_target_properties(sdl2_imported PROPERTIES
      IMPORTED_LOCATION "${SDL2_LIBRARY}"
      INTERFACE_INCLUDE_DIRECTORIES "${SDL2_INCLUDE_DIR}")
    set(TWILL_SDL2_TARGET sdl2_imported)
  endif()
endif()

add_executable(twill
  src/platform/sdl2/main.cpp
  src/platform/sdl2/Sdl2Platform.cpp
  src/platform/sdl2/AlsaCapture.cpp
)
if(VITA)
  target_compile_definitions(eurorack PUBLIC TWILL_VITA_NEON)
  set(TWILL_VITA_UNSAFE_MATH "$<$<CONFIG:Release>:-funsafe-math-optimizations;-fno-trapping-math>")
  foreach(target eurorack plaits_24000 plaits_32000 twill_core)
    target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:-mcpu=cortex-a9;-fno-math-errno;-flto=auto>")
  endforeach()
  foreach(target eurorack plaits_24000 plaits_32000)
    target_compile_options(${target} PRIVATE "${TWILL_VITA_UNSAFE_MATH}")
  endforeach()
  set_property(SOURCE src/engine/PlaitsVoice.cpp APPEND PROPERTY COMPILE_OPTIONS "${TWILL_VITA_UNSAFE_MATH}")
  target_link_options(twill PRIVATE "$<$<CONFIG:Release>:-mcpu=cortex-a9;-flto=auto>" "-Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/cmake/vita-segments.ld")
  set_property(TARGET twill APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/cmake/vita-segments.ld")
  target_sources(twill PRIVATE src/platform/sdl2/SystemMidiNone.cpp src/platform/sdl2/OutputCompressorNone.cpp
                               src/platform/vita/Storage.cpp)
  include("${VITASDK}/share/vita.cmake" REQUIRED)
  include(cmake/vita-package.cmake)
elseif(EMSCRIPTEN)
  # The web build (web/): a page with the app in a canvas, its files kept in the browser's
  # IndexedDB, no MIDI yet. See BUILDING.md.
  target_sources(twill PRIVATE src/platform/sdl2/SystemMidiNone.cpp src/platform/sdl2/OutputCompressorNone.cpp)
  set_target_properties(twill PROPERTIES SUFFIX ".html")
  # --profiling-funcs keeps function names, so a crash in someone's browser says where it was.
  target_link_options(twill PRIVATE --profiling-funcs -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=64MB -lidbfs.js
    --pre-js ${CMAKE_CURRENT_SOURCE_DIR}/web/pre.js --shell-file ${CMAKE_CURRENT_SOURCE_DIR}/web/shell.html)
  set_property(TARGET twill APPEND PROPERTY LINK_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/web/pre.js ${CMAKE_CURRENT_SOURCE_DIR}/web/shell.html)
elseif(APPLE)
  target_sources(twill PRIVATE src/platform/sdl2/SystemMidiMac.cpp src/platform/sdl2/OutputCompressorNone.cpp)
  target_link_libraries(twill PRIVATE "-framework CoreMIDI" "-framework CoreFoundation")
else()
  target_sources(twill PRIVATE src/platform/sdl2/SystemMidiLinux.cpp src/platform/sdl2/OutputCompressorLinux.cpp)
  target_link_libraries(twill PRIVATE ${CMAKE_DL_LIBS})  # AlsaCapture loads alsa-lib when it's needed
endif()
target_link_libraries(twill PRIVATE twill_core ${TWILL_SDL2_TARGET})
if(TWILL_SNDSTATION)
  if(NOT EXISTS "${SNDSTATION_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "TWILL_SNDSTATION: no sndstation SDK in ${SNDSTATION_DIR}; set SNDSTATION_DIR")
  endif()
  # The SDK's own build, as a static library; its tests and tools aren't needed. It is built with
  # its own flags (C++20, exceptions).
  set(SNDSTATION_DEV_CONFIG OFF CACHE BOOL "" FORCE)
  add_subdirectory(${SNDSTATION_DIR} ${CMAKE_BINARY_DIR}/sndstation EXCLUDE_FROM_ALL)
  set_target_properties(sndstation PROPERTIES CXX_STANDARD 20)  # this project sets 17 for its own
  # Plugin tracks need the SDK's ClapPlayer playing into an engine of its own (process()).
  file(STRINGS "${SNDSTATION_DIR}/include/sndstation/clapplayer.h" _process REGEX "void process\\(const Event")
  if(NOT _process)
    message(FATAL_ERROR "TWILL_SNDSTATION: the SDK in ${SNDSTATION_DIR} has no ClapPlayer::process(), which "
                        "Plugin tracks play through: a newer sndstation is needed")
  endif()
  target_sources(twill PRIVATE src/platform/sndstation/SndstationPlatform.cpp
                               src/platform/sndstation/SndstationPlugins.cpp)
  target_link_libraries(twill PRIVATE sndstation::sndstation)
  target_compile_definitions(twill PRIVATE TWILL_SNDSTATION=1)
  # Plugin tracks (CLAP instruments, hosted by the SDK): sndstation builds only. Every target that
  # reads the project's types sees the same, so the core and its tests are built with it too.
  target_compile_definitions(twill_core PUBLIC TWILL_PLUGINS=1)
  set_target_properties(twill PROPERTIES CXX_STANDARD 20)
endif()
target_compile_options(twill PRIVATE -Wall -Wextra ${TWILL_EXCEPTION_FLAG} -fno-rtti)
if(NOT EMSCRIPTEN AND NOT VITA)
  # Drawing benchmark, no display needed (runs over SSH on a device).
  add_executable(twill_bench src/tools/bench.cpp)
  target_link_libraries(twill_bench PRIVATE twill_core)

  if(TWILL_PERF)
    add_executable(twill_perf tests/perf/cases.cpp)
    target_link_libraries(twill_perf PRIVATE twill_core)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      add_executable(twill_workers tests/perf/WorkerReplay.cpp
        src/engine/Dispatch.cpp src/engine/Effects.cpp src/engine/Engine.cpp src/engine/Sample.cpp
        src/engine/PlaitsVoice.cpp src/engine/Resampler.cpp src/engine/Snapshot.cpp
        src/model/Project.cpp src/model/Scale.cpp src/platform/Midi.cpp
        src/perf/Counters.cpp src/perf/RealtimeAudit.cpp src/perf/RenderTrace.cpp)
      target_include_directories(twill_workers PRIVATE src third_party/dr_libs)
      target_compile_definitions(twill_workers PRIVATE TWILL_PLUGINS=1 TWILL_PERF_COUNTERS=1)
      target_link_libraries(twill_workers PRIVATE plaits_24000 plaits_32000 eurorack Threads::Threads)
      target_link_options(twill_workers PRIVATE -Wl,--wrap=pthread_mutex_lock)
      add_dependencies(twill_perf twill_workers)
    endif()
  endif()

  # Macro-oscillator lab: renders every engine to WAV and benchmarks them (milestone M1).
  add_executable(twill_macro_lab src/tools/macro_lab.cpp)
  target_link_libraries(twill_macro_lab PRIVATE twill_core)

  # The cheat sheet's screenshots (tools/make-cheatsheet.sh), where zlib is there to write PNGs.
  find_package(ZLIB QUIET)
  if(ZLIB_FOUND)
    add_executable(twill_screens src/tools/screens.cpp)
    target_link_libraries(twill_screens PRIVATE twill_core ZLIB::ZLIB)
  endif()
endif()

# Headless tests (design §10). Run on the build machine with ctest, or copy to a device and run
# there with --golden-dir pointing at a copy of tests/golden.
if(NOT VITA)
  add_executable(twill_tests tests/tests.cpp src/platform/sdl2/AlsaCapture.cpp)
  target_link_libraries(twill_tests PRIVATE ${CMAKE_DL_LIBS})
  target_link_libraries(twill_tests PRIVATE twill_core)
  target_compile_definitions(twill_tests PRIVATE TWILL_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden")
  enable_testing()
  add_test(NAME twill_tests COMMAND twill_tests)
  if(NOT EMSCRIPTEN AND NOT CMAKE_CROSSCOMPILING)
    add_executable(twill_touch_input_tests tests/touch_input.cpp)
    target_link_libraries(twill_touch_input_tests PRIVATE twill_core ${TWILL_SDL2_TARGET})
    add_test(NAME twill_touch_input_tests COMMAND twill_touch_input_tests)
  endif()
  if(NOT EMSCRIPTEN)
    add_executable(twill_vita_storage_tests tests/vita_storage.cpp src/platform/vita/Storage.cpp)
    target_include_directories(twill_vita_storage_tests PRIVATE src)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      target_link_options(twill_vita_storage_tests PRIVATE -Wl,--wrap=fsync -Wl,--wrap=remove -Wl,--wrap=stat)
    endif()
    add_test(NAME twill_vita_storage_tests COMMAND twill_vita_storage_tests)
  endif()
  if(EMSCRIPTEN)
    # Run with Node, on the real file system (the golden files): node build/web/twill_tests.js
    target_link_options(twill_tests PRIVATE -sNODERAWFS=1 -sENVIRONMENT=node -sALLOW_MEMORY_GROWTH=1)
  endif()
endif()

if(TWILL_HANDHELD)
  target_compile_definitions(twill PRIVATE TWILL_HANDHELD=1)
endif()
