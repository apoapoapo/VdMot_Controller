/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "core/link_client.h"

#include <stdio.h>
#include <string.h>

#include "vdm/codec.h"

namespace vdm
{

LinkClient::LinkClient(ByteSink &out) : out_(out)
{
    vdm_rx_init(&rx_);
}

/* ---------------------------------------------------------------------- */
/* Commands                                                                */
/* ---------------------------------------------------------------------- */

bool LinkClient::enqueue(uint8_t msg, const uint8_t *payload, size_t len)
{
    if (q_count_ == kQueueSize || len > sizeof(Request::payload)) {
        return false;
    }
    Request &r = queue_[(q_head_ + q_count_) % kQueueSize];
    r.msg = msg;
    r.raw_id = 0;
    r.len = static_cast<uint8_t>(len);
    if (len > 0) {
        memcpy(r.payload, payload, len);
    }
    q_count_++;
    return true;
}

bool LinkClient::rawRequest(uint16_t id, uint8_t msg, const uint8_t *payload, size_t len)
{
    if (id == 0 || msg >= VDM_EVT_BOOT || !enqueue(msg, payload, len)) {
        return false;
    }
    queue_[(q_head_ + q_count_ - 1u) % kQueueSize].raw_id = id;
    return true;
}

bool LinkClient::enqueueMask(uint8_t msg, uint16_t mask)
{
    uint8_t b[2];
    size_t n = 0;
    return vdm_enc_mask(mask, b, sizeof(b), &n) && enqueue(msg, b, n);
}

bool LinkClient::setTarget(uint8_t channel, uint16_t target)
{
    if (channel >= VDM_MAX_CHANNELS || target > VDM_POS_MAX) {
        return false;
    }
    uint16_t bit = static_cast<uint16_t>(1u << channel);
    desired_[channel] = target;
    desired_valid_ |= bit;
    desired_dirty_ |= bit;
    return true;
}

bool LinkClient::calibrate(uint16_t mask)
{
    return enqueueMask(VDM_MSG_CALIBRATE, mask);
}

bool LinkClient::reference(uint16_t mask, uint8_t endstop)
{
    uint8_t b[3];
    size_t n = 0;
    return vdm_enc_reference(mask, endstop, b, sizeof(b), &n) && enqueue(VDM_MSG_REFERENCE, b, n);
}

bool LinkClient::detect(uint16_t mask)
{
    return enqueueMask(VDM_MSG_DETECT, mask);
}

bool LinkClient::stop(uint16_t mask)
{
    /* the STM32 sets the target to the reached position: forget ours */
    desired_valid_ &= static_cast<uint16_t>(~mask);
    desired_dirty_ &= static_cast<uint16_t>(~mask);
    return enqueueMask(VDM_MSG_STOP, mask);
}

bool LinkClient::setChannels(uint16_t mask)
{
    return enqueueMask(VDM_MSG_SET_CHANNELS, mask);
}

bool LinkClient::captureArm(uint8_t channel)
{
    uint8_t b[1];
    size_t n = 0;
    if (!vdm_enc_capture_arm(channel, b, sizeof(b), &n)) {
        return false;
    }
    return enqueue(VDM_MSG_CAPTURE, b, n);
}

void LinkClient::captureStop()
{
    cap_part_ = 0;
    model_.capture_fetching = false;
}

void LinkClient::captureFail(const char *why)
{
    captureStop();
    snprintf(model_.capture_error, sizeof(model_.capture_error), "%s", why);
    char msg[80];
    int n = snprintf(msg, sizeof(msg), "capture: %s", why);
    model_.addLog(last_contact_ms_, VDM_LOG_WARN, msg, static_cast<size_t>(n));
}

void LinkClient::captureStart()
{
    const vdm_capture_info_t &info = model_.capture;
    model_.capture_complete = false;
    model_.capture_error[0] = '\0';
    model_.capture_edges_got = 0;
    model_.capture_samples_got = 0;
    if (!capture_sink_->captureBegin(info)) {
        captureFail("no memory on the ESP32 for the data");
        return;
    }
    model_.capture_fetching = true;
    cap_part_ = info.edges > 0 ? VDM_CAPTURE_PART_EDGES : VDM_CAPTURE_PART_SAMPLES;
    cap_off_ = 0;
    if (cap_part_ == VDM_CAPTURE_PART_SAMPLES && info.samples == 0) {
        captureStop();
        model_.capture_complete = true;
        capture_sink_->captureEnd(info);
    }
}

bool LinkClient::captureFetch()
{
    if (capture_sink_ == nullptr || !model_.capture_valid ||
        model_.capture.state != VDM_CAPTURE_DONE || cap_part_ != 0) {
        return false;
    }
    captureStart();
    return true;
}

void LinkClient::onCaptureInfo(const vdm_capture_info_t &info)
{
    bool same = model_.capture_valid && model_.capture.seq == info.seq;
    model_.capture = info;
    model_.capture_valid = true;
    if (info.state != VDM_CAPTURE_DONE) {
        if (!same) {
            model_.capture_complete = false;
        }
        captureStop();
        return;
    }
    if (capture_sink_ == nullptr || (same && (model_.capture_complete || cap_part_ != 0))) {
        return;
    }
    captureStart();
}

void LinkClient::onCaptureChunk(uint8_t status, const uint8_t *body, size_t len)
{
    if (cap_part_ == 0 || capture_sink_ == nullptr) {
        return;
    }
    static vdm_capture_chunk_t c;
    const vdm_capture_info_t &info = model_.capture;
    if (status != VDM_OK) {
        char why[40];
        snprintf(why, sizeof(why), "fetch aborted, STM32 status %u", status);
        captureFail(why);
        return;
    }
    if (vdm_dec_capture_chunk(body, len, &c) != VDM_OK || c.seq != info.seq ||
        c.part != cap_part_ || c.offset != cap_off_ || c.count == 0) {
        captureFail("fetch aborted, unexpected data");
        return;
    }
    capture_sink_->captureChunk(c);
    cap_off_ = static_cast<uint16_t>(cap_off_ + c.count);
    if (cap_part_ == VDM_CAPTURE_PART_EDGES) {
        model_.capture_edges_got = cap_off_;
        if (cap_off_ >= info.edges) {
            cap_part_ = VDM_CAPTURE_PART_SAMPLES;
            cap_off_ = 0;
        }
    } else {
        model_.capture_samples_got = cap_off_;
    }
    if (cap_part_ == VDM_CAPTURE_PART_SAMPLES && cap_off_ >= info.samples) {
        captureStop();
        model_.capture_complete = true;
        capture_sink_->captureEnd(info);
        char msg[80];
        int n = snprintf(msg, sizeof(msg), "capture: valve %u fetched (%u edges, %u samples)",
                         info.channel + 1u, info.edges, info.samples);
        model_.addLog(last_contact_ms_, VDM_LOG_INFO, msg, static_cast<size_t>(n));
    }
}

bool LinkClient::sensorScan()
{
    return enqueue(VDM_MSG_SENSOR_SCAN, nullptr, 0);
}

bool LinkClient::setSystemConfig(const vdm_system_config_t &c)
{
    uint8_t b[VDM_SYSTEM_CONFIG_LEN];
    size_t n = 0;
    return vdm_enc_system_config(&c, b, sizeof(b), &n) && enqueue(VDM_MSG_SET_SYSTEM_CONFIG, b, n);
}

bool LinkClient::setMotorParams(const vdm_motor_params_t &m)
{
    uint8_t b[VDM_MOTOR_PARAMS_LEN];
    size_t n = 0;
    return vdm_enc_motor_params(&m, b, sizeof(b), &n) && enqueue(VDM_MSG_SET_MOTOR_PARAMS, b, n);
}

bool LinkClient::resetStm32()
{
    uint8_t b[VDM_RESET_LEN];
    size_t n = 0;
    return vdm_enc_reset(b, sizeof(b), &n) && enqueue(VDM_MSG_RESET, b, n);
}

bool LinkClient::takeHardResetRequest()
{
    bool r = hard_reset_request_;
    hard_reset_request_ = false;
    return r;
}

void LinkClient::suspend(uint32_t now_ms)
{
    pending_ = false;
    setState(LinkState::Updating, now_ms);
}

void LinkClient::resume(uint32_t now_ms)
{
    vdm_rx_init(&rx_);
    last_contact_ms_ = now_ms;
    setState(LinkState::Disconnected, now_ms);
}

/* ---------------------------------------------------------------------- */
/* Sending                                                                 */
/* ---------------------------------------------------------------------- */

void LinkClient::send(const Request &r, uint32_t now_ms)
{
    uint8_t wire[VDM_WIRE_MAX];
    size_t n = 0;
    if (!vdm_frame_encode(VDM_KIND_REQUEST, cur_seq_, r.msg, r.payload, r.len, wire, sizeof(wire),
                          &n)) {
        pending_ = false;
        return;
    }
    out_.write(wire, n);
    sent_ms_ = now_ms;
}

bool LinkClient::pollDue(uint32_t now_ms, Request &r)
{
    r.len = 0;
    if (fetch_config_) {
        fetch_config_ = false;
        r.msg = VDM_MSG_GET_SYSTEM_CONFIG;
        return true;
    }
    if (!model_.motor_valid) {
        r.msg = VDM_MSG_GET_MOTOR_PARAMS;
        return true;
    }
    if (desired_dirty_ != 0) {
        vdm_set_targets_t t{};
        for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
            if ((desired_dirty_ >> ch) & 1u) {
                t.targets[t.count++] = {ch, desired_[ch]};
            }
        }
        size_t n = 0;
        if (vdm_enc_set_targets(&t, r.payload, sizeof(r.payload), &n)) {
            r.msg = VDM_MSG_SET_TARGETS;
            r.len = static_cast<uint8_t>(n);
            targets_in_flight_ = desired_dirty_;
            desired_dirty_ = 0;
            return true;
        }
        desired_dirty_ = 0;
    }
    if (static_cast<int32_t>(now_ms - next_states_ms_) >= 0) {
        next_states_ms_ = now_ms + kPollStatesMs;
        r.msg = VDM_MSG_GET_VALVE_STATES;
        return true;
    }
    if (cap_part_ != 0) {
        vdm_get_capture_t g = {cap_part_, cap_off_};
        size_t n = 0;
        if (vdm_enc_get_capture(&g, r.payload, sizeof(r.payload), &n)) {
            r.msg = VDM_MSG_GET_CAPTURE;
            r.len = static_cast<uint8_t>(n);
            return true;
        }
        captureStop();
    }
    if (sensor_fetch_ >= 0) {
        r.msg = VDM_MSG_GET_SENSORS;
        r.payload[0] = static_cast<uint8_t>(sensor_fetch_);
        r.len = 1;
        sensor_fetch_ = -1;
        return true;
    }
    if (detail_fetch_ != 0u) {
        uint8_t ch = 0;
        while ((detail_fetch_ & (1u << ch)) == 0u) {
            ch++;
        }
        detail_fetch_ = static_cast<uint16_t>(detail_fetch_ & ~(1u << ch));
        r.msg = VDM_MSG_GET_VALVE_DETAIL;
        r.payload[0] = ch;
        r.len = 1;
        return true;
    }
    if (static_cast<int32_t>(now_ms - next_diag_ms_) >= 0) {
        next_diag_ms_ = now_ms + kPollDiagMs;
        r.msg = VDM_MSG_GET_DIAG;
        return true;
    }
    if (static_cast<int32_t>(now_ms - next_detail_ms_) >= 0) {
        next_detail_ms_ = now_ms + kPollDetailMs;
        r.msg = VDM_MSG_GET_VALVE_DETAIL;
        r.payload[0] = detail_idx_;
        r.len = 1;
        detail_idx_ = static_cast<uint8_t>((detail_idx_ + 1u) % VDM_MAX_CHANNELS);
        return true;
    }
    return false;
}

void LinkClient::startNext(uint32_t now_ms)
{
    Request r{};
    if (model_.state == LinkState::Disconnected || model_.state == LinkState::Incompatible) {
        if (hello_sent_ && now_ms - last_hello_ms_ < kHelloMs) {
            return;
        }
        hello_sent_ = true;
        last_hello_ms_ = now_ms;
        vdm_hello_req_t h{VDM_PROTO_VERSION, VDM_HELLO_FLAG_RESET_SEQ};
        size_t n = 0;
        vdm_enc_hello_req(&h, r.payload, sizeof(r.payload), &n);
        r.msg = VDM_MSG_HELLO;
        r.len = static_cast<uint8_t>(n);
    } else if (q_count_ > 0) {
        r = queue_[q_head_];
        q_head_ = static_cast<uint8_t>((q_head_ + 1u) % kQueueSize);
        q_count_--;
    } else if (!pollDue(now_ms, r)) {
        return;
    }

    cur_ = r;
    cur_seq_ = next_seq_;
    next_seq_ = static_cast<uint8_t>(next_seq_ + 1u);
    if (next_seq_ == 0) {
        next_seq_ = 1;
    }
    retries_ = 0;
    pending_ = true;
    model_.stats.requests++;
    send(cur_, now_ms);
}

void LinkClient::pause(uint32_t now_ms, uint32_t duration_ms)
{
    paused_ = duration_ms > 0;
    paused_until_ms_ = now_ms + duration_ms;
    pending_ = false;
    model_.pause_left_s = (duration_ms + 999u) / 1000u;
    char text[64];
    int n = paused_ ? snprintf(text, sizeof(text), "link paused for %lu s (failsafe test)",
                               static_cast<unsigned long>(duration_ms / 1000u))
                    : snprintf(text, sizeof(text), "link resumed");
    model_.addLog(now_ms, VDM_LOG_INFO, text, n > 0 ? static_cast<size_t>(n) : 0u);
}

void LinkClient::tick(uint32_t now_ms)
{
    if (model_.state == LinkState::Updating) {
        return;
    }
    if (paused_) {
        int32_t left = static_cast<int32_t>(paused_until_ms_ - now_ms);
        if (left > 0) {
            model_.pause_left_s = (static_cast<uint32_t>(left) + 999u) / 1000u;
            return;
        }
        paused_ = false;
        model_.pause_left_s = 0;
        last_contact_ms_ = now_ms; /* no hard reset because of the pause */
        static const char kMsg[] = "link resumed";
        model_.addLog(now_ms, VDM_LOG_INFO, kMsg, sizeof(kMsg) - 1);
    }

    if (pending_ && now_ms - sent_ms_ >= kTimeoutMs) {
        if (cur_.msg == VDM_MSG_HELLO) {
            pending_ = false; /* HELLO is repeated by the handshake anyway */
        } else if (retries_ < kMaxRetries) {
            retries_++;
            model_.stats.retries++;
            send(cur_, now_ms);
        } else {
            pending_ = false;
            model_.stats.timeouts++;
            if (cur_.raw_id != 0) {
                model_.raw.id = cur_.raw_id;
                model_.raw.answered = false;
                model_.raw.len = 0;
            }
            if (cur_.msg == VDM_MSG_SET_TARGETS) {
                desired_dirty_ |= targets_in_flight_;
            }
            linkDown(now_ms);
        }
    }

    if (model_.state != LinkState::Connected && now_ms - last_contact_ms_ >= kHardResetAfterMs &&
        (!hard_reset_done_ || now_ms - last_hard_reset_ms_ >= kHardResetGapMs)) {
        hard_reset_done_ = true;
        last_hard_reset_ms_ = now_ms;
        hard_reset_request_ = true;
        model_.stats.hard_resets++;
    }

    if (!pending_) {
        startNext(now_ms);
    }
}

/* ---------------------------------------------------------------------- */
/* Receiving                                                               */
/* ---------------------------------------------------------------------- */

void LinkClient::onByte(uint8_t byte, uint32_t now_ms)
{
    if (model_.state == LinkState::Updating) {
        return;
    }
    vdm_frame_t f;
    if (vdm_rx_feed(&rx_, byte, &f)) {
        last_contact_ms_ = now_ms;
        onFrame(f, now_ms);
    }
}

void LinkClient::onFrame(const vdm_frame_t &f, uint32_t now_ms)
{
    if (f.kind == VDM_KIND_RESPONSE) {
        if (pending_ && f.seq == cur_seq_ && f.msg == cur_.msg) {
            pending_ = false;
            if (cur_.raw_id != 0) {
                model_.raw.id = cur_.raw_id;
                model_.raw.answered = true;
                model_.raw.len = static_cast<uint8_t>(f.len);
                memcpy(model_.raw.payload, f.payload, f.len);
            }
            onResponse(f, now_ms);
        }
    } else if (f.kind == VDM_KIND_EVENT) {
        onEvent(f, now_ms);
    }
}

void LinkClient::setState(LinkState s, uint32_t now_ms)
{
    if (model_.state != s) {
        model_.state = s;
        model_.state_since_ms = now_ms;
    }
}

void LinkClient::linkDown(uint32_t now_ms)
{
    if (model_.state == LinkState::Connected) {
        setState(LinkState::Disconnected, now_ms);
        hello_sent_ = false;
        static const char kMsg[] = "link: STM32 does not answer";
        model_.addLog(now_ms, VDM_LOG_WARN, kMsg, sizeof(kMsg) - 1);
    }
}

void LinkClient::onConnected(uint32_t now_ms)
{
    setState(LinkState::Connected, now_ms);
    static const char kMsg[] = "link: STM32 connected";
    model_.addLog(now_ms, VDM_LOG_INFO, kMsg, sizeof(kMsg) - 1);
    model_.stats.link_ups++;
    hard_reset_done_ = false;
    have_evt_seq_ = false;
    fetch_config_ = true;
    model_.motor_valid = false;
    next_states_ms_ = now_ms;
    next_diag_ms_ = now_ms;
    next_detail_ms_ = now_ms;
    sensor_fetch_ = 0;
    desired_dirty_ |= desired_valid_; /* resend what the user asked for */
    /* after the ESP32 start: ask for a finished capture (disarming keeps
     * it; the response carries the state) */
    if (capture_sink_ != nullptr && !model_.capture_valid && !cap_query_) {
        cap_query_ = captureArm(VDM_CAPTURE_OFF);
    }
    /* an interrupted fetch starts again; if the STM32 restarted, it
     * answers ERR_STATE */
    if (cap_part_ != 0) {
        captureStop();
        captureStart();
    }
}

void LinkClient::logReference(const vdm_evt_move_t &mv, uint32_t now_ms)
{
    char t[VDM_LOG_TEXT_MAX + 1];
    const char *es = mv.open ? "open" : "closing";
    int n;
    if (mv.end == VDM_RUN_TARGET) {
        return; /* opening run before a reference run from near 0 % */
    }
    uint16_t bit = static_cast<uint16_t>(1u << mv.channel);
    if (mv.end == VDM_RUN_EARLY_ENDSTOP) {
        ref_early_ |= bit;
        long drift = static_cast<long>(mv.pulses) - static_cast<long>(mv.target_pulses);
        n = snprintf(t, sizeof(t),
                     "valve %u at the %s endstop after %lu pulses, expected %lu, drift %+ld: "
                     "far too early, checking again",
                     mv.channel + 1u, es, static_cast<unsigned long>(mv.pulses),
                     static_cast<unsigned long>(mv.target_pulses), drift);
    } else if ((ref_early_ & bit) && mv.end == VDM_RUN_ENDSTOP) {
        ref_early_ &= static_cast<uint16_t>(~bit);
        n = snprintf(t, sizeof(t),
                     "valve %u: %s endstop confirmed after %lu pulses (the drift of the run before "
                     "applies)",
                     mv.channel + 1u, es, static_cast<unsigned long>(mv.pulses));
    } else if (mv.end != VDM_RUN_ENDSTOP) {
        ref_early_ &= static_cast<uint16_t>(~bit);
        n = snprintf(t, sizeof(t), "valve %u reference run to the %s endstop did not end there",
                     mv.channel + 1u, es);
    } else if (mv.target_pulses == 0) {
        n = snprintf(t, sizeof(t),
                     "valve %u at the %s endstop after %lu pulses (position was unknown)",
                     mv.channel + 1u, es, static_cast<unsigned long>(mv.pulses));
    } else {
        long drift = static_cast<long>(mv.pulses) - static_cast<long>(mv.target_pulses);
        n = snprintf(t, sizeof(t),
                     "valve %u at the %s endstop: %lu pulses, expected %lu, drift %+ld",
                     mv.channel + 1u, es, static_cast<unsigned long>(mv.pulses),
                     static_cast<unsigned long>(mv.target_pulses), drift);
    }
    if (n > 0) {
        size_t len = static_cast<size_t>(n) < sizeof(t) ? static_cast<size_t>(n) : sizeof(t) - 1;
        model_.addLog(now_ms, mv.end == VDM_RUN_ENDSTOP ? VDM_LOG_INFO : VDM_LOG_WARN, t, len);
    }
}

void LinkClient::setError(const char *what, uint8_t status, uint8_t detail, uint32_t now_ms)
{
    static const char *const kNames[] = {"ok",           "unknown message", "bad length",
                                         "out of range", "invalid channel", "busy",
                                         "wrong state",  "storage error",   "not ready"};
    const char *name = status < sizeof(kNames) / sizeof(kNames[0]) ? kNames[status] : "error";
    snprintf(last_error_, sizeof(last_error_), "%s: %s (status %u, detail %u)", what, name, status,
             detail);
    model_.addLog(now_ms, VDM_LOG_WARN, last_error_, strlen(last_error_));
}

namespace
{

const char *faultName(uint8_t f)
{
    static const char *const kFaults[] = {"none",      "open circuit",  "blocked",
                                          "timeout",   "overcurrent",   "stroke too short",
                                          "no pulses", "count mismatch"};
    return f <= VDM_FAULT_LAST ? kFaults[f] : "?";
}

} // namespace

/* stores a valve state and logs real changes of the connection/fault state
 * (not the first detection after a start) */
void LinkClient::storeValve(const vdm_valve_state_t &s, uint32_t now_ms)
{
    vdm_valve_state_t &old = model_.valves[s.channel];
    uint16_t bit = static_cast<uint16_t>(1u << s.channel);
    /* only channels that had a working valve before: no entries for empty
     * channels while they are detected after a start */
    bool known = (seen_ready_ & bit) != 0;
    if (s.mode == VDM_MODE_IDLE) {
        seen_ready_ |= bit;
    }
    bool was_nc = old.mode == VDM_MODE_NOT_CONNECTED;
    bool was_fault = old.mode == VDM_MODE_FAULT;
    bool working = s.mode >= VDM_MODE_IDLE && s.mode <= VDM_MODE_QUEUED;
    char text[64];
    int n = 0;
    uint8_t level = VDM_LOG_INFO;
    if (known && s.mode == VDM_MODE_NOT_CONNECTED && !was_nc) {
        n = snprintf(text, sizeof(text), "valve %u not connected", s.channel + 1u);
        level = VDM_LOG_WARN;
    } else if (known && s.mode == VDM_MODE_FAULT && (!was_fault || old.fault != s.fault)) {
        n = snprintf(text, sizeof(text), "valve %u fault: %s", s.channel + 1u, faultName(s.fault));
        level = VDM_LOG_WARN;
    } else if (known && (was_nc || was_fault) && working) {
        n = snprintf(text, sizeof(text), "valve %u %s", s.channel + 1u,
                     was_nc ? "connected again" : "fault cleared");
    }
    if (n > 0) {
        model_.addLog(now_ms, level, text, static_cast<size_t>(n));
    }
    old = s;
}

void LinkClient::storeSensors(const vdm_sensors_t &s)
{
    model_.sensor_total = s.total > Model::kMaxSensors ? Model::kMaxSensors : s.total;
    for (uint8_t i = 0; i < s.count; i++) {
        uint16_t idx = static_cast<uint16_t>(s.offset + i);
        if (idx < Model::kMaxSensors) {
            model_.sensors[idx] = s.sensors[i];
        }
    }
}

void LinkClient::onResponse(const vdm_frame_t &f, uint32_t now_ms)
{
    uint8_t status = 0;
    uint8_t detail = 0;
    const uint8_t *body = nullptr;
    size_t body_len = 0;
    if (vdm_dec_response(f.payload, f.len, &status, &detail, &body, &body_len) != VDM_OK) {
        return;
    }

    if (status == VDM_ERR_NOT_READY && f.msg != VDM_MSG_HELLO) {
        /* the STM32 restarted without us noticing the boot event */
        if (f.msg == VDM_MSG_SET_TARGETS) {
            desired_dirty_ |= targets_in_flight_;
        }
        setState(LinkState::Disconnected, now_ms);
        hello_sent_ = false;
        return;
    }

    switch (f.msg) {
    case VDM_MSG_HELLO: {
        vdm_hello_t h;
        if (status != VDM_OK || vdm_dec_hello(body, body_len, &h) != VDM_OK) {
            return;
        }
        model_.hello = h;
        model_.hello_valid = true;
        if (h.proto_version != VDM_PROTO_VERSION) {
            setState(LinkState::Incompatible, now_ms);
            return;
        }
        onConnected(now_ms);
        return;
    }
    case VDM_MSG_GET_VALVE_STATES: {
        vdm_valve_states_t s;
        if (status == VDM_OK && vdm_dec_valve_states(body, body_len, &s, nullptr) == VDM_OK) {
            for (uint8_t i = 0; i < s.count; i++) {
                storeValve(s.valves[i], now_ms);
            }
            model_.valves_valid = true;
        }
        return;
    }
    case VDM_MSG_GET_VALVE_DETAIL: {
        vdm_valve_detail_t d;
        if (status == VDM_OK && vdm_dec_valve_detail(body, body_len, &d, nullptr) == VDM_OK) {
            model_.details[d.state.channel] = d;
            model_.detail_valid[d.state.channel] = true;
        }
        return;
    }
    case VDM_MSG_GET_SENSORS: {
        vdm_sensors_t s;
        if (status == VDM_OK && vdm_dec_sensors(body, body_len, &s, nullptr) == VDM_OK) {
            storeSensors(s);
            model_.sensors_ms = now_ms;
            uint16_t next = static_cast<uint16_t>(s.offset + s.count);
            if (s.count > 0 && next < s.total) {
                sensor_fetch_ = static_cast<int16_t>(next);
            }
        }
        return;
    }
    case VDM_MSG_CAPTURE: {
        bool query = cap_query_;
        cap_query_ = false;
        vdm_capture_info_t ci;
        if (status == VDM_OK && vdm_dec_capture_info(body, body_len, &ci) == VDM_OK) {
            onCaptureInfo(ci);
        } else if (status != VDM_OK && !query) {
            setError("capture", status, detail, now_ms);
        }
        return;
    }
    case VDM_MSG_GET_CAPTURE:
        onCaptureChunk(status, body, body_len);
        return;
    case VDM_MSG_GET_SYSTEM_CONFIG:
        if (status == VDM_OK &&
            vdm_dec_system_config(body, body_len, &model_.sys, nullptr) == VDM_OK) {
            model_.sys_valid = true;
        }
        return;
    case VDM_MSG_GET_MOTOR_PARAMS:
        if (status == VDM_OK &&
            vdm_dec_motor_params(body, body_len, &model_.motor, nullptr) == VDM_OK) {
            model_.motor_valid = true;
        }
        return;
    case VDM_MSG_GET_DIAG:
        if (status == VDM_OK && vdm_dec_diag(body, body_len, &model_.diag) == VDM_OK) {
            model_.diag_valid = true;
        }
        return;
    case VDM_MSG_SET_TARGETS:
        if (status == VDM_ERR_CHANNEL || status == VDM_ERR_RANGE) {
            /* drop the offending target, resend the others */
            uint16_t sent = targets_in_flight_;
            uint8_t idx = 0;
            for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
                if ((sent >> ch) & 1u) {
                    if (idx == detail) {
                        desired_valid_ &= static_cast<uint16_t>(~(1u << ch));
                        sent &= static_cast<uint16_t>(~(1u << ch));
                    }
                    idx++;
                }
            }
            desired_dirty_ |= sent;
            setError("set target", status, detail, now_ms);
        } else if (status != VDM_OK) {
            setError("set target", status, detail, now_ms);
        }
        targets_in_flight_ = 0;
        return;
    case VDM_MSG_SET_SYSTEM_CONFIG:
    case VDM_MSG_SET_MOTOR_PARAMS:
        if (status == VDM_OK) {
            fetch_config_ = true;
            model_.motor_valid = false;
        } else {
            setError(f.msg == VDM_MSG_SET_SYSTEM_CONFIG ? "system config" : "motor params", status,
                     detail, now_ms);
        }
        return;
    case VDM_MSG_SET_CHANNELS:
    case VDM_MSG_CALIBRATE:
    case VDM_MSG_REFERENCE:
    case VDM_MSG_DETECT:
    case VDM_MSG_STOP:
    case VDM_MSG_SENSOR_SCAN:
    case VDM_MSG_RESET:
        if (status != VDM_OK) {
            const char *what = f.msg == VDM_MSG_CALIBRATE      ? "calibrate"
                               : f.msg == VDM_MSG_REFERENCE    ? "reference"
                               : f.msg == VDM_MSG_DETECT       ? "detect"
                               : f.msg == VDM_MSG_STOP         ? "stop"
                               : f.msg == VDM_MSG_SET_CHANNELS ? "channels"
                                                               : "command";
            if (status == VDM_ERR_CHANNEL) {
                snprintf(last_error_, sizeof(last_error_), "%s: channel %u is not enabled", what,
                         detail + 1u);
                model_.addLog(now_ms, VDM_LOG_WARN, last_error_, strlen(last_error_));
            } else {
                setError(what, status, detail, now_ms);
            }
        } else if (f.msg != VDM_MSG_RESET) {
            next_states_ms_ = now_ms; /* show the effect soon */
        }
        return;
    default:
        return;
    }
}

void LinkClient::onEvent(const vdm_frame_t &f, uint32_t now_ms)
{
    model_.stats.events++;
    if (f.msg == VDM_EVT_BOOT) {
        vdm_hello_t h;
        if (vdm_dec_hello(f.payload, f.len, &h) == VDM_OK) {
            model_.hello = h;
            model_.hello_valid = true;
        }
        if (model_.state == LinkState::Connected) {
            model_.stats.stm_reboots++;
            static const char *const kCauses[] = {"unknown",  "power-on",  "reset pin", "software",
                                                  "watchdog", "brown-out", "low-power"};
            uint8_t cause = model_.hello_valid ? model_.hello.reset_cause : 0;
            char text[64];
            int n = snprintf(text, sizeof(text), "STM32 restarted (reset cause: %s)",
                             cause <= 6 ? kCauses[cause] : "?");
            /* wanted restarts are info; watchdog, brown-out etc. hint at a problem */
            bool expected = cause == VDM_RESET_SOFTWARE || cause == VDM_RESET_PIN ||
                            cause == VDM_RESET_POWER_ON;
            model_.addLog(now_ms, expected ? VDM_LOG_INFO : VDM_LOG_WARN, text,
                          n > 0 ? static_cast<size_t>(n) : 0u);
        }
        if (model_.state != LinkState::Incompatible) {
            setState(LinkState::Disconnected, now_ms);
            hello_sent_ = false; /* answer with HELLO right away */
        }
        have_evt_seq_ = false;
        return;
    }
    if (model_.state != LinkState::Connected) {
        return;
    }

    if (have_evt_seq_) {
        uint8_t expected = static_cast<uint8_t>(last_evt_seq_ + 1u);
        if (expected == 0) {
            expected = 1;
        }
        if (f.seq != expected) {
            model_.stats.evt_lost++;
            next_states_ms_ = now_ms;
        }
    }
    have_evt_seq_ = true;
    last_evt_seq_ = f.seq;

    switch (f.msg) {
    case VDM_EVT_VALVE: {
        vdm_valve_state_t s;
        if (vdm_dec_valve_state(f.payload, f.len, &s, nullptr) == VDM_OK) {
            storeValve(s, now_ms);
        }
        return;
    }
    case VDM_EVT_CALIBRATION: {
        vdm_evt_calibration_t c;
        if (vdm_dec_evt_calibration(f.payload, f.len, &c, nullptr) == VDM_OK) {
            model_.calibration[c.channel] = c;
            model_.calibration_valid[c.channel] = true;
            detail_fetch_ = static_cast<uint16_t>(detail_fetch_ | (1u << c.channel));
            char text[96];
            int n;
            if (c.result == VDM_FAULT_NONE) {
                n = snprintf(text, sizeof(text),
                             "valve %u calibrated: open %lu / close %lu pulses, 0 %% at +%u, "
                             "100 %% at -%u",
                             c.channel + 1u, static_cast<unsigned long>(c.open_counts),
                             static_cast<unsigned long>(c.close_counts), c.bottom_counts,
                             c.top_counts);
            } else {
                n = snprintf(text, sizeof(text), "valve %u calibration failed: %s", c.channel + 1u,
                             faultName(c.result));
            }
            model_.addLog(now_ms, c.result == VDM_FAULT_NONE ? VDM_LOG_INFO : VDM_LOG_WARN, text,
                          n > 0 ? static_cast<size_t>(n) : 0u);
        }
        return;
    }
    case VDM_EVT_SENSORS: {
        vdm_sensors_t s;
        if (vdm_dec_sensors(f.payload, f.len, &s, nullptr) == VDM_OK) {
            storeSensors(s);
            model_.sensors_ms = now_ms;
        }
        return;
    }
    case VDM_EVT_SENSOR_SCAN_DONE:
        if (vdm_dec_evt_scan_done(f.payload, f.len, &model_.scan) == VDM_OK) {
            model_.scan_valid = true;
            sensor_fetch_ = 0;
        }
        return;
    case VDM_EVT_LINK_TIMEOUT: {
        static const char kMsg[] = "STM32 was in failsafe (link timeout)";
        model_.addLog(now_ms, VDM_LOG_WARN, kMsg, sizeof(kMsg) - 1);
        /* the STM32 kept the failsafe targets: send ours again */
        desired_dirty_ |= desired_valid_;
        return;
    }
    case VDM_EVT_CAPTURE: {
        vdm_capture_info_t ci;
        if (vdm_dec_capture_info(f.payload, f.len, &ci) == VDM_OK) {
            onCaptureInfo(ci);
        }
        return;
    }
    case VDM_EVT_MOVE: {
        vdm_evt_move_t mv;
        if (vdm_dec_evt_move(f.payload, f.len, &mv) == VDM_OK) {
            model_.addMove(now_ms, mv);
            if (mv.job == VDM_JOB_REFERENCE) {
                logReference(mv, now_ms);
            }
            detail_fetch_ = static_cast<uint16_t>(detail_fetch_ | (1u << mv.channel));
        }
        return;
    }
    case VDM_EVT_LOG: {
        vdm_evt_log_t l;
        if (vdm_dec_evt_log(f.payload, f.len, &l) == VDM_OK) {
            model_.addLog(now_ms, l.level, l.text, l.len);
        }
        return;
    }
    default:
        return;
    }
}

} // namespace vdm
