/*
 * Model - everything the ESP32 knows about the STM32 side.
 * Owned by the link task; other tasks work on copies (see app/shared.h).
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <stdint.h>

#include "vdm/link.h"

namespace vdm
{

enum class LinkState : uint8_t {
    Disconnected, /* no handshake yet, HELLO is sent periodically */
    Connected,
    Incompatible, /* STM32 speaks another protocol version */
    Updating,     /* STM32 firmware update in progress */
};

const char *linkStateName(LinkState s);

struct LinkStats {
    uint32_t requests = 0;
    uint32_t retries = 0;
    uint32_t timeouts = 0; /* requests given up after all retries */
    uint32_t link_ups = 0;
    uint32_t stm_reboots = 0; /* EVT_BOOT while connected */
    uint32_t events = 0;
    uint32_t evt_lost = 0;
    uint32_t hard_resets = 0;
};

struct LogEntry {
    uint32_t ms;
    uint8_t level; /* vdm_log_level_t */
    char text[VDM_LOG_TEXT_MAX + 1];
};

/* report of one motor run (EVT_MOVE) with the ESP time it arrived */
struct MoveEntry {
    uint32_t ms;
    vdm_evt_move_t m;
};

/* answer to a raw request (debug interface, LinkClient::rawRequest) */
struct RawResponse {
    uint16_t id = 0;       /* id of the request, 0: none yet */
    bool answered = false; /* false: no answer after all retries */
    uint8_t len = 0;
    uint8_t payload[VDM_PAYLOAD_MAX]{}; /* [status] [detail]? [body]? */
};

struct Model {
    static constexpr uint8_t kMaxSensors = 96;
    static constexpr uint8_t kLogSize = 16;
    static constexpr uint8_t kMoveLogSize = 32;

    LinkState state = LinkState::Disconnected;
    uint32_t state_since_ms = 0;
    LinkStats stats;
    uint32_t pause_left_s = 0; /* link paused for a failsafe test */

    bool hello_valid = false;
    vdm_hello_t hello{};

    bool valves_valid = false;
    vdm_valve_state_t valves[VDM_MAX_CHANNELS]{};
    bool detail_valid[VDM_MAX_CHANNELS]{};
    vdm_valve_detail_t details[VDM_MAX_CHANNELS]{};
    bool calibration_valid[VDM_MAX_CHANNELS]{};
    vdm_evt_calibration_t calibration[VDM_MAX_CHANNELS]{};

    uint8_t sensor_total = 0;
    vdm_sensor_value_t sensors[kMaxSensors]{};
    uint32_t sensors_ms = 0;
    bool scan_valid = false;
    vdm_evt_scan_done_t scan{};

    bool sys_valid = false;
    vdm_system_config_t sys{};
    bool motor_valid = false;
    vdm_motor_params_t motor{};
    bool diag_valid = false;
    vdm_diag_t diag{};

    LogEntry log[kLogSize]{};
    uint8_t log_head = 0;
    uint8_t log_count = 0;

    void addLog(uint32_t ms, uint8_t level, const char *text, size_t len);

    /* last motor runs of all channels, oldest first */
    MoveEntry moves[kMoveLogSize]{};
    uint8_t move_head = 0;
    uint8_t move_count = 0;
    uint32_t move_seq = 0; /* number of runs received */

    void addMove(uint32_t ms, const vdm_evt_move_t &m);

    RawResponse raw;

    /* run capture (CAPTURE / EVT_CAPTURE); the data itself goes to the
     * CaptureSink of the LinkClient */
    bool capture_valid = false;
    vdm_capture_info_t capture{};
    bool capture_fetching = false;
    uint16_t capture_edges_got = 0;
    uint16_t capture_samples_got = 0;
    bool capture_complete = false;         /* the sink holds all data of `capture.seq` */
    char capture_error[48] = {};           /* why the last fetch failed, empty if it did not */
    const MoveEntry &move(uint8_t i) const /* 0 = oldest */
    {
        return moves[(move_head + i) % kMoveLogSize];
    }
};

} // namespace vdm
