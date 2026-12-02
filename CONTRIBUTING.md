# Contributing to libnst

Thanks for contributing to `libnst`, the NVIDIA Streaming Telemetry (NST) C
and C++ client library.

This document covers the build and validation commands to run before
submitting a change, and the Developer Certificate of Origin (DCO) sign-off
required for every contribution.

## Local setup and validation

Use [`README.md`](README.md) as the source of truth for build, test, and
runtime usage instructions, including the required host tools.

After cloning, populate the third-party submodules. Do not pass
`--recursive`; libnst does not use MsQuic's nested submodules.

```bash
git submodule update --init
```

Configure a Debug build, build it, and run the unit tests:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
cd build && ctest --output-on-failure
```

From the same build directory, run the gateway process integration test,
which is not registered with CTest, and check that the API documentation
still builds (requires Doxygen):

```bash
cmake --build . --target run_gateway_integration_test
cmake --build . --target doxygen
```

Add or update tests for behavior changes.

## Signing your work (DCO)

All contributions are subject to the Developer Certificate of Origin (DCO)
v1.1 and must be signed off.

```text
Developer Certificate of Origin
Version 1.1

Copyright (C) 2004, 2006 The Linux Foundation and its contributors.

Everyone is permitted to copy and distribute verbatim copies of this
license document, but changing it is not allowed.


Developer's Certificate of Origin 1.1

By making a contribution to this project, I certify that:

(a) The contribution was created in whole or in part by me and I
    have the right to submit it under the open source license
    indicated in the file; or

(b) The contribution is based upon previous work that, to the best
    of my knowledge, is covered under an appropriate open source
    license and I have the right under that license to submit that
    work with modifications, whether created in whole or in part
    by me, under the same open source license (unless I am
    permitted to submit under a different license), as indicated
    in the file; or

(c) The contribution was provided directly to me by some other
    person who certified (a), (b) or (c) and I have not modified
    it.

(d) I understand and agree that this project and the contribution
    are public and that a record of the contribution (including all
    personal information I submit with it, including my sign-off) is
    maintained indefinitely and may be redistributed consistent with
    this project or the open source license(s) involved.
```

Use `--signoff` (or `-s`) on every commit:

```bash
git commit -s -m "Short imperative commit subject"
```

This appends:

```text
Signed-off-by: Your Name <your@email.com>
```
