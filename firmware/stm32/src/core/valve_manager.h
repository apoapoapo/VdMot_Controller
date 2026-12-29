/*
 * ValveManager - state of all channels and the scheduler for the single
 * motor driver path (only one motor moves at a time).
 *
 * Position model: the position is kept as a fraction of the full stroke in
 * parts per million (0 = closing endstop, 1'000'000 = open endstop). Opening
 * pulses are scaled with the learned opening stroke, closing pulses with the
 * learned closing stroke, so the mechanical asymmetry of the valve does not
 * cause drift.
 *
 * Working range: the calibration also measures, on its closing run, where
 * the spindle meets the valve pin (the current reaches the running current,
 * `top_counts` pulses below the open endstop) and where the force starts to
 * rise before the closing endstop (`bottom_counts` pulses above it). 0 % is
 * that rise and 100 % the pin contact; targets and reported positions are
 * permille of this range, and moves to 0 % and 100 % stop there by counting
 * instead of running into an endstop. Below the rise the pulse detection is
 * less reliable (the waveform changes under load), above the contact the
 * spindle only runs free. Without these points (calibrated by an older
 * firmware) the range is the full stroke and 0 % / 100 % run into the
 * endstops as before.
 *
 * Jobs per channel, in order of priority:
 *   DETECT     short opening move (a few pulses) to check the connection
 *   CALIBRATE  open to endstop, close to endstop (count, measure the working
 *              range), open (count); ends fully open, so the heating keeps
 *              flowing while other channels calibrate
 *   REFERENCE  to the open endstop to establish the position (after boot):
 *              a hard stop, and the pin contact is at a known distance.
 *              Without a working range: to the nearer endstop.
 *   MOVE       go to the target
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <stdint.h>

#include "core/motor_run.h"
#include "core/ports.h"
#include "vdm/link.h"

namespace vdm
{

/* Calibration and statistics of one channel; persisted in the EEPROM. */
struct ChannelPersist {
    uint32_t open_counts = 0;  /* pulses for 0 -> 100 % */
    uint32_t close_counts = 0; /* pulses for 100 -> 0 % */
    uint16_t mean_open_ma10 = 0;
    uint16_t mean_close_ma10 = 0;
    uint32_t calib_op_hours = 0; /* operating hours at the last calibration */
    uint32_t moves_since_calib = 0;
    uint32_t moves_total = 0;
    uint8_t calibrated = 0;
    /* working range, pulses from the endstops (0: not measured) */
    uint16_t top_counts = 0;    /* open endstop down to the pin contact (100 %) */
    uint16_t bottom_counts = 0; /* closing endstop up to the rise of the force (0 %) */
    /* typical pulse interval at steady speed per direction (0 open,
     * 1 close), averaged over the long runs; 0 = not known yet
     * (RunParams::iv_hint_us). Stored in steps of 50 us. */
    uint16_t iv_hint_us[2] = {0, 0};
};

class ValveManager
{
  public:
    static constexpr uint8_t kChannels = VDM_MAX_CHANNELS;
    static constexpr int32_t kFull = 1000000; /* ppm */
    static constexpr uint32_t kPsuSettleMs = 1000;
    static constexpr uint32_t kPsuOffDelayMs = 10000;
    static constexpr uint32_t kMuxSettleMs = 100;
    /* edges right after switching on are ignored (see RunParams) */
    static constexpr uint16_t kStartIgnoreMs = 17;
    static constexpr uint16_t kMinStep = 5; /* 0.5 %: smaller moves are skipped (0.1 % margin) */
    static constexpr uint32_t kDetectPulses = 30; /* ~0.2 % of a stroke */
    /* a detection move only counts if the motor drew at least this current
     * (0.1 mA, inrush included): an empty channel can see interference
     * pulses on the back-EMF input */
    static constexpr uint16_t kDetectMinPeakMa10 = 50;
    static constexpr uint32_t kDetectTimeoutMs = 3000;
    /* re-detection of a channel without valve: after 1 min, then doubling
     * up to 15 min */
    static constexpr uint32_t kRedetectMinMs = 60UL * 1000UL;
    static constexpr uint32_t kRedetectMaxMs = 15UL * 60UL * 1000UL;
    static constexpr uint32_t kFaultRetryMs = 6UL * 60UL * 60UL * 1000UL;
    static constexpr int32_t kBlockedMarginPpm = 150000; /* 15 % */
    /* a reference run to the closing endstop starts at least this far above
     * 0 % (opening first if needed): long enough to learn the running
     * current before the force rise */
    static constexpr int32_t kRefRunInPpm = 200000; /* 20 % of the stroke */
    /* a reference run whose endstop comes more than this share of the
     * stroke before the expected one is repeated once */
    static constexpr uint32_t kRefEarlyPct = 5;
    static constexpr uint32_t kLiveEventMs = 500;

    ValveManager(MotorPort &motor, MotorRun &run);

    /* --- configuration ------------------------------------------------- */

    void setMotorParams(const vdm_motor_params_t &p)
    {
        motor_params_ = p;
    }
    void setRecalibration(uint16_t after_moves, uint8_t after_days);
    void setEnabledMask(uint16_t mask);
    uint16_t enabledMask() const
    {
        return enabled_mask_;
    }
    void setOperatingHours(uint32_t hours)
    {
        op_hours_ = hours;
    }
    /* Where the valve probably is after a restart (0.1 %, e.g. the last
     * stored target): the reference run goes to the nearer endstop and the
     * detection move goes the other way. */
    void setPositionHint(uint8_t ch, uint16_t permille);

    /* Restores persisted data before the first tick(). */
    void restore(uint8_t ch, const ChannelPersist &p);
    const ChannelPersist &persist(uint8_t ch) const
    {
        return ch_[ch].p;
    }
    /* Channels whose persisted data changed since the last call: `urgent`
     * holds channels with new calibration data (write soon), the return
     * value all changed channels (statistics may be written lazily). */
    uint16_t takePersistDirty(uint16_t *urgent);

    /* --- commands ------------------------------------------------------ */

    /* target in 0.1 % (0..1000); `failsafe` marks the target accordingly */
    void setTarget(uint8_t ch, uint16_t target, bool failsafe = false);
    uint16_t target(uint8_t ch) const
    {
        return ch_[ch].target;
    }
    void calibrate(uint16_t mask);
    /* Reference run to an endstop (vdm_ref_endstop_t), e.g. to check the
     * position tracking: the EVT_MOVE of the run reports the expected
     * pulses in `target_pulses`. Afterwards the valve returns to its target. */
    void reference(uint16_t mask, uint8_t endstop);
    void detect(uint16_t mask);
    void stop(uint16_t mask);

    /* --- status -------------------------------------------------------- */

    vdm_valve_state_t state(uint8_t ch) const;
    vdm_valve_detail_t detail(uint8_t ch) const;
    /* Channels whose reported state changed (EVT_VALVE), cleared on read. */
    uint16_t takeChanged();
    /* Next calibration result, false if none is pending. */
    bool popCalibrationEvent(vdm_evt_calibration_t &evt);
    /* Report of the next finished motor run, false if none is pending. */
    bool popMoveEvent(vdm_evt_move_t &evt);
    /* --- run capture ----------------------------------------------------- */

    void setCaptureBuffer(RunCapture *c)
    {
        capture_ = c;
    }
    /* Records the next job of `ch` (all its runs); VDM_CAPTURE_OFF disarms.
     * False without a capture buffer. */
    bool armCapture(uint8_t ch);
    vdm_capture_info_t captureInfo() const;
    /* the recorded data, valid while captureInfo().state is DONE */
    const RunCapture *captureBuffer() const
    {
        return capture_;
    }
    /* true once after a state change of the capture (EVT_CAPTURE) */
    bool takeCaptureChanged()
    {
        bool c = cap_changed_;
        cap_changed_ = false;
        return c;
    }

    bool motorBusy() const
    {
        return step_ != Step::Idle;
    }

    /* --- main loop ----------------------------------------------------- */

    void tick(uint32_t now_ms);

  private:
    static constexpr uint8_t kRefNearer = 0xFF; /* no endstop requested */
    enum class Job : uint8_t { None, Detect, Calibrate, Reference, Move };
    enum class Step : uint8_t { Idle, PowerUp, Select, Running };
    enum class CalPhase : uint8_t { Home, Close, Open };

    struct Channel {
        ChannelPersist p;
        uint8_t mode = VDM_MODE_UNKNOWN;
        uint8_t fault = VDM_FAULT_NONE;
        uint8_t last_fault = VDM_FAULT_NONE;
        bool pos_known = false;
        bool at_endstop = false;
        bool failsafe = false;
        int32_t pos_ppm = 0;
        uint16_t target = 0;
        bool want_detect = false;
        bool detect_second = false; /* second attempt in the other direction */
        bool near_open = false;     /* position hint: closer to the open endstop */
        bool want_calib = false;
        bool want_reference = false;
        uint8_t ref_endstop = kRefNearer; /* vdm_ref_endstop_t of a requested run */
        bool ref_retried = false;         /* last reference run ended far too early */
        uint8_t blocked_cnt = 0;
        uint8_t calib_retries = 0;
        uint32_t retry_at_ms = 0;
        uint32_t redetect_ms = 0; /* current re-detection interval */
        bool retry_armed = false;
        uint16_t peak_ma10 = 0;
        uint16_t last_ma10 = 0;
        int32_t last_move_counts = 0;
        uint32_t last_move_ms = 0;
    };

    bool enabled(uint8_t ch) const
    {
        return (enabled_mask_ >> ch) & 1u;
    }
    uint16_t actualPermille(const Channel &c) const;
    int32_t livePpm(uint8_t ch) const;
    /* working range in ppm of the full stroke */
    bool hasRange(const Channel &c) const;
    int32_t lowPpm(const Channel &c) const;
    int32_t highPpm(const Channel &c) const;
    int32_t targetPpm(const Channel &c) const;
    uint16_t ppmToPermille(const Channel &c, int32_t ppm) const;
    uint8_t reportedMode(uint8_t ch) const;
    uint8_t flags(uint8_t ch) const;
    bool wantsMove(const Channel &c) const;
    bool hasWork(const Channel &c) const;
    Job nextJob(uint8_t ch, uint32_t now_ms);
    bool setupJob(uint8_t ch, Job job);
    void pickJob(uint32_t now_ms);
    void beginRun(uint32_t now_ms);
    void onRunDone(const RunResult &r, uint32_t now_ms);
    void finishJob(uint32_t now_ms);
    bool finishDetect(const RunResult &r);
    void finishMove(const RunResult &r);
    bool finishReference(const RunResult &r);
    bool finishCalibrationStep(const RunResult &r, uint32_t now_ms);
    bool calibrationFailed(uint8_t fault, uint32_t now_ms);
    void handleFailure(const RunResult &r, uint32_t now_ms);
    void enterFault(uint8_t ch, uint8_t fault, uint32_t now_ms);
    void enterNotConnected(uint8_t ch, uint32_t now_ms);
    void applyPulses(Channel &c, Dir dir, uint32_t pulses);
    void markChanged(uint8_t ch)
    {
        changed_ |= static_cast<uint16_t>(1u << ch);
    }
    void pushCalibrationEvent(uint8_t ch, uint8_t result, uint32_t open_counts,
                              uint32_t close_counts, uint8_t retries);

    MotorPort &motor_;
    MotorRun &run_;
    vdm_motor_params_t motor_params_;
    uint16_t recal_moves_ = 2000;
    uint8_t recal_days_ = 7;
    uint16_t enabled_mask_ = 0;
    uint32_t op_hours_ = 0;

    Channel ch_[kChannels];

    /* active job */
    Step step_ = Step::Idle;
    Job job_ = Job::None;
    uint8_t job_ch_ = 0;
    Dir job_dir_ = Dir::Close;
    bool ref_pre_ = false;   /* reference job: opening run before the closing one */
    bool ref_early_ = false; /* the finished run is an early endstop (EVT_MOVE end) */
    CalPhase cal_phase_ = CalPhase::Home;
    uint32_t step_since_ms_ = 0;
    uint32_t run_start_ms_ = 0;
    int32_t run_start_ppm_ = 0;
    uint16_t run_start_pos_ = 0; /* 0.1 % or VDM_POS_UNKNOWN */
    uint16_t run_start_target_ = 0;
    Dir run_dir_ = Dir::Close; /* job_dir_ may change before the report */
    uint32_t run_start_target_pulses_ = 0;
    uint32_t run_target_pulses_ = 0;
    bool stop_requested_ = false;

    bool psu_on_ = false;
    uint32_t psu_on_since_ms_ = 0;
    uint32_t idle_since_ms_ = 0;
    uint8_t rr_ = 0; /* round-robin start channel */

    uint16_t changed_ = 0;
    uint16_t persist_dirty_ = 0;
    uint16_t persist_urgent_ = 0;
    uint32_t cal_close_counts_ = 0;
    uint16_t cal_top_counts_ = 0;
    uint16_t cal_bottom_counts_ = 0;
    uint16_t cal_close_mean_ = 0;
    uint32_t last_live_ms_ = 0;

    static constexpr uint8_t kCalEventQueue = 4;
    vdm_evt_calibration_t cal_events_[kCalEventQueue];
    uint8_t cal_head_ = 0;
    uint8_t cal_count_ = 0;

    void pushMoveEvent(const RunResult &r);
    void captureRunStart();
    void captureRunDone(const vdm_evt_move_t &e, bool job_done);

    RunCapture *capture_ = nullptr;
    vdm_capture_info_t cap_info_{0, VDM_CAPTURE_IDLE, VDM_CAPTURE_OFF, 0, 0, 0, 0, {}};
    bool cap_run_active_ = false;
    bool cap_changed_ = false;
    vdm_evt_move_t last_move_event_{};
    static constexpr uint8_t kMoveEventQueue = 4;
    vdm_evt_move_t move_events_[kMoveEventQueue];
    uint8_t move_head_ = 0;
    uint8_t move_count_ = 0;
};

} // namespace vdm
