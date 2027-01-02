cmake_minimum_required(VERSION 3.25)
# Package version used by tools/package_release.py. Native builds may be reused.
project(N3Recomp VERSION 0.2.3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CTest)

set(N3_SDK "" CACHE PATH "Installed, verified ReXGlue 0.15.0 prefix")
if(N3_SDK)
  list(PREPEND CMAKE_PREFIX_PATH "${N3_SDK}")
  set(N3_REX_SDK_INCLUDE "${N3_SDK}/include")
endif()

add_library(n3_settings STATIC src/settings/display_trial.cpp src/settings/restart_resolution.cpp
  src/settings/file_restart_journal.cpp src/settings/resolution_profile_lock.cpp)
target_include_directories(n3_settings PUBLIC src)

if(BUILD_TESTING)
  # These tests use assertions even in a Release build.
  if(MSVC)
    add_compile_options(/UNDEBUG)
  else()
    add_compile_options(-UNDEBUG)
  endif()
  add_executable(frame_rate_policy_test tests/frame_rate_policy_test.cpp)
  target_include_directories(frame_rate_policy_test PRIVATE src/recomp)
  add_test(NAME frame_rate_policy COMMAND frame_rate_policy_test)

  add_executable(frame_rate_hooks_test tests/frame_rate_hooks_test.cpp src/recomp/frame_rate_hooks.cpp)
  target_include_directories(frame_rate_hooks_test PRIVATE src/recomp tests/fake_rex)
  set_target_properties(frame_rate_hooks_test PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
  add_test(NAME frame_rate_hooks COMMAND frame_rate_hooks_test)
  set_tests_properties(frame_rate_hooks PROPERTIES TIMEOUT 30)
  add_executable(display_trial_test tests/display_trial_test.cpp)
  target_link_libraries(display_trial_test PRIVATE n3_settings)
  add_test(NAME display_trial COMMAND display_trial_test)

  add_executable(restart_resolution_test tests/restart_resolution_test.cpp)
  target_link_libraries(restart_resolution_test PRIVATE n3_settings)
  add_test(NAME restart_resolution COMMAND restart_resolution_test)

  add_executable(file_restart_journal_test tests/file_restart_journal_test.cpp)
  target_link_libraries(file_restart_journal_test PRIVATE n3_settings)
  add_test(NAME file_restart_journal COMMAND file_restart_journal_test)

  add_executable(native_option_event_test tests/native_option_event_test.cpp
    src/recomp/native_option_event.cpp)
  target_include_directories(native_option_event_test PRIVATE src)
  add_test(NAME native_option_event COMMAND native_option_event_test)

  add_executable(xenos_video_options_test tests/xenos_video_options_test.cpp
    src/recomp/xenos_video_options.cpp src/recomp/native_option_event.cpp
    src/recomp/xex_guard.cpp third_party/sha256/sha256.cpp)
  target_include_directories(xenos_video_options_test PRIVATE third_party/sha256)
  target_link_libraries(xenos_video_options_test PRIVATE n3_settings)
  add_test(NAME xenos_video_options COMMAND xenos_video_options_test)
  if(NOT WIN32)
    # tests/block_replace.h fails the record replacement at renameat itself.
    target_link_options(file_restart_journal_test PRIVATE "LINKER:--wrap=renameat")
    target_link_options(xenos_video_options_test PRIVATE "LINKER:--wrap=renameat")
  endif()

  add_executable(xenos_window_size_test tests/xenos_window_size_test.cpp
    src/recomp/xenos_window_size.cpp)
  target_include_directories(xenos_window_size_test PRIVATE src)
  add_test(NAME xenos_window_size COMMAND xenos_window_size_test)

  add_executable(xenos_write_guard_test tests/xenos_write_guard_test.cpp)
  target_include_directories(xenos_write_guard_test PRIVATE src)
  add_test(NAME xenos_write_guard COMMAND xenos_write_guard_test)
  set_tests_properties(xenos_write_guard PROPERTIES SKIP_RETURN_CODE 77)

  add_executable(game_language_test tests/game_language_test.cpp src/recomp/game_language.cpp)
  target_include_directories(game_language_test PRIVATE src)
  add_test(NAME game_language COMMAND game_language_test)

  add_executable(player_paths_test tests/player_paths_test.cpp src/recomp/player_paths.cpp)
  target_include_directories(player_paths_test PRIVATE src)
  add_test(NAME player_paths COMMAND player_paths_test)
  add_executable(resolution_profile_lock_test tests/resolution_profile_lock_test.cpp)
  target_link_libraries(resolution_profile_lock_test PRIVATE n3_settings)
  add_test(NAME resolution_profile_lock COMMAND resolution_profile_lock_test)

  add_executable(xex_guard_test tests/xex_guard_test.cpp src/recomp/xex_guard.cpp
    third_party/sha256/sha256.cpp)
  target_include_directories(xex_guard_test PRIVATE src third_party/sha256)
  add_test(NAME xex_guard COMMAND xex_guard_test)

  # The start-up checks of the ReXGlue 0.15.0 host, with and without the strong
  # hooks, linked the way the generated code links on ELF.
  if(UNIX AND NOT APPLE)
    foreach(name host_guard host_guard_unhooked)
      add_executable(${name}_test tests/host_guard/host_guard_test.cpp tests/host_guard/generated.cpp
        templates/rexglue-host/main.cpp src/recomp/xex_guard.cpp third_party/sha256/sha256.cpp)
      target_include_directories(${name}_test PRIVATE tests/host_guard/stub src/recomp
        third_party/sha256)
      set_target_properties(${name}_test PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
      add_test(NAME ${name} COMMAND ${name}_test)
    endforeach()
    target_sources(host_guard_test PRIVATE tests/host_guard/hooks.cpp)
    target_compile_definitions(host_guard_unhooked_test PRIVATE N3_UNHOOKED)
  endif()
  # The test builds the 0.15.0 host's code, which other headers cannot compile.
  set(_n3_sdk_is_0_15 "")
  if(EXISTS "${N3_REX_SDK_INCLUDE}/rex/version.h")
    file(STRINGS "${N3_REX_SDK_INCLUDE}/rex/version.h" _n3_sdk_is_0_15
      REGEX "REXGLUE_VERSION_STRING \"0\\.15\\.0\"")
  endif()
  if(_n3_sdk_is_0_15)
    add_executable(audio_callback_fpscr_test
      tests/audio_callback_fpscr_test.cpp src/recomp/audio_callback_fpscr.cpp
      src/recomp/audio_callback_hook.cpp)
    target_include_directories(audio_callback_fpscr_test PRIVATE "${N3_REX_SDK_INCLUDE}"
      tests/generated_stub)
    add_test(NAME audio_callback_fpscr COMMAND audio_callback_fpscr_test)

    # The Vulkan backend's private headers are only in the patched SDK source tree.
    set(N3_SDK_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/local/sdk-src" CACHE PATH "Patched ReXGlue source tree")
    set(_n3_vulkan_dir "${N3_SDK_SOURCE}/src/gpu/xenos/vulkan")
    if(EXISTS "${_n3_vulkan_dir}/guest_omission.h")
      add_executable(vulkan_guest_omission_test tests/vulkan_guest_omission_test.cpp)
      target_include_directories(vulkan_guest_omission_test PRIVATE "${N3_REX_SDK_INCLUDE}" "${_n3_vulkan_dir}")
      add_test(NAME vulkan_guest_omission COMMAND vulkan_guest_omission_test)
    else()
      message(STATUS "Set N3_SDK_SOURCE to the patched SDK sources to test Vulkan guest omission")
    endif()
  else()
    message(STATUS "ReXGlue 0.15.0 headers unavailable; audio callback test not configured")
  endif()

  # The start-up of the player's program inside the SDK's own App::Init.
  if(_n3_sdk_is_0_15)
    find_package(rexglue 0.15.0 EXACT CONFIG QUIET
      PATHS "${N3_REX_SDK_INCLUDE}/.." NO_DEFAULT_PATH)
    if(TARGET rex::app)
      find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
      add_executable(xenos_host_probe tests/xenos_host_probe.cpp
        src/recomp/game_language.cpp src/recomp/xenos_window_size.cpp src/recomp/player_paths.cpp src/recomp/xenos_video_options.cpp
        src/recomp/native_option_event.cpp src/recomp/xex_guard.cpp third_party/sha256/sha256.cpp
        src/recomp/frame_rate_hooks.cpp src/recomp/xenos_video_options_hooks.cpp)
      target_include_directories(xenos_host_probe PRIVATE src src/recomp third_party/sha256
        tests/generated_stub)
      set_target_properties(xenos_host_probe PROPERTIES CXX_STANDARD 23 CXX_STANDARD_REQUIRED ON)
      if(WIN32)
        # The test copies the probe and its sibling DLLs into each private profile.
        rexglue_configure_target(xenos_host_probe)
        target_sources(xenos_host_probe PRIVATE src/recomp/n3_recomp.manifest)
      else()
        rexglue_apply_target_settings(xenos_host_probe)
      endif()
      target_link_libraries(xenos_host_probe PRIVATE n3_settings rex::app rex::kernel SDL3::SDL3)
      add_test(NAME xenos_host
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/xenos_host_test.py"
          $<TARGET_FILE:xenos_host_probe>)
    endif()
  endif()
  find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
  add_test(NAME python_tools
    COMMAND "${Python3_EXECUTABLE}" -m unittest discover -s tests -v)
  set_tests_properties(python_tools PROPERTIES
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
endif()

add_library(n3_import STATIC
  src/setup/disc.cpp src/setup/import.cpp src/setup/menu.cpp
  src/recomp/xex_guard.cpp third_party/sha256/sha256.cpp)
target_include_directories(n3_import PUBLIC src PRIVATE third_party/sha256)
target_link_libraries(n3_import PRIVATE n3_settings)

if(BUILD_TESTING)
  foreach(part disc import menu)
    add_executable(${part}_test tests/setup/${part}_test.cpp)
    target_link_libraries(${part}_test PRIVATE n3_import)
    add_test(NAME setup_${part} COMMAND ${part}_test)
  endforeach()
endif()

if(WIN32)
  enable_language(RC)
  add_executable(N3 WIN32 src/setup/win.cpp src/recomp/n3_recomp.manifest packaging/n3.rc)
  target_include_directories(N3 PRIVATE packaging)
  target_link_libraries(N3 PRIVATE comdlg32 shell32 user32 ole32 uuid)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND N3_SDK)
  find_package(SDL3 CONFIG REQUIRED PATHS "${N3_SDK}" NO_DEFAULT_PATH)
  add_executable(N3 src/setup/linux.cpp)
  target_link_libraries(N3 PRIVATE SDL3::SDL3)
  set_target_properties(N3 PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN/runtime")
  target_link_options(N3 PRIVATE "LINKER:--disable-new-dtags")
endif()
if(TARGET N3)
  target_sources(N3 PRIVATE src/setup/entry.cpp)
  target_link_libraries(N3 PRIVATE n3_import)
  if(BUILD_TESTING)
    add_test(NAME setup_entry COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/setup/entry_test.py" $<TARGET_FILE:N3>)
    if(UNIX)
      set_tests_properties(setup_entry PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:SDL3::SDL3>")
    endif()
  endif()
endif()
