# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0

SUMMARY = "NVIDIA Streaming Telemetry (NST) Client Library"
DESCRIPTION = "NST library implementing the NST base specification"
LICENSE = "Apache-2.0 & MIT"
LIC_FILES_CHKSUM = "file://LICENSE;md5=00e3cbfcda0605fe592210d0b1d1652c \
                    file://third_party/msquic/LICENSE;md5=ee51f94efd0db5b258b5b1b8107fea02 \
                    file://third_party/msquic/submodules/openssl/LICENSE.txt;md5=c75985e733726beaba57bc5253e96d04"
PV = "0.1.0"
PR = "r1"

# libnst source is expected to be placed next to this recipe at
# ${THISDIR}/files/libnst-src (a standard BitBake FILESPATH location).
# fmt, MsQuic, and OpenSSL are already in that tree under third_party/, and
# the header-only FlatBuffers runtime under api/generated/.
SRC_URI = "file://libnst-src"

S = "${UNPACKDIR}/libnst-src"
# OpenSSL is built from the vendored 3.6.5 tree. The source package already
# contains generated C++ and schema databases, so no host flatc is required.
DEPENDS += "openssl-native perl-native"

inherit cmake

TARGET_CXXFLAGS += "-ffile-prefix-map=${UNPACKDIR}=/usr/src/debug/${PN}"

EXTRA_OECMAKE:append = "\
    -DCMAKE_BUILD_TYPE=Release \
    -DNST_GENERATE_DOCS=OFF \
    -DNST_ENABLE_TESTS=OFF \
    -DFETCHCONTENT_FULLY_DISCONNECTED=ON \
"
OECMAKE_SOURCEPATH = "${S}"
