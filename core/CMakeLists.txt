cmake_minimum_required(VERSION 3.23)
# the core alone (no window, no imshell), for a Linux host: scripts/build-core-linux
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()
project(imcode-core VERSION 0.0.1 LANGUAGES CXX)
if(WIN32) # windows.h without its min/max macros, for every target here
    add_compile_definitions(NOMINMAX)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(nlohmann_json CONFIG REQUIRED)
find_package(libssh2 CONFIG REQUIRED)
find_package(libgit2 CONFIG REQUIRED)
add_subdirectory(../external/acp-cpp acp-cpp)
add_subdirectory(../external/acp-host acp-host)

set(S ${CMAKE_CURRENT_SOURCE_DIR}/../src)
set(CORE_SOURCES ${S}/core.cpp ${S}/core_wire.cpp ${S}/core_server.cpp
                 ${S}/diff.cpp ${S}/git.cpp ${S}/git_graph.cpp ${S}/git_local.cpp ${S}/thread.cpp ${S}/history.cpp
                 ${S}/remote.cpp ${S}/store.cpp ${S}/ssh.cpp ${S}/ssh_keygen.cpp ${S}/ssh_config.cpp ${S}/keychain.cpp)
if(WIN32) # the notification-area item; the window and the core are separate programs there too
    list(APPEND CORE_SOURCES ${S}/core_dock_win.cpp)
endif()
add_executable(imcode-core ${S}/core_main.cpp ${CORE_SOURCES})
target_link_libraries(imcode-core PRIVATE acp::host
    $<IF:$<TARGET_EXISTS:libssh2::libssh2_shared>,libssh2::libssh2_shared,libssh2::libssh2_static>
    libgit2::libgit2package)
if(WIN32)
    target_link_libraries(imcode-core PRIVATE ws2_32 user32 shell32)
else()
    # runs on hosts without the compiler's runtime
    target_link_libraries(imcode-core PRIVATE anl) # httplib resolves names with getaddrinfo_a, in libanl before glibc 2.34
    target_link_options(imcode-core PRIVATE -static-libstdc++ -static-libgcc)
endif()

# the server loop on a scratch folder (tests/core_server_test.cpp): not built with the core, only with -DIMCODE_CORE_TESTS=ON
option(IMCODE_CORE_TESTS "Build the server test" OFF)
if(IMCODE_CORE_TESTS)
    add_executable(imcode-core-server-test ${CMAKE_CURRENT_SOURCE_DIR}/../tests/core_server_test.cpp ${CORE_SOURCES})
    target_compile_definitions(imcode-core-server-test PRIVATE IMCODE_STANDALONE_CORE=1)
    target_link_libraries(imcode-core-server-test PRIVATE acp::host
        $<IF:$<TARGET_EXISTS:libssh2::libssh2_shared>,libssh2::libssh2_shared,libssh2::libssh2_static>
        libgit2::libgit2package)
    if(WIN32)
        target_link_libraries(imcode-core-server-test PRIVATE ws2_32 user32 shell32)
    endif()
endif()
