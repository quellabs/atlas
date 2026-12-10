cmake_minimum_required(VERSION 3.20)
project(atlas C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

option(ATLAS_SANITIZE "Build with AddressSanitizer and UBSan" OFF)
option(ATLAS_FUZZ "Build the libFuzzer target (requires Clang)" OFF)

if(ATLAS_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

include(FetchContent)
set(LIBUV_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(LIBUV_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LIBUV_BUILD_BENCH OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libuv
  GIT_REPOSITORY https://github.com/libuv/libuv.git
  GIT_TAG b2f1760973bfaed11a0b8e76b321b9620f8e76f8 # v1.53.0
)
FetchContent_MakeAvailable(libuv)

add_library(atlas_net STATIC
  src/core/state.c
  src/net/frame.c
  src/net/msg.c
  src/net/session.c
  src/net/transport.c
)
target_include_directories(atlas_net PUBLIC include PRIVATE src)
target_link_libraries(atlas_net PUBLIC uv_a)
target_compile_options(atlas_net PRIVATE -Wall -Wextra -Wshadow -Wconversion)

add_executable(netload tools/netload.c)
target_link_libraries(netload PRIVATE atlas_net)
target_compile_options(netload PRIVATE -Wall -Wextra)

enable_testing()
foreach(name test_frame test_msg test_session test_transport)
  add_executable(${name} tests/${name}.c)
  target_include_directories(${name} PRIVATE src)
  target_link_libraries(${name} PRIVATE atlas_net)
  target_compile_options(${name} PRIVATE -Wall -Wextra)
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endforeach()

if(ATLAS_FUZZ)
  foreach(name frame msg)
    add_executable(fuzz_${name} tests/fuzz_${name}.c src/net/${name}.c)
    target_include_directories(fuzz_${name} PRIVATE include src)
    target_compile_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined)
  endforeach()
endif()
