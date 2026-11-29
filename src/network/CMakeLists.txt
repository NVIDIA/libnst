# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

find_package(Threads REQUIRED)

# Every network protocol behind the NetworkTransport interface. Compiled into
# libnst and statically into the gateway; consumers also link nst_uri directly
# because object files only reach direct linkers.
set(nst_network_sources
    "network_transport.cpp"
    "network_transport.h"
    "network_transport_tcp.cpp"
    "network_transport_tcp.h"
    "network_transport_udp.cpp"
    "network_transport_udp.h"
    "socket.cpp"
    "socket.h"
    "stream_record_parser.h"
)
if(NST_ENABLE_QUIC)
    list(APPEND nst_network_sources "network_transport_quic.cpp" "network_transport_quic.h")
endif()

function(add_nst_network target enable_statistics)
    add_library(${target} OBJECT ${nst_network_sources})
    target_include_directories(${target}
        PUBLIC
            "${CMAKE_CURRENT_SOURCE_DIR}"
        PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/.."
            "${CMAKE_CURRENT_SOURCE_DIR}/../utils"
    )

    target_link_libraries(${target}
        PUBLIC
            Threads::Threads
            nst_uri
        PRIVATE
            fmt::fmt
    )
    nst_link_msquic(${target})
    # Internal to each library that links it: keeps libnst.so from exporting a
    # second copy next to the one linked statically into the gateway.
    set_target_properties(${target} PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES
    )
    # NetworkTransport's layout depends on statistics, so every consumer must agree.
    if(enable_statistics)
        target_link_libraries(${target} PUBLIC nst_statistics)
    endif()
endfunction()

add_nst_network(nst_network ${NST_ENABLE_STATISTICS})
# Tools always collect statistics; share objects when production statistics are enabled.
if(NST_ENABLE_STATISTICS)
    add_library(nst_tools_network ALIAS nst_network)
else()
    add_nst_network(nst_tools_network ON)
endif()
