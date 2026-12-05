/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "app/capture_store.h"

#include <LittleFS.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

namespace app
{

namespace
{

/* The data goes to the flash file system, not to RAM (38 KB would be a
 * large part of the free heap). The file holds the edges (3 bytes each:
 * interval u16 LE, class) followed by the samples (i16 LE), in the order
 * they are fetched. */
constexpr const char *kPath = "/capture.bin";
constexpr const char *kTmpPath = "/capture.tmp";

SemaphoreHandle_t g_lock = nullptr;
File g_out;
uint32_t g_written = 0; /* bytes in the file being written */
bool g_ok = false;      /* the file being written has no gap */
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

uint32_t edgeBytes(const vdm_capture_info_t &i)
{
    return static_cast<uint32_t>(i.edges) * 3u;
}

/* LittleFS.remove() logs an error for a missing file. */
void removeIfExists(const char *path)
{
    if (LittleFS.exists(path)) {
        LittleFS.remove(path);
    }
}

} // namespace

void captureStoreInit()
{
    g_lock = xSemaphoreCreateMutex();
    removeIfExists(kTmpPath);
    removeIfExists(kPath); /* the info is not kept; the link task fetches again */
}

CaptureStore &captureStore()
{
    return g_store;
}

bool CaptureStore::captureBegin(const vdm_capture_info_t &info)
{
    Lock l;
    if (g_out) {
        g_out.close();
    }
    g_complete = false;
    g_info = info;
    removeIfExists(kTmpPath);
    g_out = LittleFS.open(kTmpPath, "w");
    g_written = 0;
    g_ok = static_cast<bool>(g_out);
    return g_ok;
}

void CaptureStore::captureChunk(const vdm_capture_chunk_t &c)
{
    Lock l;
    if (!g_ok) {
        return;
    }
    uint8_t buf[3u * VDM_CAPTURE_EDGES_PER_MSG];
    size_t n = 0;
    uint32_t at = 0;
    if (c.part == VDM_CAPTURE_PART_EDGES) {
        at = static_cast<uint32_t>(c.offset) * 3u;
        for (uint8_t k = 0; k < c.count; k++) {
            buf[n++] = static_cast<uint8_t>(c.iv_us[k]);
            buf[n++] = static_cast<uint8_t>(c.iv_us[k] >> 8);
            buf[n++] = c.cls[k];
        }
    } else {
        at = edgeBytes(g_info) + static_cast<uint32_t>(c.offset) * 2u;
        for (uint8_t k = 0; k < c.count; k++) {
            uint16_t v = static_cast<uint16_t>(c.ma10[k]);
            buf[n++] = static_cast<uint8_t>(v);
            buf[n++] = static_cast<uint8_t>(v >> 8);
        }
    }
    /* chunks arrive in order; anything else would leave a gap */
    if (at != g_written || g_out.write(buf, n) != n) {
        g_ok = false;
        return;
    }
    g_written += n;
}

void CaptureStore::captureEnd(const vdm_capture_info_t &info)
{
    Lock l;
    if (g_out) {
        g_out.close();
    }
    g_info = info;
    uint32_t want = edgeBytes(info) + static_cast<uint32_t>(info.samples) * 2u;
    g_complete = false;
    if (g_ok && g_written == want) {
        removeIfExists(kPath);
        g_complete = LittleFS.rename(kTmpPath, kPath);
    }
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
    n = n < 64u ? n : 64u;
    File f = LittleFS.open(kPath, "r");
    uint8_t buf[3u * 64u];
    if (!f || !f.seek(static_cast<uint32_t>(off) * 3u) || f.read(buf, n * 3u) != n * 3u) {
        return 0;
    }
    for (uint16_t k = 0; k < n; k++) {
        iv[k] = static_cast<uint16_t>(buf[3u * k] | (buf[3u * k + 1u] << 8));
        cls[k] = buf[3u * k + 2u];
    }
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
    n = n < 64u ? n : 64u;
    File f = LittleFS.open(kPath, "r");
    uint8_t buf[2u * 64u];
    if (!f || !f.seek(edgeBytes(g_info) + static_cast<uint32_t>(off) * 2u) ||
        f.read(buf, n * 2u) != n * 2u) {
        return 0;
    }
    for (uint16_t k = 0; k < n; k++) {
        ma10[k] = static_cast<int16_t>(buf[2u * k] | (buf[2u * k + 1u] << 8));
    }
    return n;
}

} // namespace app
