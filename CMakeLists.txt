cmake_minimum_required(VERSION 3.24)
project(pbh_rollback LANGUAGES CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "The game is x64: configure with -A x64")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Optional: game folder to copy the build into, e.g.
#   -DGAME_DIR="<steam>/steamapps/common/<game folder>"
set(GAME_DIR "" CACHE PATH "The game's install folder (post-build copy target)")

add_library(pbh_rollback SHARED
  src/dllmain.cpp
  src/core/battle_heap.cpp
  src/core/build.cpp
  src/core/config.cpp
  src/core/databp.cpp
  src/core/diagnostics.cpp
  src/core/image_dump.cpp
  src/core/log.cpp
  src/core/memory.cpp
  src/core/snapshot.cpp
  src/core/aux_heap.cpp
  src/core/crt_hold.cpp
  src/core/crt_lists.cpp
  src/core/listen_list.cpp
  src/core/data_watch.cpp
  src/core/orphans.cpp
  src/core/area_task.cpp
  src/core/crt_objs.cpp
  src/core/link_guard.cpp
  src/core/draw_guard.cpp
  src/core/net_display.cpp
  src/core/rng_watch.cpp
  src/core/setup_watch.cpp
  src/core/save_watch.cpp
  src/core/res_refs.cpp
  src/core/async_req.cpp
  src/core/world_queue.cpp
  src/core/cam_slots.cpp
  src/core/kept_objs.cpp
  src/core/app_queue.cpp
  src/core/axis_map.cpp
  src/core/fx_seek.cpp
  src/core/ko_probe.cpp
  src/core/flow_objs.cpp
  src/core/coll_world.cpp
  src/core/page_cow.cpp
  src/core/ring.cpp
  src/core/perf.cpp
  src/core/sampler.cpp
  src/core/jmc_off.cpp
  src/hooks/rerun_skip.cpp
  src/core/hooking.cpp
  src/core/module_hide.cpp
  src/core/fx_draw.cpp
  src/core/sound_once.cpp
  src/core/watch_stream.cpp
  src/core/write_watch.cpp
  src/core/sync_test.cpp
  src/core/net_probe.cpp
  src/core/steam_probe.cpp
  src/core/voice_chat.cpp
  src/core/update_check.cpp
  src/core/net_link.cpp
  src/core/net_online.cpp
  src/hooks/net_guard.cpp
  src/hooks/adapter_cache.cpp
  src/core/state_scan.cpp
  src/core/stage_info.cpp
  src/core/state_dump.cpp
  src/core/threads.cpp
  src/hooks/alloc_track.cpp
  src/hooks/world_update.cpp
  src/hooks/battle_input.cpp
  src/hooks/frame_step.cpp
  src/hooks/input_probe.cpp
  src/hooks/present.cpp
  src/proxy/dxgi_proxy.cpp
  src/proxy/dxgi.def
)
# Built as dxgi.dll: the game imports it and a stock install doesn't ship one, so Windows loads ours from the game
# folder (it forwards to the System32 copy). It hides itself from a module-list walk in-process
# (src/core/module_hide.cpp), so no external ASI loader is needed.
set_target_properties(pbh_rollback PROPERTIES OUTPUT_NAME dxgi)
target_include_directories(pbh_rollback PRIVATE src)
target_compile_definitions(pbh_rollback PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)
target_compile_options(pbh_rollback PRIVATE /W4 /permissive-)
target_link_libraries(pbh_rollback PRIVATE iphlpapi)
# The DLL records only the PDB's file name, not the build folder's path.
target_link_options(pbh_rollback PRIVATE /PDBALTPATH:dxgi.pdb)

# MinHook, kept as plain source files in third_party/minhook (commit 6c159f4 of https://github.com/TsudaKageyu/minhook).
if(NOT EXISTS ${CMAKE_SOURCE_DIR}/third_party/minhook/CMakeLists.txt)
  message(FATAL_ERROR "MinHook missing: third_party/minhook/CMakeLists.txt not found")
endif()
set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)  # make MinHook honor our static CRT setting
add_subdirectory(third_party/minhook EXCLUDE_FROM_ALL)
target_link_libraries(pbh_rollback PRIVATE minhook)
target_compile_definitions(pbh_rollback PRIVATE HAVE_MINHOOK=1)

if(GAME_DIR)
  add_custom_command(TARGET pbh_rollback POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:pbh_rollback> $<TARGET_PDB_FILE:pbh_rollback> "${GAME_DIR}"
    COMMENT "Copying dxgi.dll to ${GAME_DIR}")
endif()

# tools/bh_rollback.dev.ini mirrors the game folder's bh_rollback.ini (the one used for development runs);
# refreshed on every build.
if(GAME_DIR)
  add_custom_target(sync_dev_ini ALL
    COMMAND ${CMAKE_COMMAND} -DSRC=${GAME_DIR}/bh_rollback.ini
      -DDST=${CMAKE_SOURCE_DIR}/tools/bh_rollback.dev.ini -P ${CMAKE_SOURCE_DIR}/cmake/sync_dev_ini.cmake
    COMMENT "Syncing tools/bh_rollback.dev.ini from the game folder")
endif()

# build/package: the files a player copies into the game folder (dxgi.dll, the mod, which hides itself in-process),
# with the player settings (bh_rollback.ini: only
# rollback_mode) and the license texts (BreakHold_LICENSE.txt, BreakHold_THIRD_PARTY_NOTICES.txt). build/README.md: the player readme, next to the package (not copied into the game folder).
# build/package_ini: the development settings (bh_rollback_debug.ini, read with debug=1).
#   cmake --build build --config RelWithDebInfo --target package_mod
add_custom_target(package_mod
  COMMAND ${CMAKE_COMMAND} -E rm -rf ${CMAKE_BINARY_DIR}/package ${CMAKE_BINARY_DIR}/package_ini
  COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/package ${CMAKE_BINARY_DIR}/package_ini
  COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:pbh_rollback> ${CMAKE_SOURCE_DIR}/redist/bh_rollback.ini
    ${CMAKE_BINARY_DIR}/package
  COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/LICENSE ${CMAKE_BINARY_DIR}/package/BreakHold_LICENSE.txt
  COMMAND ${CMAKE_COMMAND} -E copy ${CMAKE_SOURCE_DIR}/THIRD_PARTY_NOTICES.txt
    ${CMAKE_BINARY_DIR}/package/BreakHold_THIRD_PARTY_NOTICES.txt
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/README.md ${CMAKE_BINARY_DIR}
  COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/redist/bh_rollback_debug.ini
    ${CMAKE_BINARY_DIR}/package_ini
  COMMENT "Collecting the install files and player settings in build/package, the readme in build, the debug settings in build/package_ini")
add_dependencies(package_mod pbh_rollback)
