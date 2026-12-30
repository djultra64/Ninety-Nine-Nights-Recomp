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
option(N3_FPS60_CONTROL "Development only: observe N3, prepared with --fps60-control" OFF)
option(N3_VULKAN_MISSION_FEED "Development only: Linux mission pose export for the Vulkan scene" OFF)
if(N3_VULKAN_MISSION_FEED)
  if(NOT N3_FPS60_CONTROL OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "N3_VULKAN_MISSION_FEED requires Linux and N3_FPS60_CONTROL")
  endif()
  target_compile_definitions(n3_recomp_common PRIVATE N3_VULKAN_MISSION_FEED=1)
endif()
option(N3_FPS60_SDK "Development only: private GPU observer, prepared with --fps60-sdk" OFF)
option(N3_VULKAN_MISSION_LIVE "Development only: live Vulkan scenes, prepared with --vulkan-mission" OFF)
set(n3_development_patches 9)
if(N3_VULKAN_MISSION_LIVE)
  if(N3_VULKAN_MISSION_FEED)
    message(FATAL_ERROR "N3_VULKAN_MISSION_LIVE excludes N3_VULKAN_MISSION_FEED")
  endif()
  if(NOT N3_FPS60_SDK OR NOT CMAKE_SYSTEM_NAME MATCHES "^(Linux|Windows)$")
    message(FATAL_ERROR "N3_VULKAN_MISSION_LIVE requires N3_FPS60_SDK on Linux or Windows")
  endif()
  set(n3_development_patches 10)
endif()
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/n3-sdk/rexglue-sdk.json" n3_sdk_pin)
string(JSON n3_patch_count LENGTH "${n3_sdk_pin}" patches)
if(N3_FPS60_SDK)
  if(NOT N3_FPS60_CONTROL OR NOT n3_patch_count EQUAL n3_development_patches)
    message(FATAL_ERROR "N3_FPS60_SDK needs --fps60-control --fps60-sdk and N3_FPS60_CONTROL, "
                        "and --vulkan-mission goes with N3_VULKAN_MISSION_LIVE")
  endif()
  string(JSON n3_frame_patch GET "${n3_sdk_pin}" patches 8 path)
  if(NOT n3_frame_patch STREQUAL "patches/rexglue-v0.15.0-n3-frame-control.patch")
    message(FATAL_ERROR "Unexpected development SDK recipe")
  endif()
  if(N3_VULKAN_MISSION_LIVE)
    string(JSON n3_mission_patch GET "${n3_sdk_pin}" patches 9 path)
    if(NOT n3_mission_patch STREQUAL "patches/rexglue-v0.15.0-n3-mission-vulkan.patch")
      message(FATAL_ERROR "Unexpected mission SDK recipe")
    endif()
  endif()
  target_compile_definitions(n3_recomp_common PUBLIC N3_FPS60_SDK=1)
  target_sources(n3_recomp_common PRIVATE src/recomp/fps60/actors.cpp src/recomp/fps60/scene.cpp)
  target_link_libraries(n3_recomp_common PUBLIC rex::gpu)
elseif(NOT n3_patch_count EQUAL 8)
  message(FATAL_ERROR "This host requires the normal eight-patch recipe")
endif()
if(N3_FPS60_CONTROL)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/fps60/guest_hooks.cpp")
    message(FATAL_ERROR "Prepare this private host with --fps60-control first")
  endif()
  target_sources(n3_recomp_common PRIVATE
    src/recomp/fps60/control.cpp
    src/recomp/fps60/guest_hooks.cpp
    src/recomp/fps60/timeline.cpp
    src/recomp/fps60/pose.cpp
    src/recomp/fps60/views.cpp
    src/recomp/fps60/submission.cpp)
  target_compile_definitions(n3_recomp_common PUBLIC N3_FPS60_CONTROL=1)
endif()
rexglue_setup_host_library(n3_recomp_common)
target_include_directories(n3_recomp_common PUBLIC src src/recomp)

if(WIN32)
  add_executable(n3_recomp WIN32 src/main.cpp n3_recomp.manifest)
else()
  add_executable(n3_recomp src/main.cpp)
endif()
rexglue_setup_target(n3_recomp)
target_link_libraries(n3_recomp PRIVATE n3_recomp_common SDL3::SDL3)

# The first scene, in a library beside the program. guest_hooks.cpp calls into it,
# which keeps it linked; the SDK's Vulkan module finds its other entry points there.
# It reads its shaders from the folder beside the program.
if(N3_VULKAN_MISSION_LIVE)
  target_compile_definitions(n3_recomp_common PRIVATE N3_VULKAN_MISSION_LIVE=1)
  target_compile_definitions(n3_recomp PRIVATE N3_VULKAN_MISSION_LIVE=1)
  foreach(name campaign_preparer campaign_preparer_sdl campaign_screen campaign_start scene_notice)
    target_sources(n3_recomp_common PRIVATE "src/recomp/${name}.cpp")
  endforeach()
  target_link_libraries(n3_recomp_common PUBLIC SDL3::SDL3)
  # The preparer goes beside the program. The key covers the very files copied, on
  # every build, so a program never takes data that another preparer made.
  set(n3_recipe_dir "${CMAKE_CURRENT_BINARY_DIR}/campaign-recipe")
  add_custom_target(n3_campaign_preparer
    COMMAND "${Python3_EXECUTABLE}" -I "${CMAKE_CURRENT_SOURCE_DIR}/campaign_recipe.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/preparer" "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/xex_guard.h"
            "${n3_recipe_dir}/n3_campaign_recipe.h" "$<TARGET_FILE_DIR:n3_recomp>/preparer"
    BYPRODUCTS "${n3_recipe_dir}/n3_campaign_recipe.h"
    VERBATIM)
  target_include_directories(n3_recomp_common PRIVATE "${n3_recipe_dir}")
  add_dependencies(n3_recomp_common n3_campaign_preparer)
  # Native movies: replaces the guest's movie draw and tells the renderer when one ends.
  target_sources(n3_recomp PRIVATE src/recomp/fps60/movie_hooks.cpp)
  target_include_directories(n3_recomp PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" src src/recomp)
  add_dependencies(n3_recomp n3_recomp_codegen)
  set(N3_BUILD_MISSION ON)
  # EXCLUDE_FROM_ALL leaves out the folder's standalone viewer.
  add_subdirectory(src/render/vulkan_scene vulkan-scene EXCLUDE_FROM_ALL)
  if(WIN32)
    set_target_properties(n3_mission_vulkan PROPERTIES
      RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
  else()
    set_target_properties(n3_mission_vulkan PROPERTIES
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
      INSTALL_RPATH "$ORIGIN" BUILD_WITH_INSTALL_RPATH ON)
  endif()
  target_link_libraries(n3_recomp_common PRIVATE n3_scene_core)
  target_link_libraries(n3_recomp PRIVATE n3_mission_vulkan)
  get_target_property(n3_spirv n3_scene_shaders N3_SPIRV_FILES)
  add_custom_target(n3_mission_shaders
    COMMAND "${CMAKE_COMMAND}" -E make_directory "$<TARGET_FILE_DIR:n3_recomp>/shaders"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${n3_spirv} "$<TARGET_FILE_DIR:n3_recomp>/shaders"
    VERBATIM)
  add_dependencies(n3_mission_shaders n3_scene_shaders)
  add_dependencies(n3_recomp n3_mission_shaders)
endif()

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
