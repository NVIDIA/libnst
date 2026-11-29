// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Private caller-side conversion shared by the C and C++ demos. */
static inline bool parse_system_uuid(const char *text, uint8_t *uuid)
{
    unsigned cursor = 0;
    for(unsigned i = 0; i < 16; ++i)
    {
        if(cursor == 8 || cursor == 13 || cursor == 18 || cursor == 23)
        {
            if(text[cursor] != '-')
                return false;
            ++cursor;
        }
        unsigned byte = 0;
        for(unsigned digit = 0; digit < 2; ++digit)
        {
            const char c = text[cursor++];
            unsigned value;
            if(c >= '0' && c <= '9')
                value = (unsigned)(c - '0');
            else if(c >= 'a' && c <= 'f')
                value = (unsigned)(c - 'a') + 10;
            else if(c >= 'A' && c <= 'F')
                value = (unsigned)(c - 'A') + 10;
            else
                return false;
            byte = byte * 16 + value;
        }
        uuid[i] = (uint8_t)byte;
    }
    return text[cursor] == '\0';
}
