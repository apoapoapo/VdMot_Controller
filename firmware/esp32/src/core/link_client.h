/*
 * LinkClient - ESP32 side of the link to the STM32 (protocol v1).
 *
 * Single-threaded: onByte(), tick() and the command functions are called
 * from the link task only.
 *
 *  - handshake: HELLO every second until the STM32 answers
 *  - stop-and-wait: one outstanding request, 100 ms timeout, up to 3
 *    retries with the same sequence number, then the link counts as down
 *  - polling: valve states every 10 s, diagnostics every 30 s, one valve
 *    detail every 5 s; sensor pages after scans
 *  - events update the model directly; a gap in the event sequence
 *    triggers an immediate full status poll
 *  - targets set by the user are kept and resent after a reconnect
 *  - if the STM32 stays silent for 30 s a hard reset is requested
 *    (at most every 5 minutes)
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "core/model.h"
#include "vdm/frame.h"

namespace vdm
{

class ByteSink
{
  public:
    virtual ~ByteSink() = default;
    virtual void write(const uint8_t *data, size_t len) = 0;
};

/* receives the data of a run capture while it is fetched */
class CaptureSink
{
  public:
    virtual ~CaptureSink() = default;
    /* false: no room for the data, nothing is fetched */
    virtual bool captureBegin(const vdm_capture_info_t &info) = 0;
    virtual void captureChunk(const vdm_capture_chunk_t &c) = 0;
    virtual void captureEnd(const vdm_capture_info_t &info) = 0;
};

class LinkClient
{
  public:
    static constexpr uint32_t kTimeoutMs = 100;
    static constexpr uint8_t kMaxRetries = 3;
    static constexpr uint32_t kHelloMs = 1000;
    static constexpr uint32_t kPollStatesMs = 10000;
    static constexpr uint32_t kPollDiagMs = 30000;
    static constexpr uint32_t kPollDetailMs = 5000;
    static constexpr uint32_t kHardResetAfterMs = 30000;
    static constexpr uint32_t kHardResetGapMs = 5UL * 60UL * 1000UL;
    static constexpr uint8_t kQueueSize = 16;

    explicit LinkClient(ByteSink &out);

    void onByte(uint8_t byte, uint32_t now_ms);
    void tick(uint32_t now_ms);

    /* --- commands (queued, false if the queue is full or the input is
     * invalid) ------------------------------------------------------- */
    bool setTarget(uint8_t channel, uint16_t target);
    bool calibrate(uint16_t mask);
    /* reference run to an endstop (vdm_ref_endstop_t); the drift is logged */
    bool reference(uint16_t mask, uint8_t endstop);
    bool detect(uint16_t mask);
    bool stop(uint16_t mask);
    bool setChannels(uint16_t mask);
    bool sensorScan();
    bool setSystemConfig(const vdm_system_config_t &c);
    bool setMotorParams(const vdm_motor_params_t &m);
    bool resetStm32();
    /* debug: sends any request; the answer goes to model().raw with `id`
     * (also processed like the normal answer) */
    bool rawRequest(uint16_t id, uint8_t msg, const uint8_t *payload, size_t len);
    /* records the next job of `channel` on the STM32, VDM_CAPTURE_OFF
     * disarms; once it is done the data is fetched into the sink */
    bool captureArm(uint8_t channel);
    /* fetches a finished capture again (e.g. after an aborted fetch) */
    bool captureFetch();
    void setCaptureSink(CaptureSink *sink)
    {
        capture_sink_ = sink;
    }

    /* The STM32 firmware is being updated: stop talking to it. */
    void suspend(uint32_t now_ms);
    /* Stops sending requests for `duration_ms` (e.g. to test the STM32
     * failsafe); events are still received. 0 resumes at once. */
    void pause(uint32_t now_ms, uint32_t duration_ms);
    void resume(uint32_t now_ms);

    /* true once when the app should pulse NRST */
    bool takeHardResetRequest();

    const Model &model() const
    {
        return model_;
    }
    /* last error answer of a command, empty if none */
    const char *lastError() const
    {
        return last_error_;
    }

  private:
  public:
    static constexpr size_t kRequestMax = 40;

  private:
    struct Request {
        uint8_t msg;
        uint8_t len;
        uint16_t raw_id; /* debug request, 0: normal */
        uint8_t payload[kRequestMax];
    };

    bool enqueue(uint8_t msg, const uint8_t *payload, size_t len);
    bool enqueueMask(uint8_t msg, uint16_t mask);
    void send(const Request &r, uint32_t now_ms);
    void startNext(uint32_t now_ms);
    bool pollDue(uint32_t now_ms, Request &r);
    void onFrame(const vdm_frame_t &f, uint32_t now_ms);
    void onResponse(const vdm_frame_t &f, uint32_t now_ms);
    void onEvent(const vdm_frame_t &f, uint32_t now_ms);
    void onConnected(uint32_t now_ms);
    void linkDown(uint32_t now_ms);
    void setState(LinkState s, uint32_t now_ms);
    void storeSensors(const vdm_sensors_t &s);
    void storeValve(const vdm_valve_state_t &s, uint32_t now_ms);
    void onCaptureInfo(const vdm_capture_info_t &info);
    void onCaptureChunk(uint8_t status, const uint8_t *body, size_t len);
    void captureStop();
    void captureFail(const char *why);
    void captureStart();
    /* sets lastError() and writes it to the log */
    void setError(const char *what, uint8_t status, uint8_t detail, uint32_t now_ms);
    void logReference(const vdm_evt_move_t &mv, uint32_t now_ms);
    uint16_t ref_early_ = 0; /* channels whose last reference run ended too early */

    ByteSink &out_;
    vdm_rx_t rx_;
    Model model_;

    Request queue_[kQueueSize];
    uint8_t q_head_ = 0;
    uint8_t q_count_ = 0;

    bool pending_ = false;
    Request cur_{};
    uint8_t cur_seq_ = 0;
    uint32_t sent_ms_ = 0;
    uint8_t retries_ = 0;
    uint8_t next_seq_ = 1;

    uint32_t last_hello_ms_ = 0;
    bool hello_sent_ = false;
    uint32_t last_contact_ms_ = 0;
    uint32_t last_hard_reset_ms_ = 0;
    bool paused_ = false;
    uint32_t paused_until_ms_ = 0;
    bool hard_reset_done_ = false;
    bool hard_reset_request_ = false;

    uint32_t next_states_ms_ = 0;
    uint32_t next_diag_ms_ = 0;
    uint32_t next_detail_ms_ = 0;
    uint8_t detail_idx_ = 0;
    int16_t sensor_fetch_ = -1; /* next GET_SENSORS offset, -1: none */
    /* channels whose detail is fetched before the round robin (bit mask),
     * after a calibration or a run changed it */
    uint16_t detail_fetch_ = 0;
    bool fetch_config_ = false;
    bool have_evt_seq_ = false;
    uint8_t last_evt_seq_ = 0;

    uint16_t desired_[VDM_MAX_CHANNELS] = {};
    uint16_t desired_valid_ = 0;
    uint16_t desired_dirty_ = 0;
    uint16_t seen_ready_ = 0; /* channels that were idle at least once since the start */
    uint16_t targets_in_flight_ = 0;

    CaptureSink *capture_sink_ = nullptr;
    uint8_t cap_part_ = 0; /* part being fetched, 0: none */
    uint16_t cap_off_ = 0;
    bool cap_query_ = false; /* CAPTURE(off) sent after the start to learn the state */

    char last_error_[64] = {};
};

} // namespace vdm
