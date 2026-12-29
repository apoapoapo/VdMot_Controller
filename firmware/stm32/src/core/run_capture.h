/*
 * RunCapture - every pulse edge and the motor current of the runs of one
 * job, for offline analysis of the pulse detection (GET_CAPTURE).
 *
 * Written from the interrupt handlers while a run is active, read by the
 * main loop once the job is done.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <stdint.h>

#include "vdm/link.h"

namespace vdm
{

struct RunCapture {
    uint16_t iv_us[VDM_CAPTURE_MAX_EDGES];
    uint8_t cls[VDM_CAPTURE_MAX_EDGES];
    int16_t ma10[VDM_CAPTURE_MAX_SAMPLES];
    volatile uint16_t edges = 0;
    volatile uint16_t samples = 0;
    volatile bool overflow = false;

    void clear()
    {
        edges = 0;
        samples = 0;
        overflow = false;
    }
    void edge(uint32_t iv, uint8_t c)
    {
        uint16_t n = edges;
        if (n >= VDM_CAPTURE_MAX_EDGES) {
            overflow = true;
            return;
        }
        iv_us[n] = iv > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(iv);
        cls[n] = c;
        edges = static_cast<uint16_t>(n + 1u);
    }
    void sample(int16_t v)
    {
        uint16_t n = samples;
        if (n >= VDM_CAPTURE_MAX_SAMPLES) {
            overflow = true;
            return;
        }
        ma10[n] = v;
        samples = static_cast<uint16_t>(n + 1u);
    }
};

} // namespace vdm
