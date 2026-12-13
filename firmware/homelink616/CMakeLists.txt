# HomeLink-616 rev A2 (v3_cw) board: reuses bl616cldk/board.c (clocks, console on GPIO34/35, flash, RF),
# adds only the HomeLink GPIO map (board_homelink.c). Lives outside the SDK tree so SDK updates stay a clean git pull.
set(BOARD_BASE_PATH ${BL_SDK_BASE}/bsp/board/bl616cldk)

sdk_add_include_directories(.)
target_sources(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/board_homelink.c)

add_subdirectory(${BOARD_BASE_PATH} bl616cldk)
