/*
 * CaptureStore - the last run capture fetched from the STM32, for the
 * CSV download of the web interface.
 *
 * Filled by the link task (CaptureSink), read by the web task; the data is
 * kept in a file on LittleFS (no RAM buffer).
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "core/link_client.h"

namespace app
{

class CaptureStore : public vdm::CaptureSink
{
  public:
    bool captureBegin(const vdm_capture_info_t &info) override;
    void captureChunk(const vdm_capture_chunk_t &c) override;
    void captureEnd(const vdm_capture_info_t &info) override;

    /* info of the complete capture; false if there is none */
    bool info(vdm_capture_info_t &out) const;
    /* copies up to `n` edges / samples from `off` if the complete capture
     * still has sequence number `seq`; returns the number copied */
    uint16_t edges(uint16_t seq, uint16_t off, uint16_t n, uint16_t *iv, uint8_t *cls) const;
    uint16_t samples(uint16_t seq, uint16_t off, uint16_t n, int16_t *ma10) const;
};

/* after LittleFS is mounted */
void captureStoreInit();
CaptureStore &captureStore();

} // namespace app
