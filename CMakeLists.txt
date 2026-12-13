cmake_minimum_required(VERSION 3.24)
project(spotify_radio LANGUAGES C CXX RC)
set(SHVI_SDK "" CACHE PATH "Unpacked shvi-sdk-0.4.0")
if(NOT EXISTS "${SHVI_SDK}/sdk/cmake/ShviMod.cmake")
  message(FATAL_ERROR "SHVI_SDK must point at the unpacked ScriptHook VI SDK 0.4.0 (shvi-sdk-0.4.0.zip from "
                      "https://github.com/modpapi/scripthook-vi/releases/tag/v0.4.0); got '${SHVI_SDK}'")
endif()
include(${SHVI_SDK}/sdk/cmake/ShviMod.cmake)
# shadcn-vi (header-only): the player panel and toast are drawn with it. A sibling checkout at ../shadcn-vi is used
# when there is one; otherwise CMake downloads the pinned release.
set(SHADCN_VI_DIR ${CMAKE_SOURCE_DIR}/../shadcn-vi CACHE PATH "shadcn-vi checkout (its include/ has shadcn_vi/*.hpp)")
set(SHADCN_VI_TAG v1.0.0 CACHE STRING "shadcn-vi release to download when SHADCN_VI_DIR has no checkout")
if(EXISTS "${SHADCN_VI_DIR}/include/shadcn_vi/shadcn_vi.hpp")
  set(SR_SHADCN_VI_INCLUDE "${SHADCN_VI_DIR}/include")
  message(STATUS "shadcn-vi: ${SHADCN_VI_DIR}")
else()
  include(FetchContent)
  FetchContent_Declare(shadcn_vi
    GIT_REPOSITORY https://github.com/dazacode/shadcn-vi.git
    GIT_TAG ${SHADCN_VI_TAG}
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(shadcn_vi)
  set(SR_SHADCN_VI_INCLUDE "${shadcn_vi_SOURCE_DIR}/include")
  message(STATUS "shadcn-vi: ${SHADCN_VI_TAG} from GitHub (${shadcn_vi_SOURCE_DIR})")
endif()
enable_testing()

# The audio engine runs as its own small process (inside the game, Windows' process loopback comes back silent).
set(SR_HELPER_DIR ${CMAKE_BINARY_DIR}/helper)
add_executable(spotify_radio_audio WIN32 src/audio_host.cpp src/audio.cpp src/dsp.cpp)
set_target_properties(spotify_radio_audio PROPERTIES CXX_STANDARD 20 MSVC_RUNTIME_LIBRARY "MultiThreaded"
                      RUNTIME_OUTPUT_DIRECTORY ${SR_HELPER_DIR})
target_compile_definitions(spotify_radio_audio PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(spotify_radio_audio PRIVATE /EHsc /utf-8 /permissive- /W4 /wd4100)
target_link_libraries(spotify_radio_audio PRIVATE ole32 mmdevapi avrt shell32)

# The plugin carries the helper as a resource.
# ... and the Spotify tile (tools/make_assets.py draws it into assets/; shadcn-vi carries the panel's icons).
set(SR_RC "SPOTIFY_RADIO_AUDIO RCDATA \"${SR_HELPER_DIR}/spotify_radio_audio.exe\"\n")
foreach(img spotify_tile)
  string(TOUPPER ${img} res)
  string(APPEND SR_RC "${res} RCDATA \"${CMAKE_SOURCE_DIR}/assets/${img}.png\"\n")
endforeach()
# ... and the kanji readings for the wheel's Latin text (tools/make_kanji.py, from Unicode's Unihan)
string(APPEND SR_RC "KANJI_READINGS RCDATA \"${CMAKE_SOURCE_DIR}/assets/kanji.txt\"\n")
file(WRITE ${CMAKE_BINARY_DIR}/helper.rc "${SR_RC}")
set_source_files_properties(${CMAKE_BINARY_DIR}/helper.rc PROPERTIES OBJECT_DEPENDS ${SR_HELPER_DIR}/spotify_radio_audio.exe)
# The in-game station (src/engine/*.cpp, see THIRD_PARTY.md).
file(GLOB SR_ENGINE CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/engine/*.cpp)
shvi_add_mod(spotify_radio
  SOURCES src/main.cpp src/config.cpp src/media.cpp src/audio_client.cpp src/romanize.cpp ${SR_ENGINE} src/hud.cpp src/player_ui.cpp ${CMAKE_BINARY_DIR}/helper.rc
  LIBS windowsapp ole32)
add_dependencies(spotify_radio spotify_radio_audio)
target_compile_options(spotify_radio PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/EHsc /W4 /wd4100>)
target_include_directories(spotify_radio PRIVATE ${SR_SHADCN_VI_INCLUDE})

# Offline checks of the parts that need no game: DSP maths and config parsing.
add_executable(spotify_radio_tests tests/tests.cpp src/dsp.cpp src/config.cpp)
set_target_properties(spotify_radio_tests PROPERTIES CXX_STANDARD 20 MSVC_RUNTIME_LIBRARY "MultiThreaded")
target_compile_options(spotify_radio_tests PRIVATE /EHsc /utf-8)
add_test(NAME spotify_radio_tests COMMAND spotify_radio_tests)

# Manual probes (not tests: they need Spotify playing on this PC). media_probe prints what Windows' media controls
# report for Spotify; audio_probe runs the capture engine on a process for a few seconds.
add_executable(media_probe tests/media_probe.cpp src/media.cpp)
add_executable(audio_probe tests/audio_probe.cpp src/audio.cpp src/dsp.cpp)
foreach(probe media_probe audio_probe)
  set_target_properties(${probe} PROPERTIES CXX_STANDARD 20 MSVC_RUNTIME_LIBRARY "MultiThreaded")
  target_compile_definitions(${probe} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_compile_options(${probe} PRIVATE /EHsc /utf-8 /permissive- /W4 /wd4100)
  target_include_directories(${probe} PRIVATE ${CMAKE_SOURCE_DIR}/src)
endforeach()
target_link_libraries(media_probe PRIVATE windowsapp ole32)
target_link_libraries(audio_probe PRIVATE ole32 mmdevapi avrt shell32)
