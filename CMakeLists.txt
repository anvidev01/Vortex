cmake_minimum_required(VERSION 3.20)
project(vortex CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(vortex INTERFACE)
target_include_directories(vortex INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(vortex INTERFACE -Wall -Wextra -Wpedantic)

# The engine is single-threaded per core by design, but the tests exercise the
# cross-core paths, so they need the threading runtime.
find_package(Threads REQUIRED)

file(GLOB VTX_TEST_SRC ${CMAKE_CURRENT_SOURCE_DIR}/test/*.cpp)
add_executable(vortex_tests ${VTX_TEST_SRC})
target_link_libraries(vortex_tests PRIVATE vortex Threads::Threads)
target_include_directories(vortex_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/test)

add_executable(vortex_bench ${CMAKE_CURRENT_SOURCE_DIR}/bench/bench.cpp)
target_link_libraries(vortex_bench PRIVATE vortex Threads::Threads)
target_compile_options(vortex_bench PRIVATE -O2)

enable_testing()
add_test(NAME unit COMMAND vortex_tests)

# ── Sanitizer builds. These are the Phase 3 gate, not optional extras. ──
foreach(SAN tsan asan)
  if(SAN STREQUAL "tsan")
    set(SAN_FLAGS -fsanitize=thread)
  else()
    set(SAN_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined)
  endif()
  add_executable(vortex_tests_${SAN} EXCLUDE_FROM_ALL ${VTX_TEST_SRC})
  target_link_libraries(vortex_tests_${SAN} PRIVATE vortex Threads::Threads)
  target_include_directories(vortex_tests_${SAN} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/test)
  target_compile_options(vortex_tests_${SAN} PRIVATE -O1 -g -DVTX_SANITIZED ${SAN_FLAGS})
  target_link_options(vortex_tests_${SAN} PRIVATE ${SAN_FLAGS})
endforeach()

# ── Phase 4 ingress is Linux-only and is not built elsewhere. ──
if(UNIX AND NOT APPLE)
  find_library(URING_LIB uring)
  if(URING_LIB)
    target_link_libraries(vortex INTERFACE ${URING_LIB})
    message(STATUS "vortex: io_uring ingress enabled (${URING_LIB})")
  else()
    message(STATUS "vortex: liburing not found -- Phase 4 ingress disabled")
  endif()
else()
  message(STATUS "vortex: non-Linux host -- Phase 4 ingress disabled, Phases 1-3 fully testable")
endif()
