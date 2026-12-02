cmake_minimum_required(VERSION 3.23)

# optimized unless asked otherwise: an unoptimized build (and vcpkg's debug libraries) makes git and
# the diff about 3x slower. before project(), which picks the vcpkg libraries
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_GENERATOR MATCHES "Xcode|Multi-Config|Visual Studio")
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()
project(imcode VERSION 0.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(nlohmann_json CONFIG REQUIRED)
find_package(libssh2 CONFIG REQUIRED)
find_package(ZLIB REQUIRED) # the embedded cores are stored gzip-compressed
set(IMCODE_SSH $<IF:$<TARGET_EXISTS:libssh2::libssh2_shared>,libssh2::libssh2_shared,libssh2::libssh2_static>)
# git for projects on this machine (remote ones run git on their host)
find_package(libgit2 CONFIG REQUIRED)
list(APPEND IMCODE_SSH libgit2::libgit2package)
if(APPLE) # the keychain, for ssh passwords and passphrases
    list(APPEND IMCODE_SSH "-framework Security" "-framework CoreFoundation")
    if(IOS) # libgit2 and httplib resolve hosts through CFNetwork; the png and image code draws with CoreGraphics
        list(APPEND IMCODE_SSH "-framework CFNetwork" "-framework CoreGraphics")
    endif()
endif()

# libghostty-vt 1.0.0 (terminal emulation). apple: the official prebuilt static library.
# elsewhere there is none: its release source, whose own cmake runs `zig build` (zig >= 0.17)
# and defines the same ghostty-vt-static target. hashes from the release's SHA256SUMS
include(FetchContent)
set(GHOSTTY_VT_RELEASE https://release.files.ghostty.org/libghostty-vt/1.0.0)
if(APPLE)
    FetchContent_Declare(ghostty_vt URL ${GHOSTTY_VT_RELEASE}/ghostty-vt-1.0.0.xcframework.zip
        URL_HASH SHA256=2c32b7409b2b6c2ef6cfd606526de357762ad458bdc27134ad074e86506a8bc2)
    FetchContent_MakeAvailable(ghostty_vt)
    # the slice of the platform being built
    if(IOS AND NOT CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
        set(GHOSTTY_SLICE ios-arm64)
    elseif(IOS)
        set(GHOSTTY_SLICE ios-arm64-simulator)
    else()
        set(GHOSTTY_SLICE macos-arm64_x86_64)
    endif()
    file(GLOB GHOSTTY_LIB_PATH ${ghostty_vt_SOURCE_DIR}/${GHOSTTY_SLICE}/*.a)
    get_filename_component(GHOSTTY_LIB ${GHOSTTY_LIB_PATH} NAME)
    add_library(ghostty-vt-static STATIC IMPORTED)
    set_target_properties(ghostty-vt-static PROPERTIES
        IMPORTED_LOCATION ${ghostty_vt_SOURCE_DIR}/${GHOSTTY_SLICE}/${GHOSTTY_LIB}
        INTERFACE_INCLUDE_DIRECTORIES ${ghostty_vt_SOURCE_DIR}/${GHOSTTY_SLICE}/Headers
        INTERFACE_COMPILE_DEFINITIONS GHOSTTY_STATIC)
else()
    FetchContent_Declare(ghostty_vt URL ${GHOSTTY_VT_RELEASE}/libghostty-vt-1.0.0.tar.gz
        URL_HASH SHA256=4a6ef758be721923e1969e7b81b443dcc92d8dd3fb5a39600c03a8817a753676)
    # its versions given, not read from git: inside our checkout git describe finds our tag and its build panics
    set(GHOSTTY_ZIG_BUILD_FLAGS "-Dversion-string=1.4.1;-Dlib-version-string=1.0.0" CACHE STRING "" FORCE)
    FetchContent_MakeAvailable(ghostty_vt)
endif()

# dear imgui and imgui_rich_md are imshell's submodules (git submodule update --init
# --recursive). imgui's core is compiled here, once; imshell only adds the backends it uses
if(WIN32) # windows.h without its min/max macros, for every target here
    add_compile_definitions(NOMINMAX)
    list(APPEND IMCODE_SSH ws2_32)
endif()
# auto-update through imshell's updater (packaging turns it on); an empty feed leaves it off.
# macos reads its feed and key from Info.plist, which imshell_app writes
option(IMCODE_UPDATER "Auto-update" OFF)
set(IMCODE_APPCAST_URL "" CACHE STRING "macos and windows: the sparkle appcast")
set(IMCODE_UPDATE_KEY "" CACHE STRING "macos and windows: the appcast's ed25519 public key (base64)")
set(IMCODE_MANIFEST_URL "" CACHE STRING "linux: the json manifest")
if(IMCODE_UPDATER)
    set(IMSHELL_UPDATER ON CACHE BOOL "" FORCE) # before imshell reads it
endif()
add_subdirectory(external/imshell)
option(IMCODE_BUILD_TESTS "Build the tests" OFF)
if(IMCODE_BUILD_TESTS)
    set(ACP_BUILD_EXAMPLES ON CACHE BOOL "" FORCE) # the echo agent
    set(ACP_HOST_BUILD_TESTS ON CACHE BOOL "" FORCE)
endif()
add_subdirectory(external/acp-cpp)
add_subdirectory(external/acp-host)
if(IOS) # no SecTrustCopyAnchorCertificates on ios
    target_compile_definitions(acp_host PRIVATE CPPHTTPLIB_DISABLE_MACOSX_AUTOMATIC_ROOT_CERTIFICATES)
endif()
file(GLOB IMGUI_CORE ${IMSHELL_IMGUI_DIR}/imgui*.cpp)
imshell_embed_fonts(${CMAKE_CURRENT_SOURCE_DIR}/assets/fonts)
imshell_embed_images(${CMAKE_CURRENT_SOURCE_DIR}/assets/images) # none yet: both lookups must exist

add_executable(imcode src/main.cpp src/paste.cpp src/onboarding.cpp src/palette.cpp src/sidebar.cpp src/thread_view.cpp src/core.cpp src/core_wire.cpp src/core_server.cpp src/core_client.cpp src/core_link.cpp src/remote_core.cpp
               src/notify.cpp src/headless.cpp
               src/history.cpp src/diff.cpp src/git.cpp src/git_graph.cpp src/git_local.cpp src/thread.cpp src/remote.cpp src/store.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp
               src/terminal.cpp src/terminal_view.cpp src/files_view.cpp src/changes_view.cpp src/graph_view.cpp src/log_view.cpp src/syntax.cpp
               ${EMBEDDED_FONTS_FILE} ${EMBEDDED_IMAGES_FILE} ${IMGUI_CORE})
target_include_directories(imcode PRIVATE external/IconFontCppHeaders)
# watching folders: in process on macos (FSEvents), and on another machine through imcode-helper, a
# small program built here, embedded in the app (cmake/embed_helper.cmake) and uploaded over ssh
set(IMCODE_HELPER_IN "")
set(IMCODE_HELPER_DEP "")
if(APPLE AND NOT IOS)
    add_executable(imcode-helper src/watch_helper.cpp src/watch.cpp)
    target_link_libraries(imcode-helper PRIVATE "-framework CoreServices")
    set(IMCODE_HELPER_IN $<TARGET_FILE:imcode-helper>)
    set(IMCODE_HELPER_DEP imcode-helper)
    target_link_libraries(imcode PRIVATE "-framework CoreServices")
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # inotify, in plain c: this machine runs it as a child, a linux host builds the same file (below)
    enable_language(C)
    add_executable(imcode-helper src/helper_linux.c)
    set(IMCODE_HELPER_IN $<TARGET_FILE:imcode-helper>)
    set(IMCODE_HELPER_DEP imcode-helper)
endif()
# the core for macOS hosts: the same sources as core/CMakeLists.txt, built here with the app's libraries, stripped
# and ad-hoc signed (Apple silicon will not run an unsigned binary), then embedded like the Linux ones
if(APPLE AND NOT IOS)
    set(CORE_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_executable(imcode-core ${CORE_SRC}/core_main.cpp ${CORE_SRC}/core.cpp ${CORE_SRC}/core_wire.cpp ${CORE_SRC}/core_server.cpp
                   ${CORE_SRC}/diff.cpp ${CORE_SRC}/git.cpp ${CORE_SRC}/git_graph.cpp ${CORE_SRC}/git_local.cpp ${CORE_SRC}/thread.cpp ${CORE_SRC}/history.cpp
                   ${CORE_SRC}/remote.cpp ${CORE_SRC}/store.cpp ${CORE_SRC}/ssh.cpp ${CORE_SRC}/ssh_keygen.cpp ${CORE_SRC}/ssh_config.cpp ${CORE_SRC}/keychain.cpp)
    target_compile_definitions(imcode-core PRIVATE IMCODE_STANDALONE_CORE=1)
    target_link_libraries(imcode-core PRIVATE acp::host ${IMCODE_SSH})
    add_custom_command(TARGET imcode-core POST_BUILD
        COMMAND strip -x $<TARGET_FILE:imcode-core> COMMAND codesign --force -s - $<TARGET_FILE:imcode-core> VERBATIM)
    set(IMCODE_CORE_DARWIN_IN $<TARGET_FILE:imcode-core>)
    set(IMCODE_CORE_DARWIN_DEP imcode-core)
endif()
# the core for Windows: the same sources, with the notification-area item (src/core_dock_win.cpp). the window spawns
# itself as the core (imcode.exe --core); this one is for a machine or a script that has no window
if(WIN32)
    set(CORE_SRC ${CMAKE_CURRENT_SOURCE_DIR}/src)
    add_executable(imcode-core ${CORE_SRC}/core_main.cpp ${CORE_SRC}/core_dock_win.cpp ${CORE_SRC}/core.cpp ${CORE_SRC}/core_wire.cpp ${CORE_SRC}/core_server.cpp
                   ${CORE_SRC}/diff.cpp ${CORE_SRC}/git.cpp ${CORE_SRC}/git_graph.cpp ${CORE_SRC}/git_local.cpp ${CORE_SRC}/thread.cpp ${CORE_SRC}/history.cpp
                   ${CORE_SRC}/remote.cpp ${CORE_SRC}/store.cpp ${CORE_SRC}/ssh.cpp ${CORE_SRC}/ssh_keygen.cpp ${CORE_SRC}/ssh_config.cpp ${CORE_SRC}/keychain.cpp)
    target_compile_definitions(imcode-core PRIVATE IMCODE_STANDALONE_CORE=1)
    target_link_libraries(imcode-core PRIVATE acp::host ${IMCODE_SSH} user32 shell32)
    target_sources(imcode PRIVATE src/core_dock_win.cpp)
    target_link_libraries(imcode PRIVATE user32 shell32)
endif()
# the core for Linux hosts (scripts/build-core-linux): put there over ssh. none built: those machines keep running
# their threads from this one
set(IMCODE_CORE_LINUX_ARM64 "${CMAKE_CURRENT_SOURCE_DIR}/build-core-linux/imcode-core-aarch64" CACHE FILEPATH "")
set(IMCODE_CORE_LINUX_X64 "${CMAKE_CURRENT_SOURCE_DIR}/build-core-linux/imcode-core-x86_64" CACHE FILEPATH "")
foreach(arch ARM64 X64)
    if(IOS OR NOT EXISTS "${IMCODE_CORE_LINUX_${arch}}") # a phone does not put cores on machines
        set(IMCODE_CORE_LINUX_${arch} "")
    endif()
endforeach()
foreach(embed "helper_bytes|kHelperBytes|${IMCODE_HELPER_IN}|${IMCODE_HELPER_DEP}"
              "helper_source|kHelperSource|${CMAKE_CURRENT_SOURCE_DIR}/src/helper_linux.c|"
              "core_linux_arm64|kCoreLinuxArm64|${IMCODE_CORE_LINUX_ARM64}||1"
              "core_linux_x64|kCoreLinuxX64|${IMCODE_CORE_LINUX_X64}||1"
              "core_darwin_arm64|kCoreDarwinArm64|${IMCODE_CORE_DARWIN_IN}|${IMCODE_CORE_DARWIN_DEP}|1")
    string(REPLACE "|" ";" embed "${embed}")
    list(GET embed 0 file)
    list(GET embed 1 symbol)
    list(GET embed 2 input)
    list(GET embed 3 dep)
    list(LENGTH embed embedLength)
    set(gzip 0)
    if(embedLength GREATER 4)
        list(GET embed 4 gzip) # the cores are stored compressed: about a third of the size
    endif()
    add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/${file}.cpp
        COMMAND ${CMAKE_COMMAND} "-DIN=${input}" "-DOUT=${CMAKE_BINARY_DIR}/${file}.cpp" "-DNAME=${symbol}" "-DGZIP=${gzip}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_helper.cmake
        DEPENDS ${dep} ${input} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_helper.cmake VERBATIM)
    target_sources(imcode PRIVATE ${CMAKE_BINARY_DIR}/${file}.cpp)
endforeach()
target_sources(imcode PRIVATE src/watch.cpp src/folder_watch.cpp)
if(APPLE AND NOT IOS)
    target_sources(imcode PRIVATE src/core_dock.mm)
    set_source_files_properties(src/core_dock.mm PROPERTIES LANGUAGE CXX COMPILE_OPTIONS "-x;objective-c++;-fobjc-arc")
endif()
if(IOS)
    target_sources(imcode PRIVATE src/ios_main.mm)
    set_source_files_properties(src/ios_main.mm PROPERTIES LANGUAGE CXX COMPILE_OPTIONS "-x;objective-c++;-fobjc-arc")
endif()
# the version shown and compared by the updater; a test build of an update overrides it
set(IMCODE_VERSION ${PROJECT_VERSION} CACHE STRING "the version")
# the commit it was built from, shown in settings
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                OUTPUT_VARIABLE IMCODE_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
# what the trace log says about the build: changes to tracked files, the toolkit pin
execute_process(COMMAND git status --porcelain --untracked-files=no WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                OUTPUT_VARIABLE IMCODE_STATUS ERROR_QUIET)
if(IMCODE_STATUS STREQUAL "")
    set(IMCODE_DIRTY "no")
else()
    set(IMCODE_DIRTY "yes")
endif()
execute_process(COMMAND git rev-parse --short HEAD WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/external/imshell
                OUTPUT_VARIABLE IMCODE_IMSHELL_COMMIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
target_compile_definitions(imcode PRIVATE IMCODE_DIRTY="${IMCODE_DIRTY}" IMCODE_IMSHELL_COMMIT="${IMCODE_IMSHELL_COMMIT}"
    IMCODE_BUILD_TYPE="${CMAKE_BUILD_TYPE}")
target_compile_definitions(imcode PRIVATE IMCODE_VERSION="${IMCODE_VERSION}" IMCODE_COMMIT="${IMCODE_COMMIT}"
    IMCODE_APPCAST_URL="${IMCODE_APPCAST_URL}" IMCODE_UPDATE_KEY="${IMCODE_UPDATE_KEY}" IMCODE_MANIFEST_URL="${IMCODE_MANIFEST_URL}")
if(IMCODE_UPDATER)
    target_compile_definitions(imcode PRIVATE IMCODE_UPDATER=1)
endif()
imshell_app(imcode NAME ImCode ID io.github.dunkbing.imcode VERSION ${IMCODE_VERSION}
            APPCAST "${IMCODE_APPCAST_URL}" PUBLIC_KEY "${IMCODE_UPDATE_KEY}"
            ICON ${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/imcode.icns ICON_ICO ${CMAKE_CURRENT_SOURCE_DIR}/assets/icon/imcode.ico)
target_link_libraries(imcode PRIVATE imshell::imshell imshell::components imshell::markdown acp::host ${IMCODE_SSH} ghostty-vt-static ZLIB::ZLIB)
if(IOS) # imshell_app writes no ios plist
    configure_file(cmake/Info-iOS.plist.in ${CMAKE_BINARY_DIR}/Info-iOS.plist @ONLY)
    set_target_properties(imcode PROPERTIES MACOSX_BUNDLE_INFO_PLIST ${CMAKE_BINARY_DIR}/Info-iOS.plist)
    # the app icon: Ninja does not compile asset catalogs, so actool runs after the link. it writes
    # the icon files and Assets.car into the bundle; the plist keys that name them are in the template
    set(IMCODE_ACTOOL_PLATFORM iphoneos)
    if(CMAKE_OSX_SYSROOT MATCHES "[Ss]imulator")
        set(IMCODE_ACTOOL_PLATFORM iphonesimulator)
    endif()
    add_custom_command(TARGET imcode POST_BUILD
        COMMAND xcrun actool ${CMAKE_CURRENT_SOURCE_DIR}/assets/ios/Assets.xcassets --compile $<TARGET_BUNDLE_DIR:imcode>
                --platform ${IMCODE_ACTOOL_PLATFORM} --minimum-deployment-target 17.0 --app-icon AppIcon
                --output-partial-info-plist ${CMAKE_BINARY_DIR}/icon-info.plist --target-device iphone --target-device ipad
                > ${CMAKE_BINARY_DIR}/actool.log
        VERBATIM)
endif()

# ctest: configure with -DIMCODE_BUILD_TESTS=ON (turns on the echo agent it talks to)
if(IMCODE_BUILD_TESTS)
    enable_testing()
    add_executable(imcode-diff-test tests/diff_test.cpp src/diff.cpp)
    add_test(NAME imcode-diff COMMAND imcode-diff-test)
    add_executable(imcode-trace-test tests/trace_test.cpp)
    target_compile_features(imcode-trace-test PRIVATE cxx_std_20)
    add_test(NAME imcode-trace COMMAND imcode-trace-test)
    if(APPLE)
        add_executable(imcode-keychain-test tests/keychain_test.cpp src/keychain.cpp)
        target_link_libraries(imcode-keychain-test PRIVATE "-framework Security" "-framework CoreFoundation")
        target_compile_features(imcode-keychain-test PRIVATE cxx_std_20)
        add_test(NAME imcode-keychain COMMAND imcode-keychain-test)
    endif()
    add_executable(imcode-watch-test tests/watch_test.cpp src/watch.cpp)
    if(APPLE)
        target_link_libraries(imcode-watch-test PRIVATE "-framework CoreServices")
    endif()
    target_include_directories(imcode-watch-test PRIVATE src)
    target_compile_features(imcode-watch-test PRIVATE cxx_std_20)
    add_test(NAME imcode-watch COMMAND imcode-watch-test)
    add_executable(imcode-git-test tests/git_test.cpp src/git.cpp src/git_graph.cpp src/git_local.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp)
    target_link_libraries(imcode-git-test PRIVATE acp::host ${IMCODE_SSH})
    add_test(NAME imcode-git COMMAND imcode-git-test)
    add_executable(imcode-history-test tests/history_test.cpp src/history.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp)
    target_link_libraries(imcode-history-test PRIVATE acp::host ${IMCODE_SSH})
    add_test(NAME imcode-history COMMAND imcode-history-test)
    add_executable(imcode-keygen-test tests/keygen_test.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp)
    target_include_directories(imcode-keygen-test PRIVATE src)
    target_link_libraries(imcode-keygen-test PRIVATE acp::host ${IMCODE_SSH})
    add_test(NAME imcode-keygen COMMAND imcode-keygen-test)
    add_executable(imcode-remote-test tests/remote_test.cpp src/remote.cpp)
    target_link_libraries(imcode-remote-test PRIVATE acp::host)
    add_test(NAME imcode-remote COMMAND imcode-remote-test)
    add_executable(imcode-core-test tests/core_test.cpp src/core_wire.cpp)
    target_link_libraries(imcode-core-test PRIVATE acp::host)
    add_test(NAME imcode-core COMMAND imcode-core-test)
    add_executable(imcode-thread-test tests/thread_test.cpp src/diff.cpp src/git.cpp src/git_graph.cpp src/git_local.cpp src/thread.cpp src/history.cpp src/remote.cpp src/store.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp)
    target_link_libraries(imcode-thread-test PRIVATE acp::host ${IMCODE_SSH})
    # manual: a real ssh server is needed (see the file)
    add_executable(imcode-ssh-check tests/ssh_check.cpp src/diff.cpp src/git.cpp src/git_graph.cpp src/git_local.cpp src/thread.cpp src/history.cpp src/remote.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp
                   src/terminal.cpp)
    target_link_libraries(imcode-ssh-check PRIVATE acp::host ${IMCODE_SSH} ghostty-vt-static)
    add_executable(imcode-watch-check tests/watch_check.cpp src/watch.cpp src/folder_watch.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp
                   ${CMAKE_BINARY_DIR}/helper_bytes.cpp ${CMAKE_BINARY_DIR}/helper_source.cpp)
    target_link_libraries(imcode-watch-check PRIVATE acp::host ${IMCODE_SSH})
    if(APPLE AND NOT IOS)
        target_link_libraries(imcode-watch-check PRIVATE "-framework CoreServices")
    endif()
    add_executable(imcode-terminal-test tests/terminal_test.cpp src/terminal.cpp)
    target_link_libraries(imcode-terminal-test PRIVATE ghostty-vt-static)
    add_test(NAME imcode-terminal COMMAND imcode-terminal-test)
    add_executable(imcode-syntax-test tests/syntax_test.cpp src/syntax.cpp)
    add_test(NAME imcode-syntax COMMAND imcode-syntax-test)
    add_executable(imcode-rank-test tests/rank_test.cpp)
    add_test(NAME imcode-rank COMMAND imcode-rank-test)
    add_executable(imcode-session-lock-test tests/session_lock_test.cpp)
    add_test(NAME imcode-session-lock COMMAND imcode-session-lock-test)
    add_test(NAME imcode-thread COMMAND imcode-thread-test $<TARGET_FILE:acp-echo-agent>)
    add_executable(imcode-remote-core-check tests/remote_core_check.cpp src/remote_core.cpp src/core_client.cpp src/core_link.cpp src/core_wire.cpp src/diff.cpp src/git.cpp src/git_graph.cpp src/git_local.cpp src/thread.cpp src/history.cpp src/remote.cpp src/store.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp ${CMAKE_BINARY_DIR}/core_linux_arm64.cpp ${CMAKE_BINARY_DIR}/core_linux_x64.cpp ${CMAKE_BINARY_DIR}/core_darwin_arm64.cpp)
    target_link_libraries(imcode-remote-core-check PRIVATE acp::host ${IMCODE_SSH} ZLIB::ZLIB)
    add_executable(imcode-paste-test tests/paste_test.cpp src/paste.cpp)
    target_link_libraries(imcode-paste-test PRIVATE imshell::imshell)
    add_test(NAME imcode-paste COMMAND imcode-paste-test)
    add_executable(imcode-link-test tests/link_test.cpp)
    add_test(NAME imcode-link COMMAND imcode-link-test)
    add_executable(imcode-forward-check tests/forward_check.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp)
    target_link_libraries(imcode-forward-check PRIVATE acp::host ${IMCODE_SSH})
    add_executable(imcode-core-run-test tests/core_run_test.cpp src/core.cpp src/core_client.cpp src/core_wire.cpp src/diff.cpp src/git.cpp src/git_graph.cpp src/git_local.cpp src/thread.cpp src/history.cpp src/remote.cpp src/store.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp)
    target_link_libraries(imcode-core-run-test PRIVATE acp::host ${IMCODE_SSH})
    add_test(NAME imcode-core-run COMMAND imcode-core-run-test $<TARGET_FILE:acp-echo-agent>)
    add_executable(imcode-core-server-test tests/core_server_test.cpp src/core_server.cpp src/core.cpp src/core_wire.cpp src/diff.cpp src/git.cpp src/git_graph.cpp src/git_local.cpp src/thread.cpp src/history.cpp src/remote.cpp src/store.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp)
    target_link_libraries(imcode-core-server-test PRIVATE acp::host ${IMCODE_SSH})
    target_compile_definitions(imcode-core-server-test PRIVATE IMCODE_STANDALONE_CORE=1)
    add_test(NAME imcode-core-server COMMAND imcode-core-server-test)
    add_executable(imcode-core-drop-check tests/core_drop_check.cpp src/core_client.cpp src/core_link.cpp src/core_wire.cpp src/diff.cpp src/git.cpp src/git_graph.cpp src/git_local.cpp src/thread.cpp src/history.cpp src/remote.cpp src/store.cpp src/ssh.cpp src/ssh_keygen.cpp src/ssh_config.cpp src/keychain.cpp)
    target_link_libraries(imcode-core-drop-check PRIVATE acp::host ${IMCODE_SSH})
    if(APPLE AND NOT IOS)
        add_test(NAME imcode-core-drop COMMAND imcode-core-drop-check $<TARGET_FILE:imcode-core> $<TARGET_FILE:acp-echo-agent> ${CMAKE_BINARY_DIR}/core-drop-scratch)
    endif()
    # screenshots of the ui in a few states against tests/ui/golden (scripts/dev check --update after a change on purpose)
    find_program(IMCODE_MAGICK magick)
    if(APPLE AND NOT IOS AND IMCODE_MAGICK)
        add_test(NAME imcode-ui COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/scripts/dev check)
        set_tests_properties(imcode-ui PROPERTIES ENVIRONMENT "BUILD=${CMAKE_BINARY_DIR}")
    endif()
    if(WIN32)
        foreach(test imcode-git-test imcode-history-test imcode-remote-test imcode-thread-test imcode-core-run-test imcode-ssh-check)
            target_compile_options(${test} PRIVATE /FI${CMAKE_CURRENT_SOURCE_DIR}/tests/posix_env.hpp)
        endforeach()
    endif()
endif()
