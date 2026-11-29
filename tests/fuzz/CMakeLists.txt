# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "Fuzzing requires the Clang compiler (libFuzzer)")
endif()

set(FUZZ_SANITIZER_FLAGS -fsanitize=fuzzer,address,undefined -fno-omit-frame-pointer)

function(add_fuzz_target name source)
    add_executable(${name} ${source})
    target_link_libraries(${name} PRIVATE nst)
    target_compile_options(${name} PRIVATE ${FUZZ_SANITIZER_FLAGS})
    target_link_options(${name} PRIVATE ${FUZZ_SANITIZER_FLAGS})
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
endfunction()

add_fuzz_target(fuzz_url_parse fuzz_url_parse.cpp)
add_fuzz_target(fuzz_raw_payload fuzz_raw_payload.cpp)
add_fuzz_target(fuzz_reading fuzz_reading.cpp)
add_fuzz_target(fuzz_snapshot fuzz_snapshot.cpp)

# Built from source instead of linking nst so libFuzzer instruments the request parser
add_executable(fuzz_actuation_request fuzz_actuation_request.cpp ../../src/private/actuation_protocol.cpp)
target_link_libraries(fuzz_actuation_request PRIVATE fmt::fmt nst::schemas_cpp)
target_compile_options(fuzz_actuation_request PRIVATE ${FUZZ_SANITIZER_FLAGS})
target_link_options(fuzz_actuation_request PRIVATE ${FUZZ_SANITIZER_FLAGS})
target_include_directories(fuzz_actuation_request PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../src ${CMAKE_CURRENT_SOURCE_DIR}/../../src/utils)
