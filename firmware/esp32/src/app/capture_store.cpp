/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "app/capture_store.h"

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdlib.h>
#include <string.h>

namespace app
{

namespace
{

/* three blocks instead of one of 38 KB: easier to get on a used heap */
struct Data {
    uint16_t *iv_us;
    uint8_t *cls;
    int16_t *ma10;
};

SemaphoreHandle_t g_lock = nullptr;
Data g_buf{};
Data *g_data = nullptr;
vdm_capture_info_t g_info{};
bool g_complete = false;
CaptureStore g_store;

struct Lock {
    Lock()
    {
        xSemaphoreTake(g_lock, portMAX_DELAY);
    }
    ~Lock()
    {
        xSemaphoreGive(g_lock);
    }
};

} // namespace

bool captureStoreInit()
{
    g_lock = xSemaphoreCreateMutex();
    g_buf.iv_us = static_cast<uint16_t *>(malloc(VDM_CAPTURE_MAX_EDGES * sizeof(uint16_t)));
    g_buf.cls = static_cast<uint8_t *>(malloc(VDM_CAPTURE_MAX_EDGES));
    g_buf.ma10 = static_cast<int16_t *>(malloc(VDM_CAPTURE_MAX_SAMPLES * sizeof(int16_t)));
    if (g_buf.iv_us == nullptr || g_buf.cls == nullptr || g_buf.ma10 == nullptr) {
        free(g_buf.iv_us);
        free(g_buf.cls);
        free(g_buf.ma10);
        g_buf = Data{};
        return false;
    }
    g_data = &g_buf;
    return true;
}

CaptureStore &captureStore()
{
    return g_store;
}

bool CaptureStore::captureBegin(const vdm_capture_info_t &info)
{
    Lock l;
    g_info = info;
    g_complete = false;
    return g_data != nullptr;
}

void CaptureStore::captureChunk(const vdm_capture_chunk_t &c)
{
    Lock l;
    if (g_data == nullptr) {
        return;
    }
    for (uint8_t k = 0; k < c.count; k++) {
        uint32_t i = static_cast<uint32_t>(c.offset) + k;
        if (c.part == VDM_CAPTURE_PART_EDGES && i < VDM_CAPTURE_MAX_EDGES) {
            g_data->iv_us[i] = c.iv_us[k];
            g_data->cls[i] = c.cls[k];
        } else if (c.part == VDM_CAPTURE_PART_SAMPLES && i < VDM_CAPTURE_MAX_SAMPLES) {
            g_data->ma10[i] = c.ma10[k];
        }
    }
}

void CaptureStore::captureEnd(const vdm_capture_info_t &info)
{
    Lock l;
    g_info = info;
    g_complete = g_data != nullptr;
}

bool CaptureStore::info(vdm_capture_info_t &out) const
{
    Lock l;
    out = g_info;
    return g_complete;
}

uint16_t CaptureStore::edges(uint16_t seq, uint16_t off, uint16_t n, uint16_t *iv,
                             uint8_t *cls) const
{
    Lock l;
    if (!g_complete || g_info.seq != seq || off >= g_info.edges) {
        return 0;
    }
    uint16_t left = static_cast<uint16_t>(g_info.edges - off);
    n = n < left ? n : left;
    memcpy(iv, &g_data->iv_us[off], n * sizeof(uint16_t));
    memcpy(cls, &g_data->cls[off], n);
    return n;
}

uint16_t CaptureStore::samples(uint16_t seq, uint16_t off, uint16_t n, int16_t *ma10) const
{
    Lock l;
    if (!g_complete || g_info.seq != seq || off >= g_info.samples) {
        return 0;
    }
    uint16_t left = static_cast<uint16_t>(g_info.samples - off);
    n = n < left ? n : left;
    memcpy(ma10, &g_data->ma10[off], n * sizeof(int16_t));
    return n;
}

} // namespace app
