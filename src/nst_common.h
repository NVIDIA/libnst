// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdint.h>

/**
 * @struct nst_window_reading
 * @brief Represents a collection of measurements within a time window
 */
struct nst_window_reading
{
    uint64_t start_ms; /**< Start timestamp of the measurement window */
    uint64_t end_ms;   /**< End timestamp of the measurement window */
    uint16_t nsamples; /**< Number of samples in the window */
    double min;        /**< Minimum value in the window */
    double max;        /**< Maximum value in the window */
    double average;    /**< Average value of all samples in the window */
};

#ifdef __cplusplus
using nst_window_reading_t = nst_window_reading;
#else
typedef struct nst_window_reading nst_window_reading_t;
#endif
