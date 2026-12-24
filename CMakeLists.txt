# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.24)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
  message(FATAL_ERROR "Choose an explicit out-of-tree build directory")
endif()
project(ck_git_hosting LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# A portable executable must not require an administrator to install the
# Visual C++ redistributable. Keep Debug and Release runtime choices distinct.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_files.cmake")
  # The source archive of a hosted release carries no tests.
  set(BUILD_TESTING OFF CACHE BOOL "Build the tests" FORCE)
endif()
include(CTest)
if(BUILD_TESTING)
  include(tests/test_files.cmake)
endif()
option(CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM "Build experimental Apple Virtualization macOS VM runner targets" OFF)
if(APPLE AND CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM)
  enable_language(OBJCXX)
  add_executable(ckgit-macos-vm src/ci-vm-macos/main.mm)
  set_target_properties(ckgit-macos-vm PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
  target_compile_options(ckgit-macos-vm PRIVATE -fobjc-arc)
  target_link_libraries(ckgit-macos-vm PRIVATE "-framework AppKit" "-framework Foundation" "-framework Virtualization")
  add_custom_command(TARGET ckgit-macos-vm POST_BUILD
    COMMAND /usr/bin/codesign --force --sign - --entitlements
      "${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/virtualization.entitlements" "$<TARGET_FILE:ckgit-macos-vm>"
    VERBATIM)
  if(BUILD_TESTING)
    add_executable(ckgit-macos-vsock-probe tests/platform/macos_vsock_probe.cpp)
    add_executable(ckgit-macos-vm-process-test tests/platform/macos_vm_process_test.cpp
      src/common/macos_vm_process.cpp)
    target_include_directories(ckgit-macos-vm-process-test PRIVATE include)
    add_test(NAME macos-vm-process COMMAND ckgit-macos-vm-process-test)
    add_test(NAME macos-vm-mount-guard COMMAND /bin/sh
      "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/macos_vm_mount_guard.sh" "$<TARGET_FILE:ckgit-macos-vm>")
    set_tests_properties(macos-vm-mount-guard PROPERTIES
      ENVIRONMENT "TMPDIR=${CMAKE_BINARY_DIR}/test-tmp" TIMEOUT 30)
  endif()
endif()
find_package(Threads REQUIRED)

add_library(ckgit_options INTERFACE)
target_include_directories(ckgit_options INTERFACE include)
target_link_libraries(ckgit_options INTERFACE Threads::Threads)
if(APPLE AND CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM)
  target_compile_definitions(ckgit_options INTERFACE CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM=1)
endif()
if(MSVC)
  target_compile_options(ckgit_options INTERFACE /W4 /permissive- /utf-8 /EHsc /Zc:__cplusplus)
  # getenv() is standard C++; MSVC's replacement for it exists nowhere else.
  target_compile_definitions(ckgit_options INTERFACE
    NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00 _CRT_SECURE_NO_WARNINGS)
  target_link_options(ckgit_options INTERFACE "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows/utf8.manifest")
else()
  target_compile_options(ckgit_options INTERFACE -Wall -Wextra -Wpedantic -Werror)
  target_compile_definitions(ckgit_options INTERFACE _GNU_SOURCE)
endif()
# These versions lose an assignment before a call that throws; see the Makefile.
set(CKGIT_GCC_OPTIONS "")
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 13)
  set(CKGIT_GCC_OPTIONS -fno-tree-dse)
  target_compile_options(ckgit_options INTERFACE ${CKGIT_GCC_OPTIONS})
endif()

# What only ckdocs and its tests use; ckgit_docs below.
set(DOCS_SOURCES
  src/common/docs_article.cpp src/common/docs_files.cpp src/common/docs_history.cpp src/common/docs_markdown.cpp
  src/common/docs_output.cpp src/common/docs_search.cpp src/common/docs_site.cpp)

# Protocol grammars and rendering must not depend on the hosting store or
# Unix socket transport. Windows builds this layer without POSIX headers.
set(PORTABLE_SOURCES
  src/common/checkout_path.cpp src/common/ci_types.cpp src/common/sync_lock.cpp src/common/directory_identity.cpp
  src/common/client_config.cpp src/common/client_state.cpp src/common/runner_config.cpp
  src/common/ci_control.cpp src/common/server_identity.cpp src/common/ci_runner_protocol.cpp
  src/common/release_control.cpp src/common/display_format.cpp
  src/common/ci_workflow.cpp src/common/ci_dependency_lock.cpp src/common/ci_vm_protocol.cpp src/common/cli_help.cpp src/common/control_rpc.cpp
  src/common/docs_i18n.cpp src/common/emoji.cpp src/common/hash.cpp
  src/common/tree_file.cpp src/common/temp_directory.cpp src/common/site_file.cpp
  src/common/highlight.cpp src/common/http_guard.cpp src/common/http_request.cpp src/common/http_router.cpp
  src/common/markdown.cpp src/common/markdown_blocks.cpp src/common/markdown_inlines.cpp
  src/common/html_entities.cpp src/common/unicode_text.cpp src/common/math.cpp src/common/ref_status.cpp
  src/common/remote_url.cpp src/common/ssh_command.cpp src/common/text.cpp
  src/common/validation.cpp src/common/windows_command_line.cpp src/common/yaml_subset.cpp)
add_library(ckgit_portable STATIC ${PORTABLE_SOURCES})
target_link_libraries(ckgit_portable PUBLIC ckgit_options)
file(STRINGS VERSION CKGIT_RELEASE_VERSION LIMIT_COUNT 1)
set(_ckgit_default_version "${CKGIT_RELEASE_VERSION}+source")
find_package(Git QUIET)
if(Git_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
  execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short=12 HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE _ckgit_git_short OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(_ckgit_git_short)
    execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain
      WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
      OUTPUT_VARIABLE _ckgit_git_dirty OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(_ckgit_git_dirty)
      set(_ckgit_default_version "${CKGIT_RELEASE_VERSION}+g${_ckgit_git_short}-dirty")
    else()
      set(_ckgit_default_version "${CKGIT_RELEASE_VERSION}+g${_ckgit_git_short}")
    endif()
  endif()
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.ckgit/build-commit")
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/.ckgit/build-commit" _ckgit_embedded_commit)
  string(STRIP "${_ckgit_embedded_commit}" _ckgit_embedded_commit)
  if(_ckgit_embedded_commit MATCHES "^[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]")
    string(SUBSTRING "${_ckgit_embedded_commit}" 0 12 _ckgit_short_commit)
    set(_ckgit_default_version "${CKGIT_RELEASE_VERSION}+g${_ckgit_short_commit}")
  endif()
endif()
set(CKGIT_BUILD_VERSION "${_ckgit_default_version}" CACHE STRING "Exact version stamped into the binaries")
target_compile_definitions(ckgit_portable PRIVATE CKGIT_BUILD_VERSION="${CKGIT_BUILD_VERSION}")
add_subdirectory(third_party/libarchive)
add_library(ckgit_archive STATIC src/archive/tar.cpp)
target_link_libraries(ckgit_archive PUBLIC ckgit_portable PRIVATE ckgit_pinned_archive)
if(WIN32)
  target_sources(ckgit_portable PRIVATE src/common/windows.cpp src/common/private_file_windows.cpp)
  target_link_libraries(ckgit_portable PUBLIC bcrypt ws2_32 advapi32)
  add_library(ckgit_process STATIC src/common/process_windows.cpp src/common/windows_sandbox.cpp)
  target_link_libraries(ckgit_process PUBLIC userenv advapi32 user32)
  add_executable(ckgit-job-launcher src/ci-job-launcher/main.cpp)
  target_link_libraries(ckgit-job-launcher PRIVATE ckgit_portable advapi32 user32)
else()
  add_library(ckgit_process STATIC src/common/process.cpp)
endif()
target_link_libraries(ckgit_process PUBLIC ckgit_portable)
target_sources(ckgit_process PRIVATE src/common/process_tools.cpp)
add_library(ckgit_remote_transport STATIC src/common/ci_remote_transport.cpp)
target_link_libraries(ckgit_remote_transport PUBLIC ckgit_process)
add_library(ckgit_client_support STATIC src/common/git_repository.cpp src/common/ci_checkout.cpp)
target_link_libraries(ckgit_client_support PUBLIC ckgit_process)
add_library(ckgit_remote STATIC src/common/ci_remote.cpp)
target_link_libraries(ckgit_remote PUBLIC ckgit_remote_transport ckgit_client_support ckgit_archive)
if(WIN32)
  add_library(ckgit_windows_executor STATIC src/common/windows_ci_executor.cpp)
  target_link_libraries(ckgit_windows_executor PUBLIC ckgit_remote ckgit_archive)
  add_subdirectory(src/ci-vm-windows)
  add_executable(ck-ci-runnerd src/ci-runner-windows/main.cpp)
  target_link_libraries(ck-ci-runnerd PRIVATE ckgit_windows_executor ckgit_windows_vm)
  add_dependencies(ck-ci-runnerd ckgit-job-launcher)
  add_executable(ckgit src/client/main.cpp)
  target_link_libraries(ckgit PRIVATE ckgit_client_support shell32)
endif()

if(NOT WIN32)
  file(GLOB HOST_SOURCES CONFIGURE_DEPENDS src/common/*.cpp src/common/web/*.cpp)
  list(TRANSFORM HOST_SOURCES REPLACE "^${CMAKE_CURRENT_SOURCE_DIR}/" "")
  list(REMOVE_ITEM HOST_SOURCES ${PORTABLE_SOURCES} src/common/process.cpp src/common/process_tools.cpp
    src/common/process_windows.cpp src/common/windows.cpp src/common/windows_sandbox.cpp
    src/common/private_file_windows.cpp src/common/git_repository.cpp ${DOCS_SOURCES}
    src/common/ci_remote_transport.cpp src/common/ci_checkout.cpp src/common/ci_remote.cpp src/common/windows_ci_executor.cpp)
  add_library(ckgit_host STATIC ${HOST_SOURCES})
  target_link_libraries(ckgit_host PUBLIC ckgit_docs ckgit_remote)
  foreach(pair "ckgit|client" "ckgit-admin|admin" "ck-git-shell|ssh-dispatcher"
      "post-receive|receive-hook" "ck-git-hostingd|server" "ck-ci-runnerd|ci-runner" "ck-pagesd|pages-server"
      "ck-outboxd|outbox")
    string(REPLACE "|" ";" parts "${pair}")
    list(GET parts 0 name)
    list(GET parts 1 directory)
    add_executable(${name} src/${directory}/main.cpp)
    target_link_libraries(${name} PRIVATE ckgit_host)
  endforeach()
  target_sources(ckgit-admin PRIVATE src/admin/mirror_command.cpp)
  target_sources(ckgit-admin PRIVATE src/admin/maintenance_commands.cpp)
  if(APPLE)
    find_library(CKGIT_COREFOUNDATION CoreFoundation REQUIRED)
    target_link_libraries(ckgit_host PUBLIC ${CKGIT_COREFOUNDATION})
    add_executable(ckgit-macos-native src/ci-native-macos/main.cpp src/common/macos_native.cpp)
    target_link_libraries(ckgit-macos-native PRIVATE ckgit_process)
    install(TARGETS ckgit-admin ck-ci-runnerd ckgit-macos-native
      RUNTIME DESTINATION bin COMPONENT macos-native-runner)
    target_sources(ck-ci-runnerd PRIVATE src/ci-vm-host-macos/run_job.cpp src/ci-vm-host-macos/result_relay.cpp)
    if(CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM)
      add_executable(ckgit-macos-vm-guest src/ci-vm-guest-macos/main.cpp
        src/ci-vm-guest-macos/staged_source.cpp src/ci-vm-guest-macos/result_sink.cpp
        src/ci-vm-guest-macos/tool_environment.cpp)
      target_link_libraries(ckgit-macos-vm-guest PRIVATE ckgit_host)
      # Keep the helper adjacent to the administrator and runner executables:
      # both resolve it from their own installed executable directory.
      install(TARGETS ckgit-admin ck-ci-runnerd ckgit-macos-native ckgit-macos-vm ckgit-macos-vm-guest
        RUNTIME DESTINATION bin COMPONENT macos-vm-runner)
      install(PROGRAMS packaging/macos/install-vm-guest.sh
        DESTINATION share/ck-git-hosting/macos COMPONENT macos-vm-runner)
      if(BUILD_TESTING)
        add_executable(ckgit-macos-vm-guest-test tests/platform/macos_vm_guest_test.cpp)
        target_link_libraries(ckgit-macos-vm-guest-test PRIVATE ckgit_portable)
        add_test(NAME macos-vm-guest COMMAND ckgit-macos-vm-guest-test "$<TARGET_FILE:ckgit-macos-vm-guest>")
        add_executable(ckgit-macos-vm-staged-source-test tests/platform/macos_vm_staged_source_test.cpp
          src/ci-vm-guest-macos/staged_source.cpp)
        target_link_libraries(ckgit-macos-vm-staged-source-test PRIVATE ckgit_host)
        add_test(NAME macos-vm-staged-source COMMAND ckgit-macos-vm-staged-source-test)
        add_executable(ckgit-macos-vm-tool-environment-test tests/platform/macos_vm_tool_environment_test.cpp
          src/ci-vm-guest-macos/tool_environment.cpp)
        target_link_libraries(ckgit-macos-vm-tool-environment-test PRIVATE ckgit_options)
        add_test(NAME macos-vm-tool-environment COMMAND ckgit-macos-vm-tool-environment-test)
        add_executable(ckgit-macos-vm-result-relay-test tests/platform/macos_vm_result_relay_test.cpp
          src/ci-vm-host-macos/result_relay.cpp src/ci-vm-guest-macos/result_sink.cpp)
        target_link_libraries(ckgit-macos-vm-result-relay-test PRIVATE ckgit_host)
        add_test(NAME macos-vm-result-relay COMMAND ckgit-macos-vm-result-relay-test)
        add_executable(ckgit-macos-vm-run-job-test tests/platform/macos_vm_run_job_test.cpp
          src/ci-vm-host-macos/run_job.cpp src/ci-vm-host-macos/result_relay.cpp src/ci-vm-guest-macos/result_sink.cpp)
        target_link_libraries(ckgit-macos-vm-run-job-test PRIVATE ckgit_host)
        add_test(NAME macos-vm-run-job COMMAND ckgit-macos-vm-run-job-test)
        add_test(NAME macos-vm-startup COMMAND /bin/sh
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/macos_vm_startup.sh" "$<TARGET_FILE:ck-ci-runnerd>" "$<TARGET_FILE:ckgit-admin>")
        add_test(NAME macos-vm-prepare-share COMMAND /bin/sh
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/macos_vm_prepare_share.sh" "$<TARGET_FILE:ckgit-admin>"
          "$<TARGET_FILE:ckgit-macos-vm-guest>" "${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/install-vm-guest.sh")
        add_executable(ckgit-macos-vm-real-job-test tests/platform/macos_vm_real_job_test.cpp
          src/ci-vm-host-macos/run_job.cpp src/ci-vm-host-macos/result_relay.cpp)
        target_link_libraries(ckgit-macos-vm-real-job-test PRIVATE ckgit_host)
        add_executable(ckgit-macos-vm-guest-fd-probe tests/platform/macos_vm_guest_fd_probe.cpp)
        set_tests_properties(macos-vm-staged-source macos-vm-result-relay macos-vm-run-job macos-vm-startup macos-vm-prepare-share PROPERTIES
          ENVIRONMENT "TMPDIR=${CMAKE_BINARY_DIR}/test-tmp" TIMEOUT 60)
      endif()
      add_dependencies(ckgit-admin ckgit-macos-native ckgit-macos-vm ckgit-macos-vm-guest ck-ci-runnerd)
    else()
      add_dependencies(ckgit-admin ckgit-macos-native ck-ci-runnerd)
    endif()
    if(BUILD_TESTING)
      add_executable(ckgit-macos-native-client-test tests/platform/macos_native_client_test.cpp)
      target_link_libraries(ckgit-macos-native-client-test PRIVATE ckgit_options)
      add_test(NAME macos-native-client COMMAND ckgit-macos-native-client-test)
      add_test(NAME macos-native-check COMMAND /bin/sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/macos_native_check.sh" "$<TARGET_FILE:ck-ci-runnerd>")
      add_test(NAME macos-native-policy COMMAND /bin/sh
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/macos_native_policy.sh"
        "$<TARGET_FILE:ckgit-macos-native>" "${CMAKE_BINARY_DIR}/test-tmp")
      set_tests_properties(macos-native-check PROPERTIES ENVIRONMENT "TMPDIR=${CMAKE_BINARY_DIR}/test-tmp")
      set_tests_properties(macos-native-policy PROPERTIES TIMEOUT 30)
    endif()
  endif()
  set_target_properties(post-receive PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/hooks")
  install(TARGETS ckgit ckgit-admin ck-git-shell ck-git-hostingd ck-ci-runnerd ck-pagesd ck-outboxd
    RUNTIME DESTINATION bin)
  install(TARGETS post-receive RUNTIME DESTINATION libexec/ck-git-hosting/hooks)
  if(BUILD_TESTING)
    add_executable(ckgit-unit-tests ${CKGIT_UNIT_TESTS})
    target_link_libraries(ckgit-unit-tests PRIVATE ckgit_host)
    add_dependencies(ckgit-unit-tests ckgit-admin)
    add_test(NAME unit COMMAND ckgit-unit-tests)
    set_tests_properties(unit PROPERTIES ENVIRONMENT
      "CKGIT_TEST_ROOT=${CMAKE_BINARY_DIR};CKGIT_SOURCE_ROOT=${CMAKE_SOURCE_DIR};TMPDIR=${CMAKE_BINARY_DIR}/test-tmp")
    # The scripts find what they test in their environment, the same for all.
    foreach(script IN LISTS CKGIT_INTEGRATION_TESTS)
      get_filename_component(name "${script}" NAME_WE)
      string(REPLACE "_" "-" name "${name}")
      add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -E env
        "CKGIT_TEST_ROOT=${CMAKE_BINARY_DIR}" "CKGIT_BUILD_DIR=${CMAKE_BINARY_DIR}" "CKGIT_SOURCE_ROOT=${CMAKE_SOURCE_DIR}"
        "CKGIT=$<TARGET_FILE:ckgit>" "CKGIT_ADMIN=$<TARGET_FILE:ckgit-admin>" "CK_GIT_SHELL=$<TARGET_FILE:ck-git-shell>"
        "CKGIT_POST_RECEIVE=$<TARGET_FILE:post-receive>" "CKGIT_HOSTINGD=$<TARGET_FILE:ck-git-hostingd>"
        "CK_CI_RUNNER=$<TARGET_FILE:ck-ci-runnerd>" "CK_PAGES=$<TARGET_FILE:ck-pagesd>"
        "CK_OUTBOX=$<TARGET_FILE:ck-outboxd>" "CKDOCS=$<TARGET_FILE:ckdocs>"
        "TMPDIR=${CMAKE_BINARY_DIR}/test-tmp" /bin/sh "${CMAKE_SOURCE_DIR}/${script}")
      set_tests_properties(${name} PROPERTIES LABELS integration TIMEOUT 1800)
    endforeach()
    # A copy of these two sources that counts its steps, for tests/work.
    add_library(ckgit_counted OBJECT src/common/highlight.cpp src/common/math.cpp)
    target_link_libraries(ckgit_counted PRIVATE ckgit_options)
    target_compile_options(ckgit_counted PRIVATE -fsanitize-coverage=trace-pc)
    add_executable(ckgit-work-tests ${CKGIT_WORK_TESTS} $<TARGET_OBJECTS:ckgit_counted>)
    target_link_libraries(ckgit-work-tests PRIVATE ckgit_options)
    add_test(NAME work COMMAND ckgit-work-tests)
    # Every fuzz target runs on its committed inputs. "make fuzz" searches for
    # new ones.
    foreach(source IN LISTS CKGIT_FUZZ_TARGETS)
      get_filename_component(name "${source}" NAME_WE)
      string(REGEX REPLACE "_fuzz$" "" name "${name}")
      add_executable(fuzz-${name} "${source}" tests/fuzz/standalone_main.cpp)
      target_link_libraries(fuzz-${name} PRIVATE ckgit_host)
      add_test(NAME fuzz-${name} COMMAND fuzz-${name} -runs=0
        "-artifact_prefix=${CMAKE_BINARY_DIR}/test-tmp/${name}-" "${CMAKE_SOURCE_DIR}/tests/fuzz/corpus/${name}")
      set_tests_properties(fuzz-${name} PROPERTIES TIMEOUT 120)
    endforeach()
    add_test(NAME ci-distributed COMMAND ckgit-unit-tests --ci-distributed-only)
    set_tests_properties(ci-distributed PROPERTIES ENVIRONMENT
      "CKGIT_TEST_ROOT=${CMAKE_BINARY_DIR};CKGIT_SOURCE_ROOT=${CMAKE_SOURCE_DIR};TMPDIR=${CMAKE_BINARY_DIR}/test-tmp")
    add_test(NAME ci-dependency COMMAND ckgit-unit-tests --ci-dependency-only)
    set_tests_properties(ci-dependency PROPERTIES ENVIRONMENT
      "CKGIT_TEST_ROOT=${CMAKE_BINARY_DIR};CKGIT_SOURCE_ROOT=${CMAKE_SOURCE_DIR};TMPDIR=${CMAKE_BINARY_DIR}/test-tmp" TIMEOUT 60)
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/test-tmp")
    if(APPLE AND CKGIT_ENABLE_EXPERIMENTAL_MACOS_VM)
      add_executable(ckgit-macos-vm-offline-probe tests/platform/macos_vm_offline_probe.cpp)
      target_link_libraries(ckgit-macos-vm-offline-probe PRIVATE ckgit_host)
      add_executable(ckgit-macos-vm-disconnect-test tests/platform/macos_vm_disconnect_test.cpp)
      target_link_libraries(ckgit-macos-vm-disconnect-test PRIVATE ckgit_host)
      add_executable(ckgit-macos-vm-owner-crash-test tests/platform/macos_vm_owner_crash_test.cpp)
      target_link_libraries(ckgit-macos-vm-owner-crash-test PRIVATE ckgit_host)
    endif()
  endif()
endif()

add_library(ckgit_docs STATIC ${DOCS_SOURCES})
target_link_libraries(ckgit_docs PUBLIC ckgit_process ckgit_archive)
# ckdocs renders Mermaid diagrams with ckplots, pinned in
# third_party/ckplots/ckplots.cmake: CKPLOTS_DIR, a source archive's bundled
# snapshot, a sibling ../ckplots checkout, or a verified fetch of the pinned
# commit (see third_party/ckplots/README.md).
include(third_party/ckplots/ckplots.cmake)
set(CKPLOTS_DIR "" CACHE PATH
  "ckplots source tree (empty: environment, bundled snapshot, ../ckplots, then the pinned fetch)")
ckgit_ckplots_resolve(CKGIT_CKPLOTS_SOURCE_DIR "${CMAKE_BINARY_DIR}/_deps/ckplots-src")
set(CKPLOTS_BUILD_TESTS ${BUILD_TESTING})
set(CKPLOTS_INSTALL OFF)
# Warnings fail the build wherever ckgit_options makes them fail ours.
if(MSVC)
  set(CKPLOTS_WARNINGS_AS_ERRORS OFF)
else()
  set(CKPLOTS_WARNINGS_AS_ERRORS ON)
endif()
add_subdirectory("${CKGIT_CKPLOTS_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/ckplots-build")
# GCC 14 at -O3 reports maybe-uninitialized diagnostics inside std::variant
# moves. Match the Make build's -O2 for this library while retaining all
# warning-as-error checks.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  foreach(target ckplots_base ckplots_cplot ckplots_cdiagram ckplots_tests)
    if(TARGET ${target})
      target_compile_options(${target} PRIVATE -O2 ${CKGIT_GCC_OPTIONS})
    endif()
  endforeach()
endif()
add_library(ckdocs_mermaid STATIC src/ckdocs/mermaid.cpp)
target_link_libraries(ckdocs_mermaid PUBLIC ckgit_options ckplots::ckplots)
add_executable(ckdocs src/ckdocs/main.cpp src/ckdocs/serve.cpp)
target_link_libraries(ckdocs PRIVATE ckgit_docs ckdocs_mermaid)
if(NOT WIN32)
  install(TARGETS ckdocs RUNTIME DESTINATION bin)
endif()

if(BUILD_TESTING)
  if(WIN32)
    add_executable(ckgit-lpac-probe tests/platform/windows_sandbox_probe.cpp)
    target_link_libraries(ckgit-lpac-probe PRIVATE ckgit_windows_executor)
    add_executable(ckgit-windows-self-build tests/platform/windows_self_build.cpp)
    target_link_libraries(ckgit-windows-self-build PRIVATE ckgit_windows_executor)
    # Deliberately not a default CTest: the caller must approve Windows-managed
    # profile creation and select explicit staging/toolchain locations.
  endif()
  file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/test-tmp")
  add_executable(ckgit-repository-tests tests/platform/git_repository_tests.cpp)
  target_link_libraries(ckgit-repository-tests PRIVATE ckgit_client_support ckgit_remote_transport)
  add_test(NAME git-repository COMMAND ckgit-repository-tests "${CMAKE_BINARY_DIR}/test-tmp" "$<TARGET_FILE:ckgit>")
  set_tests_properties(git-repository PROPERTIES TIMEOUT 60)
  add_executable(ckgit-client-transfer-tests tests/platform/client_transfer_tests.cpp)
  target_link_libraries(ckgit-client-transfer-tests PRIVATE ckgit_process)
  add_test(NAME client-transfer COMMAND ckgit-client-transfer-tests "${CMAKE_BINARY_DIR}/test-tmp" "$<TARGET_FILE:ckgit>")
  set_tests_properties(client-transfer PROPERTIES TIMEOUT 300)
  add_executable(ckgit-client-storage-tests tests/platform/client_storage_tests.cpp)
  target_link_libraries(ckgit-client-storage-tests PRIVATE ckgit_portable)
  add_test(NAME client-storage COMMAND ckgit-client-storage-tests "${CMAKE_BINARY_DIR}/test-tmp")
  add_executable(ckgit-sync-lock-tests tests/platform/sync_lock_tests.cpp)
  target_link_libraries(ckgit-sync-lock-tests PRIVATE ckgit_process)
  add_test(NAME sync-lock COMMAND ckgit-sync-lock-tests "${CMAKE_BINARY_DIR}/test-tmp")
  set_tests_properties(sync-lock PROPERTIES TIMEOUT 30)
  add_executable(ckgit-tree-file-tests tests/platform/tree_file_tests.cpp)
  target_link_libraries(ckgit-tree-file-tests PRIVATE ckgit_process)
  add_test(NAME tree-file COMMAND ckgit-tree-file-tests "${CMAKE_BINARY_DIR}/test-tmp")
  add_executable(ckgit-archive-tests tests/platform/archive_tests.cpp)
  target_link_libraries(ckgit-archive-tests PRIVATE ckgit_archive ckgit_pinned_archive)
  add_test(NAME archive COMMAND ckgit-archive-tests "${CMAKE_BINARY_DIR}/test-tmp")
  add_executable(ckgit-process-tests tests/platform/process_tests.cpp)
  target_link_libraries(ckgit-process-tests PRIVATE ckgit_remote)
  add_test(NAME process COMMAND ckgit-process-tests)
  set_tests_properties(process PROPERTIES TIMEOUT 300)
  set_tests_properties(process PROPERTIES ENVIRONMENT "TMPDIR=${CMAKE_BINARY_DIR}/test-tmp")
  foreach(source IN LISTS CKGIT_PLATFORM_TESTS)
    get_filename_component(name "${source}" NAME_WE)
    string(REGEX REPLACE "_tests$" "" name "${name}")
    string(REPLACE "_" "-" name "${name}")
    if(NOT TEST ${name})
      message(FATAL_ERROR "${source} has no test named ${name} above")
    endif()
  endforeach()
  # ckdocs' own diagram tests; ckplots' suite runs as the "ckplots" test.
  add_executable(ckdocs-mermaid-tests ${CKGIT_MERMAID_TESTS})
  target_include_directories(ckdocs-mermaid-tests PRIVATE src/ckdocs "${CKGIT_CKPLOTS_SOURCE_DIR}/tests")
  target_link_libraries(ckdocs-mermaid-tests PRIVATE ckdocs_mermaid)
  add_test(NAME mermaid COMMAND ckdocs-mermaid-tests)
  # MICROTEST_TRACE names each case before it runs, so a crash (which skips
  # the summary line) still shows in --output-on-failure which case it was.
  set_tests_properties(mermaid PROPERTIES WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    ENVIRONMENT "MICROTEST_TRACE=1")
  if(WIN32)
    add_test(NAME windows-hcs-setup COMMAND powershell -NoProfile -ExecutionPolicy Bypass
      -File "${CMAKE_SOURCE_DIR}/tests/integration/windows_hcs_setup.ps1"
      -ScriptsDir "${CMAKE_SOURCE_DIR}/scripts" -PackagingDir "${CMAKE_SOURCE_DIR}/packaging/windows"
      -TestRoot "${CMAKE_BINARY_DIR}/test-tmp")
    set_tests_properties(windows-hcs-setup PROPERTIES TIMEOUT 30)
    add_test(NAME docs-windows COMMAND powershell -NoProfile -ExecutionPolicy Bypass
      -File "${CMAKE_SOURCE_DIR}/tests/integration/docs_site.ps1"
      -Ckdocs "$<TARGET_FILE:ckdocs>" -TestRoot "${CMAKE_BINARY_DIR}/test-tmp")
    set_tests_properties(docs-windows PROPERTIES TIMEOUT 90)
    add_test(NAME docs-windows-files COMMAND powershell -NoProfile -ExecutionPolicy Bypass
      -File "${CMAKE_SOURCE_DIR}/tests/integration/docs_files.ps1"
      -Ckdocs "$<TARGET_FILE:ckdocs>" -TestRoot "${CMAKE_BINARY_DIR}/test-tmp")
    set_tests_properties(docs-windows-files PROPERTIES TIMEOUT 180)
  endif()
endif()

if(WIN32)
  install(TARGETS ckgit ckdocs ck-ci-runnerd ckgit-job-launcher
    ckgit-windows-vm-guest ckgit-windows-vm-host-check RUNTIME DESTINATION bin)
  install(FILES scripts/prepare-windows-vm-base.ps1 scripts/prepare-windows-vm-toolchain.ps1
    scripts/register-windows-vm-socket.ps1 scripts/windows-vm-image-policy.ps1
    scripts/windows-vm-unattend.xml.template scripts/setup-windows-hcs.ps1
    packaging/windows/stage-toolchain.ps1 packaging/windows/build-lpac-ninja.ps1 DESTINATION hcs)
  install(FILES LICENSE DESTINATION .)
  install(FILES third_party/libarchive/COPYING third_party/libarchive/SOURCE-NOTICES.txt DESTINATION licenses/libarchive)
  set(CPACK_GENERATOR ZIP)
  set(CPACK_PACKAGE_NAME ckgit)
  set(CPACK_PACKAGE_VERSION "${CKGIT_RELEASE_VERSION}")
  set(CPACK_PACKAGE_FILE_NAME "ckgit-${CKGIT_RELEASE_VERSION}-windows-x64")
  include(CPack)
endif()
