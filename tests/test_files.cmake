# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# The test files of this project, as CMakeLists.txt uses them.  A file takes
# part by being in its directory; the Makefile has the same rules, and
# tests/integration/build_files.sh compares the two.  Run as a script
# (cmake -P tests/test_files.cmake), this prints the list.

get_filename_component(_ckgit_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
if(CMAKE_SCRIPT_MODE_FILE)
  set(_ckgit_glob RELATIVE "${_ckgit_root}")
else()
  set(_ckgit_glob CONFIGURE_DEPENDS RELATIVE "${_ckgit_root}")
endif()

# One program from all of these.
file(GLOB CKGIT_UNIT_TESTS ${_ckgit_glob} "${_ckgit_root}/tests/unit/*.cpp")
file(GLOB CKGIT_MERMAID_TESTS ${_ckgit_glob} "${_ckgit_root}/tests/mermaid/*.cpp")
# One program from each: *_tests.cpp runs everywhere.  The programs for one
# operating system are named *_test.cpp, or *_probe.cpp when they are started
# by hand.
file(GLOB CKGIT_PLATFORM_TESTS ${_ckgit_glob} "${_ckgit_root}/tests/platform/*_tests.cpp")
file(GLOB CKGIT_FUZZ_TARGETS ${_ckgit_glob} "${_ckgit_root}/tests/fuzz/*_fuzz.cpp")
# One program that counts the steps of the sources it tests.
file(GLOB CKGIT_WORK_TESTS ${_ckgit_glob} "${_ckgit_root}/tests/work/*.cpp")
# Scripts that take everything they need from the environment.
# stop_process.sh is what they share, and the macos_ ones take arguments.
file(GLOB CKGIT_INTEGRATION_TESTS ${_ckgit_glob} "${_ckgit_root}/tests/integration/*.sh")
list(FILTER CKGIT_INTEGRATION_TESTS EXCLUDE REGEX "/(stop_process|macos_[^/]*)\\.sh$")

if(CMAKE_SCRIPT_MODE_FILE)
  foreach(_ckgit_file IN LISTS CKGIT_UNIT_TESTS CKGIT_MERMAID_TESTS CKGIT_PLATFORM_TESTS
      CKGIT_FUZZ_TARGETS CKGIT_WORK_TESTS CKGIT_INTEGRATION_TESTS)
    execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "${_ckgit_file}")
  endforeach()
endif()
