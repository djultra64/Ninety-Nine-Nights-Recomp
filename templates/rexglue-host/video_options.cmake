# The language row and the Video page of the game's own options. The bootstrap
# adds this file with --xenos-video-options, beside the game data it staged with
# the menu that holds them.
if(NOT CMAKE_SYSTEM_NAME MATCHES "^(Linux|Windows)$")
  message(FATAL_ERROR "Xenos video options require Linux or Windows")
endif()
# The program takes the game from its data folder, beside it.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_target(n3_recomp_game
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/link_game_data.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/game-with-video-options" "$<TARGET_FILE_DIR:n3_recomp>/recompdata/game"
  VERBATIM)
add_dependencies(n3_recomp n3_recomp_game)
