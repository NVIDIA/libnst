#!/bin/sh
# SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
# Run a command under a private D-Bus session bus. Exit 77 = skipped.
command -v dbus-run-session >/dev/null 2>&1 || { echo "skip: dbus-run-session not found"; exit 77; }
exec dbus-run-session -- "$@"
