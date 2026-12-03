/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "core/motor_run.h"

#include <atomic>

namespace vdm
{

namespace
{

inline void releaseFence()
{
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

inline uint16_t absMa10(int32_t v)
{
    if (v < 0) {
        v = -v;
    }
    return v > UINT16_MAX ? UINT16_MAX : static_cast<uint16_t>(v);
}

} // namespace

bool MotorRun::start(const RunParams &params)
{
    if (phase_ != kIdle) {
        return false;
    }
    params_ = params;
    setThreshold(params.ref_current_ma10);

    abort_request_ = false;
    target_hit_ = false;
    pulses_ = 0;
    last_pulse_ms_ = 0;
    filtered_x16_ = 0;
    elapsed_ms_ = 0;
    coast_ms_ = 0;
    stop_ms_ = 0;
    hard_cnt_ = 0;
    endstop_cnt_ = 0;
    low_ms_ = 0;
    sum_abs_ = 0;
    sum_cnt_ = 0;
    turn_sum_ = 0;
    turn_cnt_ = 0;
    peak_ = 0;
    peak_all_ = 0;
    outcome_ = RunOutcome::None;
    coast_pulses_ = 0;
    last_us_ = 0;
    iv_seen_ = 0;
    iv_cnt_ = 0;
    iv_min_ = 0;
    iv_max_ = 0;
    iv_sum_ = 0;
    iv_avg_x8_ = 0;
    iv_short_ = 0;
    iv_long_ = 0;
    rejected_ = 0;
    inserted_ = 0;
    resync_ = 0;
    edge_seen_ = false;
    last_edge_us_ = 0;
    win_edges_ = 0;
    win_rej_ = 0;
    prev_rej_ = 0;
    win_long_ = 0;
    win_ins_ = 0;
    win_rej_sum_ = 0;
    win_long_sum_ = 0;
    for (uint16_t &h : iv_hist_) {
        h = 0;
    }

    releaseFence();
    phase_ = kRunning;
    return true;
}

void MotorRun::setThreshold(uint16_t ref_ma10)
{
    uint32_t thr = params_.endstop_abs_ma10;
    if (ref_ma10 > 0) {
        uint32_t rel = static_cast<uint32_t>(ref_ma10) * params_.endstop_factor / 10u;
        if (rel < thr) {
            thr = rel;
        }
    }
    /* never below the open-circuit threshold, otherwise every run would end
     * as an endstop */
    if (thr <= params_.opencircuit_ma10) {
        thr = params_.opencircuit_ma10 + 1u;
    }
    threshold_ma10_ = static_cast<uint16_t>(thr);
}

void MotorRun::abort()
{
    abort_request_ = true;
}

bool MotorRun::done() const
{
    return phase_ == kDone;
}

bool MotorRun::active() const
{
    uint8_t p = phase_;
    return p == kRunning || p == kCoasting;
}

RunResult MotorRun::result() const
{
    RunResult r{};
    if (phase_ != kDone) {
        return r;
    }
    releaseFence();
    r.outcome = outcome_;
    r.pulses = pulses_;
    r.duration_ms = stop_ms_;
    if (turn_cnt_ > 0) {
        r.mean_ma10 = static_cast<uint16_t>(turn_sum_ / turn_cnt_);
    } else {
        r.mean_ma10 = sum_cnt_ ? static_cast<uint16_t>(sum_abs_ / sum_cnt_) : 0;
    }
    r.peak_ma10 = peak_;
    r.peak_all_ma10 = peak_all_;
    r.coast_pulses = coast_pulses_;
    r.iv_count = iv_cnt_;
    r.iv_min_us = iv_min_;
    r.iv_max_us = iv_max_;
    r.iv_mean_us = iv_cnt_ ? static_cast<uint32_t>(iv_sum_ / iv_cnt_) : 0;
    r.resync = resync_;
    r.iv_short = iv_short_;
    r.iv_long = iv_long_;
    r.rejected = rejected_;
    r.inserted = inserted_;
    for (unsigned i = 0; i < VDM_MOVE_HIST_BINS; i++) {
        r.iv_hist[i] = iv_hist_[i];
    }
    return r;
}

void MotorRun::release()
{
    if (phase_ == kDone) {
        phase_ = kIdle;
    }
}

int16_t MotorRun::liveCurrentMa10() const
{
    return static_cast<int16_t>(filtered_x16_ / 16);
}

void MotorRun::finish(RunOutcome outcome)
{
    port_.disableAll();
    outcome_ = outcome;
    stop_ms_ = elapsed_ms_;
    coast_ms_ = 0;
    phase_ = kCoasting;
}

void MotorRun::onPulse(uint32_t now_us)
{
    pulse(now_us, true);
}

void MotorRun::intervalStats(uint32_t iv)
{
    if (iv_cnt_ == 0) {
        iv_min_ = iv_max_ = iv;
        iv_avg_x8_ = iv * 8u;
    } else {
        uint32_t avg = iv_avg_x8_ / 8u;
        if (iv * 2u < avg) {
            iv_short_++;
        } else if (iv * 10u > avg * 16u) {
            iv_long_++;
        }
        histogram(iv, avg);
        iv_min_ = iv < iv_min_ ? iv : iv_min_;
        iv_max_ = iv > iv_max_ ? iv : iv_max_;
        /* typical interval: average over ~8 intervals, follows the speed;
         * once it is known, intervals of a missed pulse do not count */
        if (iv_cnt_ < kHoldoffAfter || iv * 10u <= avg * 14u) {
            iv_avg_x8_ = iv_avg_x8_ - iv_avg_x8_ / 8u + iv;
        }
    }
    iv_sum_ += iv;
    iv_cnt_++;
}

void MotorRun::histogram(uint32_t iv, uint32_t avg)
{
    /* class in eighths of the typical interval */
    static const uint8_t kEdges[VDM_MOVE_HIST_BINS - 1] = {2, 4, 6, 7, 9, 10, 12, 14, 18, 22};
    uint32_t e8 = avg ? iv * 8u / avg : 0;
    uint8_t bin = 0;
    while (bin < VDM_MOVE_HIST_BINS - 1 && e8 >= kEdges[bin]) {
        bin++;
    }
    if (iv_hist_[bin] < 0xFFFFu) {
        iv_hist_[bin]++;
    }
}

void MotorRun::windowEdge()
{
    if (++win_edges_ < kResyncWindow) {
        return;
    }
    uint32_t avg = iv_avg_x8_ / 8u;
    if (win_rej_ * 2u >= kResyncWindow) {
        /* typical interval about twice the real one (e.g. learned from a
         * slow start): every real pulse is ignored and the next one is
         * counted twice as far apart. The ignored edges were pulses, also
         * those of the window before if the lock began within it. */
        uint32_t mean = win_rej_sum_ / win_rej_;
        if (mean * 8u >= avg * 3u) {
            uint32_t back = static_cast<uint32_t>(win_rej_) + prev_rej_;
            iv_avg_x8_ = mean * 8u;
            pulses_ = pulses_ + back;
            rejected_ = static_cast<uint16_t>(rejected_ - back);
            win_rej_ = 0;
            if (resync_ < 0xFFFFu) {
                resync_++;
            }
        }
    } else if (win_long_ * 2u > kResyncWindow) {
        /* typical interval too short: the pulses added in the window were
         * not missed */
        iv_avg_x8_ = (win_long_sum_ / win_long_) * 8u;
        uint32_t n = pulses_;
        pulses_ = n > win_ins_ ? n - win_ins_ : 0u;
        inserted_ = static_cast<uint16_t>(inserted_ - win_ins_);
        if (resync_ < 0xFFFFu) {
            resync_++;
        }
    }
    win_edges_ = 0;
    prev_rej_ = win_rej_;
    win_rej_ = 0;
    win_long_ = 0;
    win_ins_ = 0;
    win_rej_sum_ = 0;
    win_long_sum_ = 0;
}

void MotorRun::pulse(uint32_t now_us, bool timed)
{
    uint8_t p = phase_;
    if (p != kRunning && p != kCoasting) {
        return;
    }
    bool driven = p == kRunning && !target_hit_;
    /* raw interval for the capture: to the previous edge of any kind */
    uint32_t raw = edge_seen_ ? now_us - last_edge_us_ : elapsed_ms_ * 1000u;
    edge_seen_ = true;
    last_edge_us_ = now_us;
    uint16_t resync_before = resync_;
    if (pulses_ > 0) {
        uint32_t iv = now_us - last_us_;
        uint32_t avg = iv_avg_x8_ / 8u;
        bool checked = timed && iv_cnt_ >= kHoldoffAfter;
        /* holdoff: an edge less than half the usual interval after the last
         * counted pulse is not a new commutation. Under load (closing
         * against the valve spring) the back-EMF detector gives such extra
         * edges; counting them shifts the position. */
        if (checked && iv * 2u < avg) {
            if (rejected_ < 0xFFFFu) {
                rejected_++;
            }
            if (!driven) {
                captureEdge(raw, VDM_EDGE_COAST_IGNORED, resync_before);
                return;
            }
            iv_short_++;
            histogram(iv, avg);
            win_rej_++;
            win_rej_sum_ += iv;
            uint16_t before = resync_;
            windowEdge();
            if (resync_ == before) {
                captureEdge(raw, VDM_EDGE_IGNORED, resync_before);
                return;
            }
            /* re-learned: the ignored edges, this one included, were
             * pulses and are counted again; countPulse() adds this one */
            pulses_ = pulses_ - 1u;
            countPulse(now_us, driven, p, 0u);
            captureEdge(raw, VDM_EDGE_COUNTED, resync_before);
            return;
        }
        uint32_t extra = 0;
        if (checked && driven) {
            /* a missed pulse: about twice the typical interval. Some motors
             * give no edge for one commutation in one direction (measured:
             * every fourth pulse while opening). */
            if (iv * 10u > avg * 16u && iv * 10u < avg * 26u) {
                extra = 1;
                if (inserted_ < 0xFFFFu) {
                    inserted_++;
                }
                win_ins_++;
            }
            if (iv * 10u > avg * 14u) {
                win_long_++;
                win_long_sum_ += iv;
            }
        }
        if (driven && ++iv_seen_ > kIvSkip) {
            intervalStats(iv);
        }
        countPulse(now_us, driven, p, extra);
        if (checked && driven) {
            windowEdge();
        }
        captureEdge(raw,
                    !driven       ? VDM_EDGE_COAST
                    : extra != 0u ? VDM_EDGE_ADDED
                                  : VDM_EDGE_COUNTED,
                    resync_before);
        return;
    }
    countPulse(now_us, driven, p, 0u);
    captureEdge(raw, driven ? VDM_EDGE_COUNTED : VDM_EDGE_COAST, resync_before);
}

void MotorRun::captureEdge(uint32_t iv, uint8_t cls, uint16_t resync_before)
{
    RunCapture *c = capture_;
    if (c == nullptr) {
        return;
    }
    if (resync_ != resync_before) {
        cls = static_cast<uint8_t>(cls | VDM_EDGE_RESYNC_FLAG);
    }
    c->edge(iv, cls);
}

void MotorRun::countPulse(uint32_t now_us, bool driven, uint8_t phase, uint32_t extra)
{
    last_us_ = now_us;
    uint32_t n = pulses_ + 1u + extra;
    pulses_ = n;
    if (!driven) {
        coast_pulses_++;
    }
    if (phase == kRunning) {
        last_pulse_ms_ = elapsed_ms_;
        turn_sum_ = sum_abs_;
        turn_cnt_ = sum_cnt_;
        if (params_.target_pulses != 0 && n >= params_.target_pulses && !target_hit_) {
            /* switch off right away for accuracy, finish() follows on the
             * next sample */
            port_.disableAll();
            target_hit_ = true;
        }
    }
}

void MotorRun::onSample(int16_t current_ma10)
{
    uint8_t p = phase_;
    if (p == kCoasting) {
        if (++coast_ms_ >= kCoastMs) {
            releaseFence();
            phase_ = kDone;
        }
        return;
    }
    if (p != kRunning) {
        return;
    }

    elapsed_ms_++;

    /* first-order IIR, time constant ~16 ms */
    int32_t f = filtered_x16_;
    f += static_cast<int32_t>(current_ma10) - f / 16;
    filtered_x16_ = f;
    RunCapture *cap = capture_;
    if (cap != nullptr && elapsed_ms_ % VDM_CAPTURE_SAMPLE_MS == 0u) {
        cap->sample(static_cast<int16_t>(f / 16));
    }
    uint16_t filt = absMa10(f / 16);
    uint16_t raw = absMa10(current_ma10);
    if (filt > peak_all_) {
        peak_all_ = filt;
    }

    if (target_hit_) {
        finish(RunOutcome::TargetReached);
        return;
    }
    if (abort_request_) {
        finish(RunOutcome::Aborted);
        return;
    }

    /* hard limit: active from the very first sample, raw value */
    if (raw >= kHardLimitMa10) {
        if (++hard_cnt_ >= kHardLimitSamples) {
            finish(RunOutcome::Overcurrent);
            return;
        }
    } else {
        hard_cnt_ = 0;
    }

    if (elapsed_ms_ > params_.inrush_blank_ms) {
        sum_abs_ += filt;
        sum_cnt_++;
        if (filt > peak_) {
            peak_ = filt;
        }
        if (params_.ref_current_ma10 == 0 && sum_cnt_ == kDynRefSamples) {
            setThreshold(static_cast<uint16_t>(sum_abs_ / sum_cnt_));
        }

        if (filt > threshold_ma10_) {
            if (++endstop_cnt_ >= kEndstopSamples) {
                finish(RunOutcome::Endstop);
                return;
            }
        } else {
            endstop_cnt_ = 0;
        }

        if (filt < params_.opencircuit_ma10) {
            if (++low_ms_ >= params_.opencircuit_ms) {
                finish(RunOutcome::OpenCircuit);
                return;
            }
        } else {
            low_ms_ = 0;
        }

        uint32_t since =
            elapsed_ms_ -
            (last_pulse_ms_ > params_.inrush_blank_ms ? last_pulse_ms_ : params_.inrush_blank_ms);
        if (since > kStallMs && filt >= params_.opencircuit_ma10) {
            bool stall = params_.target_pulses == 0 || pulses_ > 0;
            finish(stall ? RunOutcome::Endstop : RunOutcome::NoPulses);
            return;
        }
    }

    if (elapsed_ms_ >= params_.timeout_ms) {
        finish(RunOutcome::Timeout);
    }
}

} // namespace vdm
