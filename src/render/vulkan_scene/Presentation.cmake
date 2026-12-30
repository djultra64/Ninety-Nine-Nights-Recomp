# Optional wp_presentation feedback. Include after add_executable(n3_vulkan_scene).
# Without any of these tools the source builds as a stub that reports "unavailable".
target_sources(n3_vulkan_scene PRIVATE "${CMAKE_CURRENT_LIST_DIR}/presentation.cpp")

include(CheckLanguage)
check_language(C)  # The code wayland-scanner generates is C.
find_package(PkgConfig QUIET)
find_program(N3_WAYLAND_SCANNER wayland-scanner)
if(CMAKE_C_COMPILER AND PkgConfig_FOUND AND N3_WAYLAND_SCANNER)
  pkg_check_modules(N3_WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client)
  pkg_check_modules(N3_WAYLAND_PROTOCOLS QUIET wayland-protocols)
endif()
if(N3_WAYLAND_CLIENT_FOUND AND N3_WAYLAND_PROTOCOLS_FOUND)
  pkg_get_variable(n3_protocols wayland-protocols pkgdatadir)
  set(n3_presentation_xml "${n3_protocols}/stable/presentation-time/presentation-time.xml")
endif()

if(n3_presentation_xml AND EXISTS "${n3_presentation_xml}")
  enable_language(C)
  set(n3_protocol_dir "${CMAKE_CURRENT_BINARY_DIR}/protocol")
  set(n3_protocol_header "${n3_protocol_dir}/presentation-time-client-protocol.h")
  set(n3_protocol_code "${n3_protocol_dir}/presentation-time-protocol.c")
  add_custom_command(OUTPUT "${n3_protocol_header}" "${n3_protocol_code}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${n3_protocol_dir}"
    COMMAND "${N3_WAYLAND_SCANNER}" client-header "${n3_presentation_xml}" "${n3_protocol_header}"
    COMMAND "${N3_WAYLAND_SCANNER}" private-code "${n3_presentation_xml}" "${n3_protocol_code}"
    DEPENDS "${n3_presentation_xml}"
    VERBATIM)
  target_sources(n3_vulkan_scene PRIVATE "${n3_protocol_header}" "${n3_protocol_code}")
  target_include_directories(n3_vulkan_scene PRIVATE "${n3_protocol_dir}")
  target_compile_definitions(n3_vulkan_scene PRIVATE N3_HAS_WAYLAND_PRESENTATION=1)
  target_link_libraries(n3_vulkan_scene PRIVATE PkgConfig::N3_WAYLAND_CLIENT)
  message(STATUS "N3 presentation feedback: enabled")
else()
  message(STATUS "N3 presentation feedback: unavailable (optional)")
endif()
