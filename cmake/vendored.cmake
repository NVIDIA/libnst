# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Drop Debug coverage instrumentation around a vendored add_subdirectory.
# Child directories copy CMAKE_<LANG>_FLAGS when they are entered, so the
# matching end call must run in the same directory scope. These are macros
# because a function would hide the flag change from add_subdirectory.

macro(nst_without_coverage_begin)
    set(_nst_cov_c "${CMAKE_C_FLAGS}")
    set(_nst_cov_cxx "${CMAKE_CXX_FLAGS}")
    string(REPLACE "--coverage" "" CMAKE_C_FLAGS "${CMAKE_C_FLAGS}")
    string(REPLACE "--coverage" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    string(REPLACE "-fprofile-update=atomic" "" CMAKE_C_FLAGS "${CMAKE_C_FLAGS}")
    string(REPLACE "-fprofile-update=atomic" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endmacro()

macro(nst_without_coverage_end)
    set(CMAKE_C_FLAGS "${_nst_cov_c}")
    set(CMAKE_CXX_FLAGS "${_nst_cov_cxx}")
endmacro()
