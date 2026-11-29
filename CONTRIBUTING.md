# Contributing to libnst

Thanks for contributing to `libnst`, the NVIDIA Streaming Telemetry (NST) C++
telemetry protocol library used by the broader Zapp project.

`libnst` lives in the zapp monorepo under `libnst/`. The overall contribution
workflow and commit conventions are the same as the rest of the repo; see the
monorepo's top-level `CONTRIBUTING.md`. This document covers the
libnst-specific build and validation commands and the Developer Certificate of
Origin (DCO) sign-off required for every contribution. Changes are proposed as
GitHub pull requests against `main`.

## Local setup and validation

Use [`README.md`](README.md) as the source of truth for build, test, and runtime
usage instructions. Run all commands from the **repo root**; Bazel is the primary
entry point (it drives the CMake build):

```bash
bazel run  //libnst:build     # Release build + package
bazel test //libnst:test      # unit tests (ctest)
bazel test //libnst:lint      # clang-format + clang-tidy + cppcheck
bazel run  //libnst:format    # apply formatting fixes
bazel run  //libnst:clean     # remove CMake trees + run `bazel clean`
```

`bazel clean` on its own only clears Bazel's output base. `bazel run
//libnst:clean` does a full reset: it removes the CMake trees under
`libnst/_out/` and `libnst/build/` and then runs `bazel clean` for you.

Install the pre-commit hooks so formatting, license headers and other checks
run automatically before each commit:

```bash
pre-commit install
```

If you prefer to drive CMake directly (for example when debugging the CMake
configuration itself), the equivalent out-of-source build is:

```bash
cmake -S libnst -B libnst/_out/cmake -DCMAKE_BUILD_TYPE=Debug
cmake --build libnst/_out/cmake
cd libnst/_out/cmake && ctest --output-on-failure
```

Update license headers:

Check for license header violations:

```bash
scripts/license/licenser.py --check --base-ref origin/main
```

Apply license header fixes:

```bash
scripts/license/licenser.py --base-ref origin/main
```

## CI expectations

CI validates pull requests with checks including:

- formatting
- license headers
- unit tests (`test_nst` / `ctest`)
- sanitizer, valgrind, and fuzz test jobs
- packaging and additional security/compliance scans

CI checks are continuously evolving as the project matures.
Passing CI is a prerequisite for human review.

Running the commands in this document before opening a merge request helps
keep review cycles short.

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
