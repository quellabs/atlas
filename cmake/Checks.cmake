# Style checks, static analysis and copy detection, before anything is compiled.
# Any finding stops the build. They rerun only when a source file has changed.
#
#   style            code style rules from CLAUDE.md (tools/check-style.py)
#   layout           clang-format, as in .clang-format (tools/format.ps1 fixes it)
#   cppcheck         bugs and suspicious code
#   clang --analyze  path-sensitive bug finding (tools/analyze.py)
#   jscpd            copied code: any clone not in .jscpd-baseline.json
#
# To silence a finding that has been checked and is wrong, put
# "// cppcheck-suppress <id>" above the line. To accept a copy on purpose, run
# "jscpd --config .jscpd.json --update-baseline". For a quick build without
# checks, configure with -DATLAS_CHECKS=OFF. A tool that is not installed is
# skipped with a warning.

set(check_dirs include src tools tests)
set(check_globs)
foreach(dir ${check_dirs})
  list(APPEND check_globs ${dir}/*.c ${dir}/*.h)
endforeach()
file(GLOB_RECURSE check_sources CONFIGURE_DEPENDS RELATIVE ${CMAKE_SOURCE_DIR} ${check_globs})
list(TRANSFORM check_sources PREPEND ${CMAKE_SOURCE_DIR}/ OUTPUT_VARIABLE check_depends)

add_custom_target(checks)

function(atlas_check name depends)
  set(stamp ${CMAKE_BINARY_DIR}/checks/${name}.stamp)
  add_custom_command(OUTPUT ${stamp}
    COMMAND ${CMAKE_COMMAND} -DNAME=${name} "-DCMD=${ARGN}" -DSTAMP=${stamp}
            -P ${CMAKE_SOURCE_DIR}/cmake/RunCheck.cmake
    DEPENDS ${check_depends} ${CMAKE_SOURCE_DIR}/cmake/RunCheck.cmake ${depends}
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMENT "Checking with ${name}"
    VERBATIM)
  add_custom_target(check-${name} DEPENDS ${stamp})
  add_dependencies(checks check-${name})
endfunction()

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_FOUND)
  set(script ${CMAKE_SOURCE_DIR}/tools/check-style.py)
  atlas_check(style ${script} ${Python3_EXECUTABLE} -I ${script} include src)
else()
  message(WARNING "Python not found: skipping the code style check")
endif()

find_program(CLANG_FORMAT clang-format HINTS "C:/Program Files/LLVM/bin")
if(CLANG_FORMAT)
  atlas_check(layout ${CMAKE_SOURCE_DIR}/.clang-format
    ${CLANG_FORMAT} --dry-run -Werror --style=file ${check_sources})
else()
  message(WARNING "clang-format not found: skipping the layout check")
endif()

find_program(CPPCHECK cppcheck)
if(CPPCHECK)
  atlas_check(cppcheck "" ${CPPCHECK}
    --enable=warning,style,performance,portability
    --std=c11 --platform=unix64 --check-level=exhaustive
    --inline-suppr --quiet --error-exitcode=1
    # A callback's parameters are fixed by the type it is stored in.
    --suppress=unusedStructMember --suppress=constParameterCallback
    -I include -I src -I tests -I third_party/regexp src tools tests)
else()
  message(WARNING "cppcheck not found: skipping it")
endif()

find_program(CLANG clang HINTS "C:/Program Files/LLVM/bin")
if(CLANG AND Python3_FOUND)
  set(flags -std=gnu11 -Iinclude -Isrc -Itests -Ithird_party/regexp)
  foreach(dep libuv-src/include llhttp-src/include yyjson-src/src mbedtls-src/include
      mbedtls-src/tf-psa-crypto/include mbedtls-src/tf-psa-crypto/drivers/builtin/include)
    list(APPEND flags -isystem ${CMAKE_BINARY_DIR}/_deps/${dep})
  endforeach()
  if(MINGW) # use GCC's system headers; clang would look for Visual Studio's
    cmake_path(GET CMAKE_C_COMPILER PARENT_PATH bin)
    cmake_path(GET bin PARENT_PATH sysroot)
    list(PREPEND flags --target=x86_64-w64-mingw32 --sysroot=${sysroot})
  endif()
  set(script ${CMAKE_SOURCE_DIR}/tools/analyze.py)
  atlas_check(clang-analyzer ${script} ${Python3_EXECUTABLE} -I ${script} ${CLANG} src tools tests -- ${flags})
else()
  message(WARNING "clang or Python not found: skipping clang's analyser")
endif()

# npm puts jscpd.cmd next to jscpd on Windows, where only the first runs. On
# other systems it is jscpd alone: WSL, which also sees Windows' folders,
# would otherwise find the .cmd, which it cannot run.
if(WIN32)
  find_program(JSCPD NAMES jscpd.cmd jscpd)
else()
  find_program(JSCPD NAMES jscpd)
endif()
if(JSCPD)
  atlas_check(jscpd "${CMAKE_SOURCE_DIR}/.jscpd.json;${CMAKE_SOURCE_DIR}/.jscpd-baseline.json"
    ${JSCPD} --config .jscpd.json)
else()
  message(WARNING "jscpd not found: copied code is not checked (npm install -g jscpd)")
endif()

# Everything links atlas_net, so nothing of ours compiles until the checks pass.
add_dependencies(atlas_net checks)
