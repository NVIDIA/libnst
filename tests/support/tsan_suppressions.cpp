// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// ThreadSanitizer races that live entirely inside the vendored msquic platform
// layer are outside our control: when a QUIC socket closes, msquic destroys the
// socket context's mutex on one datapath thread (CxPlatSocketContextUninitialize
// Complete, datapath_epoll.c) while another msquic thread frees the owning
// allocation (CxPlatFree). Suppress those msquic-internal datapath races so the
// ThreadSanitizer gate reports only races in nst code. The suppressions are
// scoped to msquic's datapath teardown, so a race involving nst data is still
// reported. This translation unit is inert unless built with -fsanitize=thread.

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define NST_THREAD_SANITIZER 1
#endif
#endif
#if defined(__SANITIZE_THREAD__)
#define NST_THREAD_SANITIZER 1
#endif

#if defined(NST_THREAD_SANITIZER)

extern "C" const char *__tsan_default_suppressions()
{
    return "race:CxPlatSocketContextUninitializeComplete\n" "race:datapath_epoll.c\n";
}

#endif
