# N3 host on ReXGlue 0.15.0. tools/bootstrap_rexglue.py copies this file and
# main.cpp over the ones `rexglue init` writes into the private project.
cmake_minimum_required(VERSION 3.25)
project(n3_recomp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(N3_GENERATED_NATIVE_SCENE)
  message(FATAL_ERROR "The experimental native scene stays on ReXGlue 0.10.0")
endif()

# Only the SDK whose receipt the bootstrap checked: rexglue_ROOT, the package
# registry or an old cache entry could all name another 0.15 install.
include("${CMAKE_CURRENT_SOURCE_DIR}/n3-sdk.cmake")
set(rexglue_DIR "${N3_SDK_REXGLUE_DIR}" CACHE PATH "The verified ReXGlue SDK" FORCE)
set(SDL3_DIR "${N3_SDK_SDL3_DIR}" CACHE PATH "The verified SDK's SDL3" FORCE)
find_package(rexglue 0.15.0 EXACT REQUIRED CONFIG PATHS "${N3_SDK_PREFIX}" NO_DEFAULT_PATH)
if(NOT SDL3_DIR STREQUAL N3_SDK_SDL3_DIR)
  message(FATAL_ERROR "SDL3 was taken from ${SDL3_DIR}, not from the verified SDK")
endif()
rexglue_project(n3_recomp OUTPUT_DIR generated/default)

# The SDK's codegen step checks no hash, so check before it on every build.
add_custom_target(n3_verify_game
  COMMAND "${CMAKE_COMMAND}" "-DN3_MANIFEST=${CMAKE_CURRENT_SOURCE_DIR}/n3_recomp_manifest.toml"
          "-DN3_GUARD_HEADER=${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/xex_guard.h"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/verify_game.cmake"
  VERBATIM)
add_dependencies(n3_recomp_codegen n3_verify_game)

# Another SDK may have been installed over the prefix since the bootstrap, and a
# rebuild would take it: check the receipt again. Everything compiled here waits
# for codegen.
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
add_custom_target(n3_verify_sdk
  COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/n3-sdk/sdk_receipt.py" verify
          --sdk "${N3_SDK_PREFIX}" --pin "${CMAKE_CURRENT_SOURCE_DIR}/n3-sdk/rexglue-sdk.json"
  VERBATIM)
add_dependencies(n3_recomp_codegen n3_verify_sdk)

# OBJECT and never STATIC: an archive would drop the strong symbols that replace
# guest functions.
add_library(n3_recomp_common OBJECT
  src/recomp/audio_callback_fpscr.cpp
  src/recomp/audio_callback_hook.cpp
  src/recomp/frame_rate_hooks.cpp
  src/recomp/game_language.cpp
  src/recomp/native_option_event.cpp
  src/recomp/player_paths.cpp
  src/recomp/xenos_video_options.cpp
  src/recomp/xenos_video_options_hooks.cpp
  src/recomp/xenos_window_size.cpp
  src/recomp/xex_guard.cpp
  src/settings/file_restart_journal.cpp
  src/settings/resolution_profile_lock.cpp
  src/sha256.cpp)
rexglue_setup_host_library(n3_recomp_common)
target_include_directories(n3_recomp_common PUBLIC src src/recomp)

if(WIN32)
  add_executable(n3_recomp WIN32 src/main.cpp n3_recomp.manifest)
else()
  add_executable(n3_recomp src/main.cpp)
endif()
rexglue_setup_target(n3_recomp)
target_link_libraries(n3_recomp PRIVATE n3_recomp_common SDL3::SDL3)

# The SDL3 beside the program carries the recipe's two patches, and a launcher's
# LD_LIBRARY_PATH (Steam's has its own SDL3) must not replace it. DT_RPATH is
# searched before that variable, the default DT_RUNPATH after it. Loaded from
# here at start, this copy also answers every later request for its name.
# After rexglue_setup_target, which gives a longer path.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set_target_properties(n3_recomp PROPERTIES INSTALL_RPATH "$ORIGIN")
  target_link_options(n3_recomp PRIVATE "LINKER:--disable-new-dtags,--no-as-needed")
endif()

# Only in a project prepared with the video options.
include("${CMAKE_CURRENT_SOURCE_DIR}/video-options.cmake" OPTIONAL)
