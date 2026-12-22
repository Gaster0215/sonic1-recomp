cmake_minimum_required(VERSION 3.16)
project(sonic1_recomp C)
set(CMAKE_C_STANDARD 99)

set(S1_ROM "" CACHE FILEPATH "Path to YOUR Sonic the Hedgehog (1991, REV00) ROM dump (.bin/.md/.gen, 512 KiB)")
option(S1_USE_SDL "Build the windowed SDL2 front end" ON)

if(NOT S1_ROM)
  if(WIN32)
    message(STATUS "No S1_ROM given: building only the launcher (it builds the game itself).")
    set(S1_LAUNCHER_SRC launcher/launcher.c)
    if(EXISTS ${CMAKE_SOURCE_DIR}/launcher/icon.ico)
      list(APPEND S1_LAUNCHER_SRC launcher/launcher.rc)
    endif()
    add_executable(sonic1_launcher WIN32 ${S1_LAUNCHER_SRC})
    target_link_libraries(sonic1_launcher PRIVATE wininet comdlg32 user32 gdi32 winmm)
    set_target_properties(sonic1_launcher PROPERTIES OUTPUT_NAME "Sonic1Launcher")
    return()
  endif()
  message(FATAL_ERROR "Pass your ROM: cmake -DS1_ROM=/path/Sonic.bin ...")
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# The ROM is translated at build time on your machine; no game data ships with this project.
set(GEN_C ${CMAKE_BINARY_DIR}/generated_game.c)
add_custom_command(
  OUTPUT ${GEN_C}
  COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_SOURCE_DIR}/tools/recomp.py ${S1_ROM}
          -o ${GEN_C}
          --seeds ${CMAKE_SOURCE_DIR}/tools/seeds_rev00.txt
          --patches ${CMAKE_SOURCE_DIR}/tools/patches_rev00.txt
  DEPENDS ${CMAKE_SOURCE_DIR}/tools/recomp.py ${CMAKE_SOURCE_DIR}/tools/seeds_rev00.txt
          ${CMAKE_SOURCE_DIR}/tools/patches_rev00.txt ${S1_ROM}
  COMMENT "Recompiling ROM (68000 -> C)")

add_executable(sonic1 ${GEN_C} runtime/core.c runtime/vdp.c runtime/audio.c runtime/main.c)
target_include_directories(sonic1 PRIVATE runtime)
if(MSVC)
  target_compile_options(sonic1 PRIVATE /w /O2)
else()
  target_compile_options(sonic1 PRIVATE -O2 -w)
  target_link_libraries(sonic1 PRIVATE m)
endif()

if(S1_USE_SDL)
  find_package(SDL2 REQUIRED)
  target_compile_definitions(sonic1 PRIVATE USE_SDL)
  if(TARGET SDL2::SDL2)
    target_link_libraries(sonic1 PRIVATE SDL2::SDL2)
    if(TARGET SDL2::SDL2main AND WIN32)
      target_link_libraries(sonic1 PRIVATE SDL2::SDL2main)
    endif()
  else()
    target_include_directories(sonic1 PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(sonic1 PRIVATE ${SDL2_LIBRARIES})
  endif()
endif()

# Windows launcher: downloads the tools it needs, builds the game from your ROM, and starts it.
if(WIN32)
  set(S1_LAUNCHER_SRC launcher/launcher.c)
    if(EXISTS ${CMAKE_SOURCE_DIR}/launcher/icon.ico)
      list(APPEND S1_LAUNCHER_SRC launcher/launcher.rc)
    endif()
    add_executable(sonic1_launcher WIN32 ${S1_LAUNCHER_SRC})
  target_link_libraries(sonic1_launcher PRIVATE wininet comdlg32 user32 gdi32 winmm)
  set_target_properties(sonic1_launcher PROPERTIES OUTPUT_NAME "Sonic1Launcher")
endif()
