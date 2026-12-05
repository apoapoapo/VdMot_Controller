/*
 * MotorRun - real-time part of a single motor movement.
 *
 * The main loop prepares and starts a run; two interrupt sources feed it:
 *   onSample()  1 kHz timer, with the motor current in 0.1 mA (signed)
 *   onPulse()   back-EMF commutation pulse (one per detected revolution step)
 *
 * Both interrupt handlers must run at the same NVIC priority so that they
 * never preempt each other. Ownership of the shared state is handed over
 * through `phase_`:
 *   Idle/Done  -> owned by the main loop
 *   Running/Coasting -> owned by the interrupt handlers
 *
 * The motor is switched off directly from interrupt context (MotorPort::
 * disableAll()) as soon as a stop condition is detected; pulses are still
 * counted for kCoastMs afterwards so the position stays exact.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <stdint.h>

#include "core/ports.h"
#include "core/run_capture.h"
#include "vdm/link.h"

namespace vdm
{

enum class RunOutcome : uint8_t {
    None,
    TargetReached, /* requested number of pulses counted */
    Endstop,       /* current above the endstop threshold, or motor stalled */
    OpenCircuit,   /* current below the open-circuit threshold */
    Overcurrent,   /* current above the hard limit (short circuit) */
    Timeout,       /* run took longer than allowed */
    NoPulses,      /* current flows, but not a single pulse arrived */
    Aborted,       /* stopped by the main loop */
};

struct RunParams {
    uint32_t target_pulses;    /* 0 = run until the endstop */
    uint16_t ref_current_ma10; /* running current of this direction, 0 = measure it */
    uint8_t endstop_factor;    /* endstop if |I| > ref * factor / 10 */
    uint16_t endstop_abs_ma10; /* absolute endstop threshold */
    uint16_t inrush_blank_ms;
    uint16_t opencircuit_ma10;
    uint16_t opencircuit_ms;
    uint32_t timeout_ms;
    /* edges this long after switching on are ignored: the step of the motor
     * current passes the AC-coupled pulse detector as a false edge (measured:
     * closing at 7-8 ms and 10-11 ms, the first commutation from 19 ms) */
    uint16_t start_ignore_ms;
    /* stopping at the target (vdm_brake_mode_t) and its duration; the
     * direction of travel is needed for it */
    Dir dir;
    uint8_t brake_mode;
    uint8_t brake_ms;
    /* typical pulse interval of this valve and direction from an earlier
     * long run (RunResult::iv_steady_us), 0 = unknown. It caps the holdoff:
     * a typical interval learned from the slow start of a short run would
     * otherwise reject the short commutation intervals for the whole run. */
    uint32_t iv_hint_us;
};

struct RunResult {
    RunOutcome outcome;
    uint32_t pulses;        /* including pulses counted while coasting */
    uint32_t duration_ms;   /* until the motor was switched off */
    uint16_t mean_ma10;     /* mean |I| after the inrush blanking while the motor turned
                             * (up to the last pulse, so a stall does not count) */
    uint16_t peak_ma10;     /* peak filtered |I| after the inrush blanking */
    uint16_t peak_all_ma10; /* peak filtered |I| over the whole run, inrush included */
    uint32_t coast_pulses;  /* part of `pulses` counted after switching off */
    /* intervals between pulses while driven, without the first kIvSkip */
    uint32_t iv_count;
    uint32_t iv_min_us;
    uint32_t iv_mean_us;
    uint32_t iv_max_us;
    uint16_t iv_short;                    /* below 1/2 of the running average: extra pulse? */
    uint16_t iv_long;                     /* above 1.6 times the running average: missed pulse? */
    uint16_t iv_hist[VDM_MOVE_HIST_BINS]; /* see vdm_evt_move_t */
    uint16_t rejected;                    /* edges ignored (holdoff, start), not in `pulses` */
    uint16_t inserted; /* missed pulses added (interval about twice the typical one) */
    uint16_t resync;   /* typical interval re-learned (it was off by a factor of ~2) */
    /* edges judged against the revolution pattern (0: it never locked) */
    uint16_t pattern_edges;
    /* mean interval at steady speed (see kSteadyFrom), 0 if the run was
     * shorter; the hint for the next runs */
    uint32_t iv_steady_us;
    /* load profile from 100 ms means of the filtered current, see
     * MotorRun::kBlockMs; kNone if the run was too short */
    uint16_t plateau_ma10;  /* running current: lowest median of three block means */
    uint16_t settle_pulses; /* pulses from the start until the current is on the plateau */
    uint16_t tail_pulses;   /* pulses from the knee where the current starts to rise to the end */
};

class MotorRun
{
  public:
    static constexpr int16_t kHardLimitMa10 = 2500; /* 250 mA */
    static constexpr uint8_t kHardLimitSamples = 3;
    static constexpr uint8_t kEndstopSamples = 20;
    /* no pulse for this long while current flows: the motor stalls. That is
     * an endstop if the run expects one (target_pulses == 0) or if pulses
     * were counted before, otherwise the pulse detection is broken. */
    static constexpr uint16_t kStallMs = 1000;
    static constexpr uint16_t kCoastMs = 100;
    /* start-up intervals not used for the interval statistics */
    static constexpr uint8_t kIvSkip = 2;
    /* the pulse holdoff starts once the average interval is known */
    static constexpr uint8_t kHoldoffAfter = 8;
    /* the holdoff uses at most kHintCapPct % of RunParams::iv_hint_us */
    static constexpr uint8_t kHintCapPct = 125;
    /* steady interval: mean of the intervals kSteadyFrom..kSteadyTo-1 that
     * also enter the typical interval (12 revolutions of 6 commutations
     * after the start), if at least half of them did */
    static constexpr uint16_t kSteadyFrom = 36;
    static constexpr uint16_t kSteadyTo = 108;
    /* split interval: a long interval followed by two short ones (each below
     * kSplitPct of it, together shorter than it) and a long one again. The
     * edge between the two short ones is an extra edge of the detector
     * (measured at the start-up of closing moves and under load: e.g. 5.9 /
     * 2.8 + 1.7 / 5.5 ms where the motor turns 5.9 / 4.5 / 5.5). Applied
     * before the revolution pattern is locked, also before the holdoff has
     * an average. */
    static constexpr uint8_t kSplitPct = 60;
    /* plausibility window: if at least half of kResyncWindow edges are
     * ignored, or more than half of the intervals are long, the typical
     * interval is wrong and is learned again from those intervals */
    static constexpr uint8_t kResyncWindow = 16;
    /* the commutation edges repeat with the revolution of the motor: six
     * intervals of different length (e.g. 3.1/5.2/2.5/4.4/3.3/4.4 ms). Once
     * two revolutions in a row match (each interval within 10 %), every
     * edge is checked against the same edge of the revolution before. */
    static constexpr uint8_t kPatternEdges = 6;
    /* load profile: means over blocks of kBlockMs; the first kStartBlocks
     * and the last kEndBlocks are kept. The lowest median of three blocks from
     * kPlateauAfterMs after the inrush blanking on is the running current of the run; from
     * then on the endstop threshold is relative to it instead of the
     * reference current (a valve's force rises gradually near the closing
     * endstop, so the threshold decides how far it is pressed). It starts
     * late enough to skip the free travel of the spindle at the open end
     * (measured: up to 150 pulses, 0.6 s), with its lower current. */
    static constexpr uint16_t kBlockMs = 100;
    static constexpr uint8_t kStartBlocks = 30;
    static constexpr uint8_t kEndBlocks = 40;
    static constexpr uint16_t kPlateauAfterMs = 1500;
    /* adaptive reverse braking: at least this long, and only after the
     * first edge while braking it ends after no edge for 3 typical
     * intervals, but not less than kBrakeQuietMinMs (measured on valve 6:
     * the first edge after reversing up to ~30 ms late) */
    static constexpr uint16_t kBrakeMinMs = 20;
    static constexpr uint16_t kBrakeQuietMinMs = 8;
    /* reverse braking ends after this many edges: the motor would turn back */
    static constexpr uint8_t kBrakeMaxEdges = 5;
    /* "on the plateau": within this many percent of it */
    static constexpr uint8_t kPlateauPct = 5;
    /* knee of the force rise at the end: a flat line followed by a straight
     * rise (a hinge) is fitted by least squares to the block means of the
     * last kEndBlocks over their position in pulses, the knee scanned in
     * steps of kKneeStepPulses. The level before the knee is fitted locally,
     * so it does not depend on the lowest block of the whole run, and the
     * fit averages over all blocks instead of one crossing a threshold
     * (captures replayed with added noise and waviness: within +-30 pulses,
     * a threshold crossing up to 700). A knee needs kKneeFlatBlocks before it and a
     * rise by kPlateauPct at the end. */
    static constexpr uint8_t kKneeStepPulses = 4;
    static constexpr uint8_t kKneeFlatBlocks = 3;
    static constexpr uint16_t kNone = 0xFFFFu;

    explicit MotorRun(MotorPort &port) : port_(port) {}

    /* --- main loop ----------------------------------------------------- */

    /* Arms a run. The caller enables the motor driver right afterwards.
     * Returns false if a run is still active or not yet released. */
    bool start(const RunParams &params);
    /* Records the edges and the current of the next runs into `c`
     * (appended), nullptr stops recording. Only while no run is active. */
    void setCapture(RunCapture *c)
    {
        capture_ = c;
    }
    /* Requests a stop; the run then ends with RunOutcome::Aborted. */
    void abort();
    /* True once the run has ended and coasting is over. */
    bool done() const;
    /* True from start() until done(). */
    bool active() const;
    /* Result of the finished run (valid while done()). */
    RunResult result() const;
    /* Returns ownership to the main loop for the next start(). */
    void release();
    /* Live values for status reports while active. */
    uint32_t livePulses() const
    {
        return pulses_;
    }
    int16_t liveCurrentMa10() const;

    /* --- interrupt context --------------------------------------------- */

    /* `now_us`: free-running microsecond clock (wraps) for the pulse
     * intervals; without it the 1 ms sample clock is used */
    void onPulse(uint32_t now_us);
    void onPulse()
    {
        pulse(elapsed_ms_ * 1000u, false); /* no holdoff with the ms clock */
    }
    void onSample(int16_t current_ma10);

  private:
    enum Phase : uint8_t { kIdle, kRunning, kCoasting, kDone };

    void finish(RunOutcome outcome);
    void pulse(uint32_t now_us, bool timed);
    void intervalStats(uint32_t iv);
    void histogram(uint32_t iv, uint32_t avg);
    void windowEdge();
    void countPulse(uint32_t now_us, bool driven, uint8_t phase, uint32_t extra);
    void captureEdge(uint32_t iv, uint8_t cls, uint16_t resync_before);
    void setThreshold(uint16_t ref_ma10);
    bool patternEdge(uint32_t now_us, uint32_t raw, uint16_t resync_before);
    void patternLearn(uint32_t iv, uint32_t extra);
    void patternWindow();
    void patternUnlock();
    void loadBlock(uint16_t filt);
    void loadProfile(RunResult &r) const;
    /* pulses at the knee of the force rise at the end, kNone without one */
    uint32_t kneePulses() const;
    /* records a counted interval; true if it ends a split interval and the
     * edge two before was taken back */
    bool splitEdge(uint32_t iv);

    MotorPort &port_;
    RunParams params_{};
    uint16_t threshold_ma10_ = 0;

    volatile uint8_t phase_ = kIdle;
    volatile bool abort_request_ = false;
    volatile bool target_hit_ = false;
    /* braking after the target: ms left, direction currently applied */
    volatile uint8_t brake_left_ms_ = 0;
    volatile bool braking_ = false;
    uint16_t brake_done_ms_ = 0;  /* ms braked so far */
    uint16_t brake_quiet_ms_ = 0; /* ms since the last edge while braking */
    uint8_t brake_edges_ = 0;     /* edges counted while braking */
    Dir brake_dir_ = Dir::Close;
    volatile uint32_t pulses_ = 0;
    volatile uint32_t last_pulse_ms_ = 0;
    volatile int32_t filtered_x16_ = 0; /* IIR state, 0.1 mA * 16 */

    /* written by the interrupt handlers only */
    uint32_t elapsed_ms_ = 0;
    uint32_t coast_ms_ = 0;
    uint32_t stop_ms_ = 0;
    uint8_t hard_cnt_ = 0;
    uint8_t endstop_cnt_ = 0;
    uint32_t low_ms_ = 0;
    uint64_t sum_abs_ = 0;
    uint32_t sum_cnt_ = 0;
    uint64_t turn_sum_ = 0; /* sum_abs_/sum_cnt_ at the last pulse */
    uint32_t turn_cnt_ = 0;
    uint16_t peak_ = 0;
    uint16_t peak_all_ = 0;
    RunOutcome outcome_ = RunOutcome::None;

    /* pulse statistics, interrupt context */
    uint32_t coast_pulses_ = 0;
    uint32_t last_us_ = 0;
    uint32_t iv_seen_ = 0; /* intervals since the start */
    uint32_t iv_cnt_ = 0;  /* intervals in the statistics */
    uint32_t iv_steady_ = 0;
    uint32_t steady_sum_ = 0;
    uint16_t steady_n_ = 0;
    uint32_t iv_min_ = 0;
    uint32_t iv_max_ = 0;
    uint64_t iv_sum_ = 0;
    uint32_t iv_avg_x8_ = 0; /* running average * 8 */
    uint16_t iv_short_ = 0;
    uint16_t iv_long_ = 0;
    uint16_t iv_hist_[VDM_MOVE_HIST_BINS] = {};
    uint16_t rejected_ = 0;
    uint16_t inserted_ = 0;
    uint16_t resync_ = 0;
    RunCapture *capture_ = nullptr;
    bool edge_seen_ = false;
    uint32_t last_edge_us_ = 0; /* last edge, counted or not */
    /* plausibility window of the typical interval */
    uint8_t win_edges_ = 0;
    uint8_t win_rej_ = 0;  /* ignored edges */
    uint8_t prev_rej_ = 0; /* ignored edges of the window before */
    uint8_t win_long_ = 0; /* intervals above 1.4 times the typical one */
    uint8_t win_ins_ = 0;  /* pulses added */
    uint32_t win_rej_sum_ = 0;
    uint32_t win_long_sum_ = 0;
    uint8_t win_short_ = 0; /* counted intervals below 0.6 times the typical one */
    uint32_t win_short_sum_ = 0;
    /* revolution pattern */
    bool pat_lock_ = false;
    uint8_t pat_pos_ = 0;
    uint8_t pat_hist_n_ = 0;
    uint32_t pat_ref_[kPatternEdges] = {};      /* expected intervals */
    uint32_t pat_hist_[2 * kPatternEdges] = {}; /* last intervals, for locking */
    uint32_t sp_iv_[3] = {};                    /* last counted intervals, for split intervals */
    uint8_t sp_n_ = 0;
    uint16_t pat_edges_ = 0;
    uint8_t pat_win_edges_ = 0;
    uint8_t pat_win_glitch_ = 0;
    uint8_t pat_win_double_ = 0;
    uint32_t pat_win_start_us_ = 0;
    /* load profile */
    uint32_t blk_sum_ = 0;
    uint16_t blk_n_ = 0;
    bool blk_low_ = false;
    uint16_t blk_start_pulses_ = 0;
    uint16_t plateau_ = kNone;
    uint8_t st_n_ = 0;
    uint16_t st_ma_[kStartBlocks] = {};
    uint16_t st_p_[kStartBlocks] = {}; /* pulses at the start of the block */
    uint8_t en_head_ = 0;
    uint8_t en_n_ = 0;
    uint16_t en_ma_[kEndBlocks] = {};
    uint16_t en_p_[kEndBlocks] = {}; /* pulses at the start of the block */
    uint16_t en_end_p_ = 0;          /* pulses at the end of the newest block */
    uint16_t med_[3] = {};           /* last block means, kNone with a gap */
    uint8_t med_n_ = 0;
};

} // namespace vdm
