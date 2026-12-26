# Runs before codegen, which runs again whenever the XEX changes: the function
# boundaries and hooks belong to one executable, the one xex_guard.h names.
#   cmake -DN3_MANIFEST=<manifest> -DN3_GUARD_HEADER=<xex_guard.h> -P verify_game.cmake
cmake_minimum_required(VERSION 3.25)

file(READ "${N3_GUARD_HEADER}" header)
if(NOT header MATCHES "kSupportedXexSha256 =[ \t\r\n]*\"([0-9a-f]+)\"")
  message(FATAL_ERROR "No supported executable hash in ${N3_GUARD_HEADER}")
endif()
set(expected "${CMAKE_MATCH_1}")

# The executable codegen reads: [entrypoint] file_path, relative to the manifest.
file(READ "${N3_MANIFEST}" manifest)
if(NOT manifest MATCHES "\n\\[entrypoint\\][ \t\r]*\nfile_path[ \t]*=[ \t]*[\"']([^\n]*)[\"'][ \t\r]*\n")
  message(FATAL_ERROR "No entrypoint file_path in ${N3_MANIFEST}")
endif()
string(REPLACE "\\\\" "\\" xex "${CMAKE_MATCH_1}")
if(NOT IS_ABSOLUTE "${xex}")
  get_filename_component(directory "${N3_MANIFEST}" DIRECTORY)
  # Not normalized: the file system resolves ".." after any link, as codegen does.
  set(xex "${directory}/${xex}")
endif()
if(NOT EXISTS "${xex}" OR IS_DIRECTORY "${xex}")
  message(FATAL_ERROR "The game executable ${xex} is missing")
endif()

file(SHA256 "${xex}" actual)
if(NOT actual STREQUAL expected)
  message(FATAL_ERROR "${xex} is not the executable this build was made for: its SHA-256 is "
                      "${actual}, not ${expected}. Prepare a new project from a supported copy.")
endif()

# Codegen loads the executable through the SDK, which applies <name>p beside it.
get_filename_component(directory "${xex}" DIRECTORY)
get_filename_component(name "${xex}" NAME)
string(TOLOWER "${name}p" patch)
# A folder name is not a pattern, so bracket what GLOB would read as one.
string(REGEX REPLACE "([[*?])" "[\\1]" pattern "${directory}")
file(GLOB siblings LIST_DIRECTORIES false RELATIVE "${directory}" "${pattern}/*")
foreach(sibling IN LISTS siblings)
  string(TOLOWER "${sibling}" lower)
  if(lower STREQUAL patch)
    message(FATAL_ERROR "${directory}/${sibling} would patch the verified executable: remove it")
  endif()
endforeach()
