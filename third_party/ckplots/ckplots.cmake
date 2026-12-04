# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# ckplots, the chart and Mermaid diagram library ckdocs renders with, at one
# pinned commit. See README.md beside this file for the full story.
#
# Both build systems use this one file:
#
#   include()d by CMakeLists.txt     ckgit_ckplots_resolve(<out-var> <fetch-dir>)
#   cmake -P (Make, packaging)       -DCKPLOTS_FETCH_DIR=<dir> prints the source
#                                    directory on standard output;
#                                    -DCKPLOTS_EXPORT_TO=<dir> writes a clean copy
#                                    of the pinned commit there instead.
#
# The source directory is the first of:
#
#   1. CKPLOTS_DIR (a CMake or Make variable, else the environment variable);
#   2. third_party/ckplots/source, the pinned snapshot a source archive carries;
#   3. a sibling checkout, ../ckplots or ../../ckplots beside this project;
#   4. a fetch of the pinned commit from CKPLOTS_URL (default: the GitHub
#      repository) into <fetch-dir>, reused while it is still that commit.
#
# A fetched tree and a snapshot must be the pinned commit exactly. A checkout
# named by 1 or 3 is checked too: a different commit or local changes give a
# warning, or an error when CKPLOTS_REQUIRE_PIN is on (CI sets it).

set(CKGIT_CKPLOTS_COMMIT "1ad31230b5458122222051bfbfa6faff624aa2e4")
set(CKGIT_CKPLOTS_DEFAULT_URL "https://github.com/cklukas/ckplots.git")
get_filename_component(_ckgit_ckplots_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

# A variable given on the command line or in the cache wins, then the
# environment. Make passes its variables even when they are empty.
function(_ckgit_ckplots_setting out name)
  if(DEFINED ${name} AND NOT "${${name}}" STREQUAL "")
    set(value "${${name}}")
  elseif(DEFINED ENV{${name}} AND NOT "$ENV{${name}}" STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{${name}}" value)
  else()
    set(value "")
  endif()
  set(${out} "${value}" PARENT_SCOPE)
endfunction()

function(_ckgit_ckplots_note text)
  # In script mode Make reads standard output, which message(STATUS) uses.
  if(NOT CMAKE_SCRIPT_MODE_FILE)
    message(STATUS "${text}")
  endif()
endfunction()

function(_ckgit_ckplots_git out_result out_output dir)
  execute_process(
    COMMAND "${CMAKE_COMMAND}" -E env GIT_TERMINAL_PROMPT=0 "${GIT_EXECUTABLE}" -C "${dir}" ${ARGN}
    RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error
    OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_STRIP_TRAILING_WHITESPACE)
  if(NOT result EQUAL 0)
    set(output "${error}")
  endif()
  set(${out_result} "${result}" PARENT_SCOPE)
  set(${out_output} "${output}" PARENT_SCOPE)
endfunction()

function(_ckgit_ckplots_find_git)
  if(NOT GIT_EXECUTABLE)
    find_program(GIT_EXECUTABLE NAMES git git.exe)
  endif()
  set(GIT_EXECUTABLE "${GIT_EXECUTABLE}" PARENT_SCOPE)
endfunction()

# The commit `dir` has checked out, when `dir` is the top of its own Git
# working tree (not merely a directory inside another project's checkout),
# and whether it has tracked changes. Empty when it is not a checkout.
function(_ckgit_ckplots_checkout_state out_commit out_dirty dir)
  set(commit "")
  set(dirty "")
  _ckgit_ckplots_find_git()
  if(GIT_EXECUTABLE)
    _ckgit_ckplots_git(result top "${dir}" rev-parse --show-toplevel)
    if(result EQUAL 0)
      get_filename_component(top "${top}" REALPATH)
      get_filename_component(real "${dir}" REALPATH)
      if(top STREQUAL real)
        _ckgit_ckplots_git(result commit "${dir}" rev-parse --verify HEAD)
        if(NOT result EQUAL 0)
          set(commit "")
        endif()
        _ckgit_ckplots_git(result dirty "${dir}" status --porcelain --untracked-files=no)
      endif()
    endif()
  endif()
  set(${out_commit} "${commit}" PARENT_SCOPE)
  set(${out_dirty} "${dirty}" PARENT_SCOPE)
endfunction()

function(_ckgit_ckplots_require_tree dir what)
  if(NOT EXISTS "${dir}/CMakeLists.txt" OR NOT EXISTS "${dir}/cdiagram/include/cdiagram/render.hpp")
    message(FATAL_ERROR "${what} '${dir}' is not a ckplots source tree")
  endif()
endfunction()

# A checkout named by CKPLOTS_DIR or found beside this project: say which
# commit it is, and refuse anything but the pinned commit when required.
function(_ckgit_ckplots_check_override dir what)
  _ckgit_ckplots_require_tree("${dir}" "${what}")
  _ckgit_ckplots_setting(require CKPLOTS_REQUIRE_PIN)
  if(require STREQUAL "")
    set(require OFF)
  endif()
  _ckgit_ckplots_checkout_state(commit dirty "${dir}")
  set(problem "")
  if(commit STREQUAL "")
    if(EXISTS "${dir}/.ckplots-commit")
      file(STRINGS "${dir}/.ckplots-commit" commit LIMIT_COUNT 1)
      if(NOT commit STREQUAL CKGIT_CKPLOTS_COMMIT)
        set(problem "is a snapshot of ${commit}, not the pinned ${CKGIT_CKPLOTS_COMMIT}")
      endif()
    else()
      set(problem "is not a Git checkout, so its commit cannot be verified against the pinned ${CKGIT_CKPLOTS_COMMIT}")
    endif()
  elseif(NOT commit STREQUAL CKGIT_CKPLOTS_COMMIT)
    set(problem "has ${commit} checked out, not the pinned ${CKGIT_CKPLOTS_COMMIT}")
  elseif(NOT dirty STREQUAL "")
    set(problem "is the pinned commit but has local changes")
  endif()
  if(problem STREQUAL "")
    _ckgit_ckplots_note("ckplots: ${what} ${dir} (pinned ${CKGIT_CKPLOTS_COMMIT})")
  elseif(require)
    message(FATAL_ERROR "ckplots: ${what} ${dir} ${problem} (CKPLOTS_REQUIRE_PIN is on)")
  else()
    message(WARNING "ckplots: ${what} ${dir} ${problem}; building with it as it is")
  endif()
endfunction()

# Fetch exactly the pinned commit into `dir`, or reuse an earlier fetch that
# still is that commit. Fetching by hash needs no branch or tag; servers that
# refuse it are asked for all branches and tags instead.
function(_ckgit_ckplots_fetch dir)
  _ckgit_ckplots_find_git()
  if(NOT GIT_EXECUTABLE)
    message(FATAL_ERROR "ckplots: Git is needed to fetch the pinned ckplots; or set CKPLOTS_DIR "
      "(see third_party/ckplots/README.md)")
  endif()
  if(EXISTS "${dir}/.git")
    _ckgit_ckplots_checkout_state(commit dirty "${dir}")
    if(commit STREQUAL CKGIT_CKPLOTS_COMMIT AND dirty STREQUAL "")
      return()
    endif()
  endif()
  _ckgit_ckplots_setting(url CKPLOTS_URL)
  if(url STREQUAL "")
    set(url "${CKGIT_CKPLOTS_DEFAULT_URL}")
  endif()
  message(NOTICE "ckplots: fetching ${CKGIT_CKPLOTS_COMMIT} from ${url}")
  set(stage "${dir}.partial")
  file(REMOVE_RECURSE "${stage}")
  file(MAKE_DIRECTORY "${stage}")
  _ckgit_ckplots_git(result output "${stage}" init -q)
  if(result EQUAL 0)
    _ckgit_ckplots_git(result output "${stage}" fetch -q --depth 1 --no-tags "${url}" "${CKGIT_CKPLOTS_COMMIT}")
    if(NOT result EQUAL 0)
      _ckgit_ckplots_git(result output "${stage}" fetch -q --no-tags "${url}"
        "+refs/heads/*:refs/remotes/origin/*" "+refs/tags/*:refs/tags/*")
    endif()
  endif()
  if(result EQUAL 0)
    _ckgit_ckplots_git(result output "${stage}" -c advice.detachedHead=false
      checkout -q --detach "${CKGIT_CKPLOTS_COMMIT}^{commit}")
  endif()
  if(NOT result EQUAL 0)
    file(REMOVE_RECURSE "${stage}")
    message(FATAL_ERROR "ckplots: could not fetch ${CKGIT_CKPLOTS_COMMIT} from ${url}: ${output}\n"
      "Set CKPLOTS_DIR to a ckplots checkout, or CKPLOTS_URL to another copy of the "
      "repository (see third_party/ckplots/README.md).")
  endif()
  _ckgit_ckplots_checkout_state(commit dirty "${stage}")
  if(NOT commit STREQUAL CKGIT_CKPLOTS_COMMIT)
    file(REMOVE_RECURSE "${stage}")
    message(FATAL_ERROR "ckplots: the fetch from ${url} checked out '${commit}', not the pinned "
      "${CKGIT_CKPLOTS_COMMIT}")
  endif()
  file(REMOVE_RECURSE "${dir}")
  file(RENAME "${stage}" "${dir}")
endfunction()

# The ckplots source directory to build, by the order described above.
function(ckgit_ckplots_resolve out fetch_dir)
  _ckgit_ckplots_setting(explicit CKPLOTS_DIR)
  if(NOT explicit STREQUAL "")
    get_filename_component(explicit "${explicit}" ABSOLUTE)
    _ckgit_ckplots_check_override("${explicit}" "CKPLOTS_DIR")
    set(${out} "${explicit}" PARENT_SCOPE)
    return()
  endif()
  set(snapshot "${_ckgit_ckplots_root}/third_party/ckplots/source")
  if(EXISTS "${snapshot}")
    set(stamp "")
    if(EXISTS "${snapshot}/.ckplots-commit")
      file(STRINGS "${snapshot}/.ckplots-commit" stamp LIMIT_COUNT 1)
    endif()
    if(NOT stamp STREQUAL CKGIT_CKPLOTS_COMMIT)
      message(FATAL_ERROR "ckplots: ${snapshot} is not a snapshot of the pinned "
        "${CKGIT_CKPLOTS_COMMIT} (it records '${stamp}'); remove it or replace it")
    endif()
    _ckgit_ckplots_require_tree("${snapshot}" "the snapshot")
    _ckgit_ckplots_note("ckplots: bundled snapshot of ${CKGIT_CKPLOTS_COMMIT}")
    set(${out} "${snapshot}" PARENT_SCOPE)
    return()
  endif()
  foreach(candidate "${_ckgit_ckplots_root}/../ckplots" "${_ckgit_ckplots_root}/../../ckplots")
    if(EXISTS "${candidate}/CMakeLists.txt")
      get_filename_component(candidate "${candidate}" REALPATH)
      _ckgit_ckplots_check_override("${candidate}" "sibling checkout")
      set(${out} "${candidate}" PARENT_SCOPE)
      return()
    endif()
  endforeach()
  _ckgit_ckplots_fetch("${fetch_dir}")
  _ckgit_ckplots_note("ckplots: fetched ${CKGIT_CKPLOTS_COMMIT} into ${fetch_dir}")
  set(${out} "${fetch_dir}" PARENT_SCOPE)
endfunction()

# Write the pinned commit's files, exactly as committed, to `target`, with
# the .ckplots-commit stamp a snapshot is recognised by. Needs a Git
# repository that contains the commit; its checked-out state does not matter.
function(ckgit_ckplots_export target fetch_dir)
  get_filename_component(target "${target}" ABSOLUTE)
  set(source "")
  _ckgit_ckplots_setting(explicit CKPLOTS_DIR)
  if(NOT explicit STREQUAL "")
    get_filename_component(source "${explicit}" ABSOLUTE)
  else()
    foreach(candidate "${_ckgit_ckplots_root}/../ckplots" "${_ckgit_ckplots_root}/../../ckplots")
      if(source STREQUAL "" AND EXISTS "${candidate}/CMakeLists.txt")
        get_filename_component(source "${candidate}" REALPATH)
      endif()
    endforeach()
  endif()
  _ckgit_ckplots_find_git()
  set(has_commit 1)
  if(NOT source STREQUAL "" AND GIT_EXECUTABLE)
    _ckgit_ckplots_git(has_commit output "${source}" cat-file -e "${CKGIT_CKPLOTS_COMMIT}^{commit}")
  endif()
  if(source STREQUAL "" OR NOT has_commit EQUAL 0)
    _ckgit_ckplots_fetch("${fetch_dir}")
    set(source "${fetch_dir}")
  endif()
  set(archive "${fetch_dir}.export.tar")
  get_filename_component(archive_dir "${archive}" DIRECTORY)
  file(MAKE_DIRECTORY "${archive_dir}")
  _ckgit_ckplots_git(result output "${source}" archive --format=tar -o "${archive}" "${CKGIT_CKPLOTS_COMMIT}")
  if(NOT result EQUAL 0)
    message(FATAL_ERROR "ckplots: ${source} cannot export ${CKGIT_CKPLOTS_COMMIT}: ${output}")
  endif()
  file(REMOVE_RECURSE "${target}")
  file(MAKE_DIRECTORY "${target}")
  file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${target}")
  file(REMOVE "${archive}")
  file(WRITE "${target}/.ckplots-commit" "${CKGIT_CKPLOTS_COMMIT}\n")
  message(NOTICE "ckplots: wrote ${CKGIT_CKPLOTS_COMMIT} to ${target}")
endfunction()

if(CMAKE_SCRIPT_MODE_FILE STREQUAL CMAKE_CURRENT_LIST_FILE)
  if(NOT CKPLOTS_FETCH_DIR)
    message(FATAL_ERROR "ckplots: pass -DCKPLOTS_FETCH_DIR=<directory beneath the build directory>")
  endif()
  if(CKPLOTS_EXPORT_TO)
    ckgit_ckplots_export("${CKPLOTS_EXPORT_TO}" "${CKPLOTS_FETCH_DIR}")
  else()
    ckgit_ckplots_resolve(dir "${CKPLOTS_FETCH_DIR}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "${dir}")
  endif()
endif()
