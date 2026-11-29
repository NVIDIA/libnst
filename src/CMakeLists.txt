# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

add_subdirectory("common")
add_subdirectory("network")

set(CURRENT_SCHEMA_VERSION "v1")

# FlatBuffers output is committed under api/generated: the generated schema
# headers (v1/) and the header-only FlatBuffers runtime they include
# (flatbuffers/). The build never runs flatc and needs neither the NST .fbs
# schemas nor third_party/flatbuffers.
add_library(nst_schemas_cpp INTERFACE)
add_library(nst::schemas_cpp ALIAS nst_schemas_cpp)
target_include_directories(nst_schemas_cpp INTERFACE
    "$<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/api/generated>")

# The manual regeneration and freshness targets share a staging build using
# the FlatBuffers compiler and runtime from third_party/flatbuffers.
# After the nst/libnst split the default becomes ../nst/api/flatbuffer.
set(NST_FBS_DIR "${PROJECT_SOURCE_DIR}/../api/flatbuffer" CACHE PATH
    "NST FlatBuffers schema directory used by nst_generate_flatbuffers")
set(_nst_flatbuffers_src "${PROJECT_SOURCE_DIR}/third_party/flatbuffers")
if(NOT EXISTS "${NST_FBS_DIR}")
  message(STATUS "nst_generate_flatbuffers unavailable: NST_FBS_DIR ${NST_FBS_DIR} does not exist")
elseif(NOT EXISTS "${_nst_flatbuffers_src}/CMakeLists.txt")
  message(STATUS "nst_generate_flatbuffers unavailable: ${_nst_flatbuffers_src} is missing")
elseif(CMAKE_CROSSCOMPILING)
  message(STATUS "nst_generate_flatbuffers unavailable: flatc cannot run in a cross build")
else()
  set(FLATBUFFERS_BUILD_FLATLIB OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_FLATC ON CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_FLATHASH OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_GRPCTEST OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_BUILD_SHAREDLIB OFF CACHE BOOL "" FORCE)
  set(FLATBUFFERS_INSTALL OFF CACHE BOOL "" FORCE)
  include(FetchContent)
  include("${CMAKE_SOURCE_DIR}/cmake/vendored.cmake")
  FetchContent_Declare(flatbuffers SOURCE_DIR "${_nst_flatbuffers_src}")
  nst_without_coverage_begin()
  FetchContent_MakeAvailable(flatbuffers)
  nst_without_coverage_end()
  set_target_properties(flatc PROPERTIES EXCLUDE_FROM_ALL TRUE)
  # The project applies -Werror globally; don't enforce it on vendored sources.
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    target_compile_options(flatc PRIVATE -Wno-error)
  endif()

  set(_nst_flatbuffers_stage "${CMAKE_CURRENT_BINARY_DIR}/flatbuffers-artifacts")
  set(_nst_generated_dir "${_nst_flatbuffers_stage}/api/generated")
  set(_nst_schema_db_fbs "${NST_FBS_DIR}/schemadb/${CURRENT_SCHEMA_VERSION}/schema_db.fbs")
  # Transitive includes of flatbuffers/flatbuffers.h, the only FlatBuffers
  # header the generated code and libnst include.
  set(_nst_flatbuffers_runtime "")
  foreach(_header IN ITEMS allocator array base buffer buffer_ref default_allocator
      detached_buffer flatbuffer_builder flatbuffers stl_emulation string struct
      table vector vector_downward verifier)
    list(APPEND _nst_flatbuffers_runtime
        "${_nst_flatbuffers_src}/include/flatbuffers/${_header}.h")
  endforeach()
  file(GLOB _nst_schema_db_json CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/schema_db/*.json")
  list(FILTER _nst_schema_db_json EXCLUDE REGEX "\\.schema\\.json$")
  add_custom_target(nst_stage_flatbuffers
      COMMAND "${CMAKE_COMMAND}" -E rm -rf "${_nst_flatbuffers_stage}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_nst_flatbuffers_stage}/schema_db"
      COMMAND flatc --cpp --gen-mutable -o "${_nst_generated_dir}/${CURRENT_SCHEMA_VERSION}"
          "${NST_FBS_DIR}/telemetry/${CURRENT_SCHEMA_VERSION}/nst.fbs"
          "${NST_FBS_DIR}/actuation/${CURRENT_SCHEMA_VERSION}/actuation.fbs"
          "${_nst_schema_db_fbs}"
      COMMAND "${CMAKE_COMMAND}" -E make_directory "${_nst_generated_dir}/flatbuffers"
      COMMAND "${CMAKE_COMMAND}" -E copy ${_nst_flatbuffers_runtime} "${_nst_generated_dir}/flatbuffers/"
      COMMAND flatc --binary --no-warnings -o "${_nst_flatbuffers_stage}/schema_db"
          "${_nst_schema_db_fbs}" ${_nst_schema_db_json}
      DEPENDS flatc
      COMMENT "Regenerating FlatBuffers code from ${NST_FBS_DIR}"
      VERBATIM)

  set(_nst_flatbuffers_sync
      "-DSOURCE_DIR=${PROJECT_SOURCE_DIR}"
      "-DSTAGING_DIR=${_nst_flatbuffers_stage}")
  add_custom_target(nst_generate_flatbuffers
      COMMAND "${CMAKE_COMMAND}" ${_nst_flatbuffers_sync} -DUPDATE=ON
          -P "${PROJECT_SOURCE_DIR}/cmake/flatbuffers-artifacts.cmake"
      DEPENDS nst_stage_flatbuffers
      VERBATIM)
  add_custom_target(nst_check_flatbuffers
      COMMAND "${CMAKE_COMMAND}" ${_nst_flatbuffers_sync}
          -P "${PROJECT_SOURCE_DIR}/cmake/flatbuffers-artifacts.cmake"
      DEPENDS nst_stage_flatbuffers
      VERBATIM)
endif()

add_subdirectory("schema_database")

add_library(nst)
target_sources(nst
    PRIVATE
        "private/actuation.cpp"
        "private/actuation.h"
        "private/actuation_protocol.cpp"
        "private/actuation_protocol.h"
        "private/device.cpp"
        "private/device.h"
        "private/sensor_manifest.cpp"
        "private/sensor_manifest.h"
        "private/nst.cpp"
        "private/nst.h"
        "private/nst_c_context.h"
        "private/raw_payload.h"
        "private/reading.cpp"
        "private/reading.h"
        "private/snapshot.cpp"
        "private/snapshot.h"
        "utils/misc.cpp"
        "utils/misc.h"
        "utils/raii.h"
        "utils/throw_error.h"
        "nst_c.cpp"
        "nst_defs.h"
    PUBLIC FILE_SET public_api
        TYPE HEADERS
        FILES
            "nst_api.h"
            "nst_c.h"
            "nst_common.h"
)

target_compile_definitions(nst
    PRIVATE
    NST_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
    NST_VERSION_MINOR=${PROJECT_VERSION_MINOR}
    NST_VERSION_PATCH=${PROJECT_VERSION_PATCH}
)

set_target_properties(nst PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
)

target_include_directories(nst
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}
    "network"
    "utils"
)

find_package(Threads REQUIRED)

target_link_libraries(nst ${libs}
    PRIVATE
    fmt::fmt
    Threads::Threads
    nst_network
    nst_schema_database
    nst_uri
    nst::schemas_cpp
)
nst_link_msquic(nst)
if(BUILD_SHARED_LIBS)
    # MsQuic is linked statically here and in libnst_gateway. Hide it so the two
    # copies are not interposed when one process loads both libraries.
    target_link_options(nst PRIVATE "LINKER:--exclude-libs,ALL")
endif()
if(NST_ENABLE_STATISTICS)
    target_link_libraries(nst PUBLIC nst_statistics)
endif()

install(TARGETS nst
        EXPORT nst-targets
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT libnst
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT libnst
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT libnst
        FILE_SET public_api DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}" COMPONENT libnst)

# Same runtime artifacts for the QA-only package (nstigator links libnst).
install(TARGETS nst
        ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT libnst_qa
        LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}" COMPONENT libnst_qa
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT libnst_qa)

# Separate libnst_gateway library (UDP/TCP input to UDP/QUIC output forwarder).
add_subdirectory("gateway")
