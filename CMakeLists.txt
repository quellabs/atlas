cmake_minimum_required(VERSION 3.20)
project(atlas VERSION 0.6.0 LANGUAGES C)
if(NOT ATLAS_RELEASE) # what this version calls itself
  set(ATLAS_RELEASE ${PROJECT_VERSION})
endif()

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

include(FetchContent) # a library that is added or changes version: update THIRD-PARTY-NOTICES
set(LIBUV_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(LIBUV_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LIBUV_BUILD_BENCH OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libuv
  GIT_REPOSITORY https://github.com/libuv/libuv.git
  GIT_TAG b2f1760973bfaed11a0b8e76b321b9620f8e76f8 # v1.53.0
)
set(LLHTTP_BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(LLHTTP_BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
FetchContent_Declare(llhttp
  GIT_REPOSITORY https://github.com/nodejs/llhttp.git
  GIT_TAG ef74aca5c673d6f682214a63ec9f5d23aff977f4 # v9.5.0
)
FetchContent_Declare(yyjson
  GIT_REPOSITORY https://github.com/ibireme/yyjson.git
  GIT_TAG 6447536015f3d600f3d65323b10976103b337ca7 # 0.13.0
)
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(TF_PSA_CRYPTO_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(MBEDTLS_USER_CONFIG_FILE ${CMAKE_SOURCE_DIR}/cmake/mbedtls_config.h CACHE FILEPATH "" FORCE)
FetchContent_Declare(mbedtls # supported until March 2029
  URL https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-4.1.2/mbedtls-4.1.2.tar.bz2
  URL_HASH SHA256=392215e5e4846df04e2f4c4516079303bd73edde837d8f3e68fb4d4d7ddf0126
)
FetchContent_MakeAvailable(libuv llhttp yyjson mbedtls)

# SQLite's regular expressions, which the constraints of services use. The file
# is vendored, as SQLite has no library of it alone: see third_party/regexp.
add_library(at_regexp STATIC third_party/regexp/regexp.c)
target_include_directories(at_regexp PUBLIC third_party/regexp)

add_library(atlas_net STATIC
  src/core/cluster.c
  src/core/lookup.c
  src/core/map.c
  src/core/snapshot.c
  src/core/state.c
  src/core/util.c
  src/core/verify.c
  src/core/view.c
  src/net/block.c
  src/net/proof.c
  src/net/cert.c
  src/net/frame.c
  src/net/instance.c
  src/net/msg.c
  src/net/program.c
  src/net/seal.c
  src/net/session.c
  src/net/tls.c
  src/net/transport.c
  src/net/aws.c
  src/net/password.c
  src/raft/log.c
  src/raft/raft.c
)
target_compile_definitions(atlas_net PRIVATE ATLAS_RELEASE="${ATLAS_RELEASE}")
target_include_directories(atlas_net PUBLIC include PRIVATE src)
target_link_libraries(atlas_net PUBLIC uv_a PRIVATE mbedtls mbedx509 yyjson)
if(WIN32)
  target_link_libraries(atlas_net PRIVATE crypt32) # the public CAs: see at_tls_load_public
endif()
target_compile_options(atlas_net PRIVATE -Wall -Wextra -Wshadow -Wconversion)

add_executable(netload tools/netload.c)
target_link_libraries(netload PRIVATE atlas_net)
target_compile_options(netload PRIVATE -Wall -Wextra)

# A peer of the end-to-end test, which sends one claim in a session.
add_executable(e2e-session tools/e2e-session.c)
target_link_libraries(e2e-session PRIVATE atlas_net)
target_include_directories(e2e-session PRIVATE src)
target_compile_options(e2e-session PRIVATE -Wall -Wextra)

# Many workers without containers, for tools/cluster-load.py.
add_executable(simworkers tools/simworkers.c)
target_link_libraries(simworkers PRIVATE atlas_net)
target_include_directories(simworkers PRIVATE src)
target_compile_options(simworkers PRIVATE -Wall -Wextra)

# The web page is part of the program.
set(web_files ${CMAKE_SOURCE_DIR}/src/web/page.html ${CMAKE_SOURCE_DIR}/src/web/page.css ${CMAKE_SOURCE_DIR}/src/web/page.js)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/web_files.c
  COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_BINARY_DIR}/web_files.c "-DFILES=${web_files}" -P ${CMAKE_SOURCE_DIR}/cmake/Embed.cmake
  DEPENDS ${web_files} ${CMAKE_SOURCE_DIR}/cmake/Embed.cmake
  VERBATIM)

# One program; src/cli/main.c runs the part that is asked for.
add_executable(atlas
  src/worker/docker/container.c
  src/worker/docker/create.c
  src/worker/docker/docker.c
  src/worker/docker/login.c
  src/worker/docker/runtime.c
  src/worker/main.c
  src/worker/masters.c
  src/worker/runtime.c
  src/worker/startup.c
  src/worker/worker.c
  src/worker/tasks/launch.c
  src/worker/tasks/output.c
  src/worker/tasks/poll.c
  src/worker/tasks/pull.c
  src/worker/tasks/stop.c
  src/worker/tasks/tasks.c
  src/worker/label.c
  src/cli/ask.c
  src/cli/config.c
  src/cli/create.c
  src/cli/current.c
  src/cli/dev.c
  src/cli/files.c
  src/cli/help.c
  src/cli/main.c
  src/cli/password.c
  src/cli/commands/accounts.c
  src/cli/commands/admin.c
  src/cli/commands/certs.c
  src/cli/commands/cluster.c
  src/cli/commands/deploy.c
  src/cli/commands/execute.c
  src/cli/commands/execution.c
  src/cli/commands/init.c
  src/cli/commands/identity.c
  src/cli/commands/look.c
  src/cli/commands/membership.c
  src/cli/commands/recover.c
  src/cli/commands/stop.c
  src/cli/commands/tail.c
  src/cli/commands/upgrade.c
  src/cli/parts.c
  src/cli/progress.c
  src/cli/settings.c
  src/core/json.c
  src/manager/client/identity.c
  src/manager/client/inbound.c
  src/manager/client/masters.c
  src/manager/client/outbound.c
  src/manager/client/start.c
  src/manager/client/upgrades.c
  src/manager/client/upstream.c
  src/manager/lines.c
  src/master/state/journal.c
  src/master/recovery/census.c
  src/master/security/accounts.c
  src/master/security/logins.c
  src/master/security/passwords.c
  src/master/api/admin.c
  src/master/api/api.c
  src/master/api/lookup.c
  src/master/api/calls.c
  src/master/api/documents.c
  src/master/api/events.c
  src/master/api/forward.c
  src/master/api/output.c
  src/master/api/page.c
  src/master/api/processes.c
  src/master/api/sessions.c
  src/master/files.c
  src/master/main.c
  src/master/master.c
  src/master/members/members.c
  src/master/members/version.c
  src/master/peers/admins.c
  src/master/peers/logs.c
  src/master/peers/managers.c
  src/master/peers/statuses.c
  src/master/peers/peers.c
  src/master/peers/watch.c
  src/master/peers/workers.c
  src/master/recovery/joining.c
  src/master/recovery/recover.c
  src/master/security/blocks.c
  src/master/security/credentials.c
  src/master/state/apply.c
  src/master/state/record.c
  src/master/state/replica.c
  src/services/edit.c
  src/services/main.c
  src/services/plan.c
  src/services/constraints.c
  src/services/spec.c
  src/services/status.c
  src/upgrade/fetch.c
  src/upgrade/install.c
  src/upgrade/keeper.c
  src/upgrade/register.c
  src/upgrade/rollout.c
  src/upgrade/updater.c
  src/web/cluster.c
  src/web/http.c
  src/web/httpc.c
  ${CMAKE_BINARY_DIR}/web_files.c
)
target_include_directories(atlas PRIVATE src)
target_link_libraries(atlas PRIVATE atlas_net llhttp_static yyjson at_regexp)
target_compile_options(atlas PRIVATE -Wall -Wextra -Wshadow)

enable_testing()
foreach(name test_aws test_block test_census test_client test_cluster test_config test_container test_execute test_files test_frame test_instance test_journal test_logins test_manager test_map test_msg test_label test_passwords test_raft test_register test_services test_session test_settings test_tls test_transport test_web)
  add_executable(${name} tests/${name}.c)
  target_include_directories(${name} PRIVATE src)
  target_link_libraries(${name} PRIVATE atlas_net)
  target_compile_options(${name} PRIVATE -Wall -Wextra)
  add_test(NAME ${name} COMMAND ${name})
  set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endforeach()

target_sources(test_census PRIVATE src/master/recovery/census.c)
target_sources(test_client PRIVATE src/core/json.c src/manager/lines.c src/manager/client/identity.c src/manager/client/inbound.c src/manager/client/masters.c src/manager/client/outbound.c src/manager/client/upstream.c src/web/http.c src/web/httpc.c)
target_link_libraries(test_client PRIVATE yyjson llhttp_static)
target_link_libraries(test_tls PRIVATE mbedx509 mbedtls)
target_sources(test_files PRIVATE src/master/files.c)
target_sources(test_journal PRIVATE src/master/state/journal.c)
target_sources(test_logins PRIVATE src/cli/files.c src/master/security/logins.c src/worker/docker/login.c)
target_link_libraries(test_logins PRIVATE yyjson)
target_sources(test_passwords PRIVATE src/master/security/passwords.c)
target_compile_definitions(test_passwords PRIVATE # the test has its own
  at_tls_load_public=test_tls_load_public at_tls_free=test_tls_free uv_getaddrinfo=test_getaddrinfo uv_freeaddrinfo=test_freeaddrinfo)
target_sources(test_manager PRIVATE src/core/json.c src/manager/lines.c)
target_sources(test_register PRIVATE src/core/json.c src/manager/lines.c src/upgrade/register.c)
target_link_libraries(test_register PRIVATE yyjson)
target_link_libraries(test_manager PRIVATE yyjson)
target_sources(test_label PRIVATE src/worker/label.c)
target_sources(test_container PRIVATE src/worker/docker/container.c)
target_sources(test_execute PRIVATE src/cli/commands/execution.c)
target_sources(test_services PRIVATE src/core/json.c src/services/constraints.c src/services/plan.c src/services/spec.c src/services/status.c src/cli/progress.c)
target_link_libraries(test_services PRIVATE yyjson at_regexp)
target_sources(test_config PRIVATE src/cli/config.c src/cli/files.c)
target_link_libraries(test_config PRIVATE yyjson)
target_sources(test_web PRIVATE src/core/json.c src/services/constraints.c src/services/edit.c src/services/spec.c src/web/cluster.c src/web/http.c)
target_link_libraries(test_web PRIVATE llhttp_static yyjson at_regexp mbedtls)
target_sources(test_settings PRIVATE src/cli/files.c src/cli/settings.c)
target_link_libraries(test_settings PRIVATE yyjson)

if(ATLAS_FUZZ)
  foreach(name frame msg)
    add_executable(fuzz_${name} tests/fuzz_${name}.c src/net/${name}.c)
    target_include_directories(fuzz_${name} PRIVATE include src)
    target_compile_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined)
  endforeach()

  # The libraries that read the input are compiled with these, so that the fuzzer
  # sees its way through them too.
  add_executable(fuzz_http tests/fuzz_http.c src/web/http.c ${llhttp_SOURCE_DIR}/src/api.c ${llhttp_SOURCE_DIR}/src/http.c ${llhttp_SOURCE_DIR}/src/llhttp.c)
  add_executable(fuzz_json tests/fuzz_json.c src/core/json.c src/core/util.c src/manager/lines.c src/services/constraints.c src/services/spec.c src/upgrade/register.c third_party/regexp/regexp.c ${yyjson_SOURCE_DIR}/src/yyjson.c)
  foreach(name http json)
    target_include_directories(fuzz_${name} PRIVATE src third_party/regexp ${llhttp_SOURCE_DIR}/include ${yyjson_SOURCE_DIR}/src)
    target_link_libraries(fuzz_${name} PRIVATE atlas_net)
    target_compile_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined)
  endforeach()
  foreach(function uv_tcp_init uv_tcp_bind uv_listen uv_accept uv_tcp_getpeername uv_read_start uv_write uv_timer_init uv_timer_start uv_timer_stop uv_close at_tls_open at_tls_free)
    target_compile_definitions(fuzz_http PRIVATE ${function}=fuzz_${function}) # the target has its own
  endforeach()
endif()

option(ATLAS_CHECKS "Check style, run static analysis and look for copies before compiling" ON)
if(ATLAS_CHECKS)
  include(cmake/Checks.cmake)
endif()
