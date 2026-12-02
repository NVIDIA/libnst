# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

# Installs the committed schema databases (<name>.bin, compiled from <name>.json by the
# nst_generate_flatbuffers target) that libnst loads.
file(GLOB _binaries CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/*.bin")
if(NOT _binaries)
    message(FATAL_ERROR "${CMAKE_CURRENT_SOURCE_DIR} has no compiled .bin schema databases")
endif()
set(NST_SCHEMA_DB_BINARY_DIR "${CMAKE_CURRENT_SOURCE_DIR}" PARENT_SCOPE)

install(FILES ${_binaries} DESTINATION "${CMAKE_INSTALL_DATADIR}/libnst" COMPONENT libnst)
# The QA scripts ship whether or not unit tests are built; the authored JSON gives
# scripts/qa/e2e/test_schema_db.sh its expected sensor IDs and types.
list(TRANSFORM _binaries REPLACE "\\.bin$" ".json" OUTPUT_VARIABLE _sources)
install(FILES ${_binaries} ${_sources} DESTINATION "${CMAKE_INSTALL_DATADIR}/libnst" COMPONENT libnst_qa)
