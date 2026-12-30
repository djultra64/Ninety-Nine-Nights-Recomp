cmake_minimum_required(VERSION 3.25)
project(N3VulkanScene LANGUAGES CXX)

if(NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "The Vulkan scene supports Linux and Windows.")
endif()

if(WIN32)
  # The module loads Vulkan at run time and needs only its headers to build.
  if(NOT TARGET Vulkan::Headers)
    find_path(Vulkan_INCLUDE_DIR NAMES vulkan/vulkan.h HINTS "$ENV{VULKAN_SDK}/Include" REQUIRED)
    add_library(Vulkan::Headers INTERFACE IMPORTED)
    target_include_directories(Vulkan::Headers INTERFACE "${Vulkan_INCLUDE_DIR}")
  endif()
else()
  find_package(Vulkan REQUIRED)
endif()

find_package(ZLIB REQUIRED)
find_package(SDL3 3.4 CONFIG REQUIRED)
find_program(N3_GLSLANG NAMES glslangValidator glslang HINTS "$ENV{VULKAN_SDK}/Bin" REQUIRED)

option(N3_BUILD_MISSION "Render live campaign scenes inside the game" OFF)
if(MSVC)
  set(n3_scene_warnings /W4
    $<$<CXX_COMPILER_ID:Clang>:-Wno-missing-field-initializers>)
else()
  set(n3_scene_warnings -Wall -Wextra -Wpedantic -Wno-missing-field-initializers)
endif()
set(shader_dir "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
set(stages scene.vert scene.frag shadow.vert shadow.frag ocean.frag
           compose.vert screen.frag glow.frag output.frag focus.frag)
if(N3_BUILD_MISSION)
  list(APPEND stages compose.frag glass.vert glass.frag ryvius.vert ryvius.frag volume.frag
                     extras.vert extras.frag extras_volume.frag flare.vert flare.frag
                     orb.vert orb.frag cloud.vert cloud.frag cloud_compose.frag liquid.vert liquid.frag water.frag movie.frag)
endif()
foreach(stage IN LISTS stages)
  set(output "${CMAKE_CURRENT_BINARY_DIR}/shaders/${stage}.spv")
  add_custom_command(OUTPUT "${output}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/shaders"
    COMMAND "${N3_GLSLANG}" -V --target-env vulkan1.1 "-I${shader_dir}"
            "${shader_dir}/${stage}" -o "${output}"
    DEPENDS "${shader_dir}/${stage}" "${shader_dir}/frame.glsl" "${shader_dir}/mesh.glsl"
            "${shader_dir}/flare.glsl"
    VERBATIM)
  list(APPEND scene_shaders "${output}")
endforeach()

add_custom_target(n3_scene_shaders DEPENDS ${scene_shaders})
set_property(TARGET n3_scene_shaders PROPERTY N3_SPIRV_FILES "${scene_shaders}")
add_library(n3_scene_core STATIC scene.cpp texture.cpp view.cpp motion.cpp ../../recomp/fps60/pose.cpp)
target_include_directories(n3_scene_core PUBLIC ../../recomp)
target_compile_features(n3_scene_core PUBLIC cxx_std_23)
target_compile_options(n3_scene_core PRIVATE ${n3_scene_warnings})
target_link_libraries(n3_scene_core PUBLIC ZLIB::ZLIB)
set_target_properties(n3_scene_core PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF
                      CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(n3_vulkan_scene main.cpp renderer.cpp)
  add_dependencies(n3_vulkan_scene n3_scene_shaders)
  target_compile_options(n3_vulkan_scene PRIVATE ${n3_scene_warnings})
  target_link_libraries(n3_vulkan_scene PRIVATE n3_scene_core Vulkan::Headers SDL3::SDL3)
  set_target_properties(n3_vulkan_scene PROPERTIES CXX_EXTENSIONS OFF)
  include(Presentation.cmake)
endif()

if(N3_BUILD_MISSION)
  find_package(Threads REQUIRED)
  target_sources(n3_scene_core PRIVATE battle.cpp)
  # The optional offscreen check uses exactly the renderer objects shipped in the module.
  add_library(n3_mission_draw STATIC renderer.cpp presentation.cpp)
  target_compile_options(n3_mission_draw PRIVATE ${n3_scene_warnings})
  target_link_libraries(n3_mission_draw PUBLIC n3_scene_core Vulkan::Headers SDL3::SDL3 Threads::Threads ${CMAKE_DL_LIBS})
  set_target_properties(n3_mission_draw PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS OFF
                        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
  add_executable(n3_mission_check EXCLUDE_FROM_ALL campaign_check.cpp)
  target_link_libraries(n3_mission_check PRIVATE n3_mission_draw)
  # The checker holds several complete synthetic frames on its stack.
  if(MSVC)
    target_link_options(n3_mission_check PRIVATE /STACK:8388608)
  elseif(WIN32)
    target_link_options(n3_mission_check PRIVATE LINKER:--stack,8388608)
  endif()
  add_library(n3_mission_vulkan SHARED mission.cpp composite.cpp movie.cpp movie_scene.cpp)
  add_dependencies(n3_mission_vulkan n3_scene_shaders)
  target_compile_options(n3_mission_vulkan PRIVATE ${n3_scene_warnings})
  target_link_libraries(n3_mission_vulkan PRIVATE n3_mission_draw)
  if(WIN32)
    target_sources(n3_mission_vulkan PRIVATE mission.def)
    set_target_properties(n3_mission_vulkan PROPERTIES PREFIX "")
  elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(n3_mission_vulkan PRIVATE -Wl,-z,defs)
  endif()
  set_target_properties(n3_mission_vulkan PROPERTIES CXX_EXTENSIONS OFF
                        CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
endif()
