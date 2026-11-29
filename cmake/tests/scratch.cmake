# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Scratch directories for the cmake -P suites in this directory.
#
# nst_test_scratch(<suite> <out-dir>)
#   Creates a directory for this invocation only and returns it. The root is
#   NST_CMAKE_TEST_DIR (ctest forwards the build tree's), else
#   $TMPDIR/nst-cmake-tests, else /tmp/nst-cmake-tests; never the current
#   directory. Below the root, <suite>-<16 random hex digits> is created the
#   way mkdtemp does it: a fresh name is drawn until one does not exist, and
#   nothing outside that one directory is ever removed, so two drivers
#   running at the same time (two developers, two CI jobs, two build trees
#   sharing TMPDIR) never see each other's fixtures.
#
# nst_test_scratch_remove(<dir>)
#   Removes <dir>; called on success only, so a failed run leaves its
#   fixtures for inspection (the failure message names the directory).
function(nst_test_scratch suite out_dir)
    if(DEFINED NST_CMAKE_TEST_DIR AND NST_CMAKE_TEST_DIR)
        set(_root "${NST_CMAKE_TEST_DIR}")
    elseif(DEFINED ENV{TMPDIR} AND NOT "$ENV{TMPDIR}" STREQUAL "")
        set(_root "$ENV{TMPDIR}/nst-cmake-tests")
    else()
        set(_root "/tmp/nst-cmake-tests")
    endif()
    # absolute, so the case processes (which inherit the working directory
    # but are given this path on their command line) and the messages agree;
    # symlinks are not resolved, fixtures compare them on purpose
    cmake_path(ABSOLUTE_PATH _root BASE_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" NORMALIZE)
    file(MAKE_DIRECTORY "${_root}")
    foreach(_attempt RANGE 1 100)
        string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef _run_id)
        set(_dir "${_root}/${suite}-${_run_id}")
        if(NOT EXISTS "${_dir}")
            file(MAKE_DIRECTORY "${_dir}")
            set(${out_dir} "${_dir}" PARENT_SCOPE)
            return()
        endif()
    endforeach()
    message(FATAL_ERROR "no free scratch directory name under ${_root} after 100 attempts")
endfunction()

function(nst_test_scratch_remove dir)
    if(dir AND IS_DIRECTORY "${dir}")
        file(REMOVE_RECURSE "${dir}")
    endif()
endfunction()
