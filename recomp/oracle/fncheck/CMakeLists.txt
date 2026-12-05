# SPDX-License-Identifier: GPL-3.0-or-later
# fncheck's builds of the lifted-side runner (runner.cpp):
#   * self-test: every AArch64 ELF listed in ${FNC_CASES} (a cmake file written by fncheck.py selftest, setting FNC_CASE_NAMES and
#     FNC_ELF_<case>) is lifted by nxrecomp and linked with the runner into fnc_<case>;
#   * a game's module: -DFNC_MODULE_LIB=<the lifted module's static library, whose NxModule is nxmod_main> links the runner with
#     a module lifted elsewhere (a game build's main) into fncheck_runner. The library is the player's own build output: it stays
#     on that PC, like the recorded cases.
cmake_minimum_required(VERSION 3.25)
project(nx_fncheck C CXX)
set(CMAKE_CXX_STANDARD 20)
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/NxRecomp.cmake")
if(FNC_MODULE_LIB)
  # Native HLE bodies under test (optional): -DFNC_REAL_HLE=<nx_hle_* names whose real definitions to link>, with
  # -DFNC_HLE_SOURCES=<the .cpp files defining them, e.g. game-build/fefw/src/fefw_hle.cpp>, and where those need them
  # -DFNC_HLE_INCLUDES=<include dirs> -DFNC_HLE_LIBS=<libraries> (fefw_hle.cpp as a whole also needs zstd and the sdk module).
  # Unlisted names keep game_stubs.cpp's stub, which runs the lifted original.
  add_executable(fncheck_runner runner.cpp game_stubs.cpp ${FNC_HLE_SOURCES})
  target_include_directories(fncheck_runner PRIVATE "${NXRECOMP_ROOT}/include" ${FNC_HLE_INCLUDES})
  target_link_libraries(fncheck_runner PRIVATE "${FNC_MODULE_LIB}" ${FNC_HLE_LIBS})
  foreach(n ${FNC_REAL_HLE})
    target_compile_definitions(fncheck_runner PRIVATE FNC_REAL_${n})
  endforeach()
  if(MSVC)
    target_compile_options(fncheck_runner PRIVATE /w /EHsc -mcx16)
  else()
    target_compile_options(fncheck_runner PRIVATE -w -mcx16)
    target_link_libraries(fncheck_runner PRIVATE pthread)
  endif()
  return()
endif()
include("${FNC_CASES}")
foreach(case ${FNC_CASE_NAMES})
  nxrecomp_add_module(fnclift_${case} INPUT "${FNC_ELF_${case}}" NAME main SHARDS 1 KIND static_elf JOBS 2)
  add_executable(fnc_${case} runner.cpp)
  target_link_libraries(fnc_${case} PRIVATE fnclift_${case})
  if(MSVC)
    target_compile_options(fnc_${case} PRIVATE /w /EHsc -mcx16)
  else()
    target_compile_options(fnc_${case} PRIVATE -w -mcx16)
    target_link_libraries(fnc_${case} PRIVATE pthread)
  endif()
endforeach()
