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
    braking_ = false;
    brake_left_ms_ = 0;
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
    iv_steady_ = 0;
    steady_sum_ = 0;
    steady_n_ = 0;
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
    win_short_ = 0;
    win_ins_ = 0;
    win_rej_sum_ = 0;
    win_long_sum_ = 0;
    win_short_sum_ = 0;
    for (uint16_t &h : iv_hist_) {
        h = 0;
    }
    patternUnlock();
    pat_edges_ = 0;
    blk_sum_ = 0;
    blk_n_ = 0;
    blk_start_pulses_ = 0;
    blk_low_ = false;
    plateau_ = kNone;
    st_n_ = 0;
    en_head_ = 0;
    en_n_ = 0;
    en_end_p_ = 0;
    med_n_ = 0;
    sp_n_ = 0;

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
    r.iv_steady_us = iv_steady_;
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
    r.pattern_edges = pat_edges_;
    loadProfile(r);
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
    braking_ = false;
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
         * once it is known, intervals of a missed pulse and short parts of
         * a split interval do not count (a short part counted into the
         * average lowers it, and the following double interval is then
         * too long to be taken as a missed pulse) */
        if (iv_cnt_ < kHoldoffAfter || (iv * 10u <= avg * 14u && iv * 10u >= avg * 6u)) {
            iv_avg_x8_ = iv_avg_x8_ - iv_avg_x8_ / 8u + iv;
            /* steady speed: plain mean of the same intervals over whole
             * revolutions, after the start */
            if (iv_cnt_ >= kSteadyFrom && iv_cnt_ < kSteadyTo) {
                steady_sum_ += iv;
                steady_n_++;
            }
        }
    }
    iv_sum_ += iv;
    iv_cnt_++;
    if (iv_cnt_ == kSteadyTo && steady_n_ * 2u >= kSteadyTo - kSteadyFrom) {
        iv_steady_ = steady_sum_ / steady_n_;
    }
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
    } else if (win_short_ * 2u > kResyncWindow) {
        /* typical interval far too long, but the short intervals were
         * counted (the hint caps the holdoff): they do not enter the
         * average, so it would stay too long, and a missing edge (about
         * twice the real interval) would not be added. Measured: a closing
         * run with one missing edge per revolution counted 17 % too few. */
        uint32_t hint = params_.iv_hint_us;
        iv_avg_x8_ = (hint != 0u ? hint : win_short_sum_ / win_short_) * 8u;
        if (resync_ < 0xFFFFu) {
            resync_++;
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
    win_short_ = 0;
    win_ins_ = 0;
    win_rej_sum_ = 0;
    win_long_sum_ = 0;
    win_short_sum_ = 0;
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
    if (p == kRunning && elapsed_ms_ < params_.start_ignore_ms) {
        /* switch-on transient, not a commutation */
        if (rejected_ < 0xFFFFu) {
            rejected_++;
        }
        captureEdge(raw, VDM_EDGE_IGNORED, resync_before);
        return;
    }
    if (braking_ && params_.brake_mode == VDM_BRAKE_ALTERNATE) {
        /* the toggled drive current passes the pulse detector */
        if (rejected_ < 0xFFFFu) {
            rejected_++;
        }
        captureEdge(raw, VDM_EDGE_IGNORED, resync_before);
        return;
    }
    if (braking_) {
        /* reversed, the motor slows down: 2-3 edges (measured). The
         * intervals alternate with the revolution pattern, so a shorter one
         * does not mean it turns back; more edges than kBrakeMaxEdges do:
         * stop braking (this edge still counts, it is the old direction or
         * the first of the new one). */
        brake_quiet_ms_ = 0;
        if (++brake_edges_ >= kBrakeMaxEdges) {
            brake_left_ms_ = 0;
        }
    }
    if (pulses_ > 0 && timed && driven && pat_lock_) {
        if (patternEdge(now_us, raw, resync_before)) {
            sp_n_ = 0;
            return;
        }
    }
    if (pulses_ > 0) {
        uint32_t iv = now_us - last_us_;
        uint32_t avg = iv_avg_x8_ / 8u;
        bool checked = timed && iv_cnt_ >= kHoldoffAfter;
        /* holdoff: an edge less than half the usual interval after the last
         * counted pulse is not a new commutation. Under load (closing
         * against the valve spring) the back-EMF detector gives such extra
         * edges; counting them shifts the position. The usual interval is
         * capped by the hint: in a short closing step the average learned
         * from the slow start stayed near twice the real one, and the
         * shortest commutations of every revolution were ignored (measured:
         * two of six edges per revolution). */
        uint32_t hold = avg;
        uint32_t cap = params_.iv_hint_us * kHintCapPct / 100u;
        if (cap != 0u && hold > cap) {
            hold = cap;
        }
        if (checked && iv * 2u < hold) {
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
            sp_n_ = 0;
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
            } else if (iv * 10u < avg * 6u) {
                win_short_++;
                win_short_sum_ += iv;
            }
        }
        bool merged = false;
        if (driven && timed && extra == 0u) {
            merged = splitEdge(iv);
        } else {
            sp_n_ = 0;
        }
        if (driven && ++iv_seen_ > kIvSkip) {
            intervalStats(iv);
            if (timed) {
                patternLearn(iv, extra);
            }
        }
        countPulse(now_us, driven, p, extra);
        if (checked && driven) {
            windowEdge();
        }
        captureEdge(raw,
                    !driven       ? VDM_EDGE_COAST
                    : extra != 0u ? VDM_EDGE_ADDED
                    : merged      ? VDM_EDGE_MERGED
                                  : VDM_EDGE_COUNTED,
                    resync_before);
        return;
    }
    sp_n_ = 0; /* the first edge: no interval yet */
    countPulse(now_us, driven, p, 0u);
    captureEdge(raw, driven ? VDM_EDGE_COUNTED : VDM_EDGE_COAST, resync_before);
}

bool MotorRun::splitEdge(uint32_t iv)
{
    bool merged = false;
    if (sp_n_ == 3u) {
        uint32_t l = sp_iv_[0], s1 = sp_iv_[1], s2 = sp_iv_[2];
        if (s1 * 100u < l * kSplitPct && s2 * 100u < l * kSplitPct && s1 + s2 < l &&
            iv * 100u > l * kSplitPct) {
            /* the edge between s1 and s2 was counted: take it back */
            pulses_ = pulses_ - 1u;
            if (rejected_ < 0xFFFFu) {
                rejected_++;
            }
            iv_short_++;
            pat_hist_n_ = 0; /* not a pattern to lock onto */
            /* the average learned the two short parts: a long one would
             * look like a missed pulse */
            iv_avg_x8_ = (l + s1 + s2) * 4u;
            sp_iv_[0] = s1 + s2;
            sp_n_ = 1;
            merged = true;
        } else {
            sp_iv_[0] = sp_iv_[1];
            sp_iv_[1] = sp_iv_[2];
            sp_n_ = 2;
        }
    }
    sp_iv_[sp_n_++] = iv;
    return merged;
}

void MotorRun::patternUnlock()
{
    pat_lock_ = false;
    pat_pos_ = 0;
    pat_hist_n_ = 0;
    pat_win_edges_ = 0;
    pat_win_glitch_ = 0;
    pat_win_double_ = 0;
}

void MotorRun::patternLearn(uint32_t iv, uint32_t extra)
{
    /* learned from clean intervals only: a missed pulse or an ignored edge
     * may as well mean that the typical interval is wrong (start-up) */
    if (extra != 0u || win_rej_ != 0u) {
        pat_hist_n_ = 0;
        return;
    }
    if (pat_hist_n_ == 2 * kPatternEdges) {
        for (uint8_t i = 1; i < 2 * kPatternEdges; i++) {
            pat_hist_[i - 1] = pat_hist_[i];
        }
        pat_hist_n_--;
    }
    pat_hist_[pat_hist_n_++] = iv;
    if (pat_hist_n_ < 2 * kPatternEdges) {
        return;
    }
    for (uint8_t i = 0; i < kPatternEdges; i++) {
        uint32_t a = pat_hist_[kPatternEdges + i];
        uint32_t b = pat_hist_[i];
        uint32_t d = a > b ? a - b : b - a;
        if (d * 10u >= a) {
            return;
        }
    }
    for (uint8_t i = 0; i < kPatternEdges; i++) {
        pat_ref_[i] = pat_hist_[kPatternEdges + i];
    }
    pat_lock_ = true;
    pat_pos_ = 0;
    pat_win_edges_ = 0;
    pat_win_glitch_ = 0;
    pat_win_double_ = 0;
}

bool MotorRun::patternEdge(uint32_t now_us, uint32_t raw, uint16_t resync_before)
{
    if (pat_win_edges_ == 0) {
        pat_win_start_us_ = last_edge_us_ - raw;
    }
    uint32_t iv = now_us - last_us_;
    uint8_t p1 = static_cast<uint8_t>((pat_pos_ + 1u) % kPatternEdges);
    uint32_t e = pat_ref_[pat_pos_];
    uint32_t e2 = e + pat_ref_[p1];
    pat_win_edges_++;
    if (iv * 100u < e * 65u) {
        /* far too early for the next edge: an extra edge within one
         * commutation (seen under load near the endstop) */
        if (rejected_ < 0xFFFFu) {
            rejected_++;
        }
        iv_short_++;
        histogram(iv, iv_avg_x8_ / 8u);
        pat_win_glitch_++;
        patternWindow();
        if (!pat_lock_) {
            /* unlocked by this edge: the glitches were pulses after all,
             * this one included; countPulse() adds it */
            pulses_ = pulses_ - 1u;
            countPulse(now_us, true, kRunning, 0u);
            captureEdge(raw, VDM_EDGE_COUNTED, resync_before);
            return true;
        }
        captureEdge(raw, VDM_EDGE_IGNORED, resync_before);
        return true;
    }
    uint32_t d1 = iv > e ? iv - e : e - iv;
    uint32_t d2 = iv > e2 ? iv - e2 : e2 - iv;
    uint32_t extra = 0;
    if (d2 < d1) {
        /* one edge missing: the interval spans two of the pattern */
        extra = 1;
        pat_ref_[pat_pos_] = static_cast<uint32_t>(static_cast<uint64_t>(e) * iv / e2);
        pat_ref_[p1] = static_cast<uint32_t>(static_cast<uint64_t>(pat_ref_[p1]) * iv / e2);
        pat_pos_ = static_cast<uint8_t>((pat_pos_ + 2u) % kPatternEdges);
        if (inserted_ < 0xFFFFu) {
            inserted_++;
        }
        pat_win_double_++;
    } else {
        pat_ref_[pat_pos_] = iv;
        pat_pos_ = p1;
    }
    if (++iv_seen_ > kIvSkip) {
        intervalStats(iv);
    }
    countPulse(now_us, true, kRunning, extra);
    if (pat_edges_ < 0xFFFFu) {
        pat_edges_++;
    }
    patternWindow();
    captureEdge(raw, extra != 0u ? VDM_EDGE_ADDED : VDM_EDGE_COUNTED, resync_before);
    return true;
}

void MotorRun::patternWindow()
{
    if (pat_win_edges_ < kResyncWindow) {
        return;
    }
    /* mean of all edges of the window */
    uint32_t span = last_edge_us_ - pat_win_start_us_;
    if (pat_win_glitch_ * 2u >= kResyncWindow) {
        /* half the edges "too early": the speed rose (pattern learned
         * during a slow start); they were pulses */
        pulses_ = pulses_ + pat_win_glitch_;
        rejected_ = static_cast<uint16_t>(rejected_ - pat_win_glitch_);
        iv_avg_x8_ = span / pat_win_edges_ * 8u;
        if (resync_ < 0xFFFFu) {
            resync_++;
        }
        patternUnlock();
        return;
    }
    if (pat_win_double_ * 2u > kResyncWindow) {
        /* most intervals twice as long: the speed fell, no pulse was missed */
        uint32_t n = pulses_;
        pulses_ = n > pat_win_double_ ? n - pat_win_double_ : 0u;
        inserted_ = static_cast<uint16_t>(inserted_ - pat_win_double_);
        iv_avg_x8_ = span / pat_win_edges_ * 8u;
        if (resync_ < 0xFFFFu) {
            resync_++;
        }
        patternUnlock();
        return;
    }
    pat_win_edges_ = 0;
    pat_win_glitch_ = 0;
    pat_win_double_ = 0;
}

void MotorRun::loadBlock(uint16_t filt)
{
    if (blk_n_ == 0) {
        uint32_t n = pulses_;
        blk_start_pulses_ = n > 0xFFFEu ? 0xFFFEu : static_cast<uint16_t>(n);
    }
    blk_sum_ += filt;
    if (filt < params_.opencircuit_ma10) {
        blk_low_ = true;
    }
    if (++blk_n_ < kBlockMs) {
        return;
    }
    uint16_t m = static_cast<uint16_t>(blk_sum_ / kBlockMs);
    bool low = blk_low_;
    blk_sum_ = 0;
    blk_n_ = 0;
    blk_low_ = false;
    /* only blocks with current flowing all the time */
    bool settled = elapsed_ms_ > static_cast<uint32_t>(params_.inrush_blank_ms) + kPlateauAfterMs;
    /* median of the last three blocks: a single block with a dip does not
     * lower the plateau (and with it the endstop threshold) */
    med_[2] = med_[1];
    med_[1] = med_[0];
    med_[0] = low ? kNone : m;
    if (med_n_ < 3u) {
        med_n_++;
    }
    uint16_t a = med_[0], b = med_[1], c = med_[2];
    uint16_t med = a > b ? (b > c ? b : (a > c ? c : a)) : (a > c ? a : (b > c ? c : b));
    if (settled && med_n_ >= 3u && med < plateau_) {
        /* the endstop threshold follows the running current of this run */
        plateau_ = med;
        setThreshold(med);
    }
    if (st_n_ < kStartBlocks) {
        st_ma_[st_n_] = m;
        st_p_[st_n_] = blk_start_pulses_;
        st_n_++;
    }
    if (!settled) {
        return; /* the knee is fitted past the free travel only */
    }
    en_ma_[en_head_] = m;
    en_p_[en_head_] = blk_start_pulses_;
    en_head_ = static_cast<uint8_t>((en_head_ + 1u) % kEndBlocks);
    uint32_t pn = pulses_;
    en_end_p_ = pn > 0xFFFEu ? 0xFFFEu : static_cast<uint16_t>(pn);
    if (en_n_ < kEndBlocks) {
        en_n_++;
    }
}

void MotorRun::loadProfile(RunResult &r) const
{
    r.plateau_ma10 = plateau_;
    r.settle_pulses = kNone;
    r.tail_pulses = kNone;
    if (plateau_ == kNone) {
        return;
    }
    uint32_t tol = static_cast<uint32_t>(plateau_) * kPlateauPct / 100u;
    if (tol < 2u) {
        tol = 2u; /* 0.2 mA */
    }
    uint32_t lo = plateau_ > tol ? plateau_ - tol : 0u;
    uint32_t hi = plateau_ + tol;
    for (uint8_t i = 0; i < st_n_; i++) {
        if (st_ma_[i] >= lo && st_ma_[i] <= hi) {
            /* on the plateau from the first block on: nothing to resolve */
            r.settle_pulses = i == 0 ? 0u : st_p_[i];
            break;
        }
    }
    uint32_t knee = kneePulses();
    if (knee != kNone) {
        uint32_t t = r.pulses > knee ? r.pulses - knee : 0u;
        r.tail_pulses = t > 0xFFFEu ? 0xFFFEu : static_cast<uint16_t>(t);
    } else if (en_n_ > 0) {
        r.tail_pulses = 0; /* no rise at the end */
    }
}

uint32_t MotorRun::kneePulses() const
{
    if (en_n_ < 2u * kKneeFlatBlocks) {
        return kNone;
    }
    /* block centres in pulses and means, oldest first */
    float xs[kEndBlocks];
    float ys[kEndBlocks];
    uint8_t n = en_n_;
    uint8_t first = static_cast<uint8_t>((en_head_ + kEndBlocks - n) % kEndBlocks);
    for (uint8_t k = 0; k < n; k++) {
        uint8_t i = static_cast<uint8_t>((first + k) % kEndBlocks);
        uint8_t j = static_cast<uint8_t>((i + 1u) % kEndBlocks);
        uint16_t end = k + 1u < n ? en_p_[j] : en_end_p_;
        xs[k] = (static_cast<float>(en_p_[i]) + static_cast<float>(end)) * 0.5f;
        ys[k] = static_cast<float>(en_ma_[i]);
    }
    float sy = 0.0f;
    for (uint8_t k = 0; k < n; k++) {
        sy += ys[k];
    }
    float best_sse = -1.0f;
    float best_x0 = 0.0f;
    float best_a = 0.0f;
    float best_b = 0.0f;
    float lo = xs[kKneeFlatBlocks - 1u];
    float hi = xs[n - 2u];
    for (float x0 = lo; x0 < hi; x0 += kKneeStepPulses) {
        /* y = a + b * max(0, x - x0), least squares in a and b */
        float sh = 0.0f, shh = 0.0f, shy = 0.0f;
        for (uint8_t k = 0; k < n; k++) {
            float h = xs[k] > x0 ? xs[k] - x0 : 0.0f;
            sh += h;
            shh += h * h;
            shy += h * ys[k];
        }
        float det = static_cast<float>(n) * shh - sh * sh;
        if (det <= 0.0f) {
            continue;
        }
        float b = (static_cast<float>(n) * shy - sh * sy) / det;
        float a = (sy - b * sh) / static_cast<float>(n);
        float sse = 0.0f;
        for (uint8_t k = 0; k < n; k++) {
            float h = xs[k] > x0 ? xs[k] - x0 : 0.0f;
            float e = ys[k] - a - b * h;
            sse += e * e;
        }
        if (best_sse < 0.0f || sse < best_sse) {
            best_sse = sse;
            best_x0 = x0;
            best_a = a;
            best_b = b;
        }
    }
    if (best_sse < 0.0f || best_b <= 0.0f) {
        return kNone;
    }
    float rise = best_b * (xs[n - 1u] - best_x0);
    float min_rise = best_a * static_cast<float>(kPlateauPct) / 100.0f;
    if (min_rise < 2.0f) {
        min_rise = 2.0f; /* 0.2 mA */
    }
    if (rise < min_rise) {
        return kNone;
    }
    return static_cast<uint32_t>(best_x0 + 0.5f);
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
            /* stop right away for accuracy, finish() follows on the next
             * sample or after the braking */
            if (params_.brake_mode == VDM_BRAKE_OFF || params_.brake_ms == 0) {
                port_.disableAll();
            } else {
                /* the driver stays on: reversed (or toggled every sample,
                 * 0 V on average) the motor is braked instead of running
                 * out without current, where its pulses cannot be seen */
                brake_dir_ = params_.dir == Dir::Open ? Dir::Close : Dir::Open;
                port_.setDirection(brake_dir_);
                brake_left_ms_ = params_.brake_ms;
                brake_done_ms_ = 0;
                brake_quiet_ms_ = 0;
                brake_edges_ = 0;
                braking_ = true;
            }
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
        if (braking_ && brake_left_ms_ > 0) {
            brake_left_ms_ = static_cast<uint8_t>(brake_left_ms_ - 1u);
            brake_done_ms_++;
            brake_quiet_ms_++;
            if (params_.brake_mode == VDM_BRAKE_ALTERNATE) {
                brake_dir_ = brake_dir_ == Dir::Open ? Dir::Close : Dir::Open;
                port_.setDirection(brake_dir_);
            } else if (params_.brake_mode == VDM_BRAKE_REVERSE_ADAPTIVE &&
                       brake_done_ms_ >= kBrakeMinMs && brake_edges_ > 0u) {
                /* no edge yet: the first one can come late (or be lost in
                 * the current step through the AC-coupled detector), the
                 * motor still runs; brake on up to brake_ms */
                uint32_t quiet = iv_avg_x8_ / 8u * 3u / 1000u;
                if (quiet < kBrakeQuietMinMs) {
                    quiet = kBrakeQuietMinMs;
                }
                if (brake_quiet_ms_ >= quiet) {
                    brake_left_ms_ = 0; /* stands: switch off on the next sample */
                }
            }
            return;
        }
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
        loadBlock(filt);
        sum_abs_ += filt;
        sum_cnt_++;
        if (filt > peak_) {
            peak_ = filt;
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
