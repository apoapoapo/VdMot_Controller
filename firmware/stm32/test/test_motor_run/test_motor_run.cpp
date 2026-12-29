#include <cmath>
#include <unity.h>

#include "core/motor_run.h"

using vdm::MotorRun;
using vdm::RunOutcome;
using vdm::RunParams;

namespace
{

struct FakeMotor : vdm::MotorPort {
    int disables = 0;
    void power(bool) override {}
    void select(uint8_t, vdm::Dir) override {}
    void enable(uint8_t) override {}
    void disableAll() override
    {
        disables++;
    }
    int dir_changes = 0;
    vdm::Dir last_dir = vdm::Dir::Open;
    void setDirection(vdm::Dir d) override
    {
        dir_changes++;
        last_dir = d;
    }
};

FakeMotor motor;
MotorRun *run;

RunParams params(uint32_t target = 0)
{
    RunParams p{};
    p.target_pulses = target;
    p.ref_current_ma10 = 200;
    p.endstop_factor = 17;
    p.endstop_abs_ma10 = 1000;
    p.inrush_blank_ms = 250;
    p.opencircuit_ma10 = 20;
    p.opencircuit_ms = 500;
    p.timeout_ms = 10000;
    return p;
}

/* feeds `ms` samples of `ma10`, a pulse every `pulse_every` ms (0: none) */
void feed(uint32_t ms, int16_t ma10, uint32_t pulse_every)
{
    for (uint32_t i = 1; i <= ms && !run->done(); i++) {
        if (pulse_every != 0 && i % pulse_every == 0) {
            run->onPulse();
        }
        run->onSample(ma10);
    }
}

void finishCoast()
{
    for (int i = 0; i < 200 && !run->done(); i++) {
        run->onSample(0);
    }
}

} // namespace

void setUp(void)
{
    motor = FakeMotor{};
    run = new MotorRun(motor);
}
void tearDown(void)
{
    delete run;
}

static void test_target_reached_counts_coast_pulses(void)
{
    TEST_ASSERT_TRUE(run->start(params(100)));
    TEST_ASSERT_TRUE(run->active());
    feed(200, 200, 2); /* 100 pulses after 200 ms */
    TEST_ASSERT_TRUE(motor.disables >= 1);
    /* coasting: two more pulses */
    run->onPulse();
    run->onPulse();
    finishCoast();
    TEST_ASSERT_TRUE(run->done());
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::TargetReached, r.outcome);
    TEST_ASSERT_EQUAL_UINT32(102, r.pulses);
    TEST_ASSERT_EQUAL_UINT32(2, r.coast_pulses);
    TEST_ASSERT_FALSE(run->start(params())); /* not released yet */
    run->release();
    TEST_ASSERT_TRUE(run->start(params()));
}

static void test_brake_by_reversing(void)
{
    RunParams p = params(100);
    p.dir = vdm::Dir::Open;
    p.brake_mode = VDM_BRAKE_REVERSE;
    p.brake_ms = 10;
    TEST_ASSERT_TRUE(run->start(p));
    feed(200, 200, 2);
    TEST_ASSERT_EQUAL(0, motor.disables); /* still driven, reversed */
    TEST_ASSERT_EQUAL(1, motor.dir_changes);
    TEST_ASSERT_TRUE(motor.last_dir == vdm::Dir::Close);
    /* the motor still turns the old way for a moment: counted */
    run->onPulse();
    run->onPulse();
    for (int i = 0; i < 9; i++) {
        run->onSample(500);
    }
    TEST_ASSERT_EQUAL(0, motor.disables);
    run->onSample(500);
    run->onSample(500);
    TEST_ASSERT_TRUE(motor.disables >= 1);
    TEST_ASSERT_EQUAL(1, motor.dir_changes);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::TargetReached, r.outcome); /* the high current is no endstop */
    TEST_ASSERT_EQUAL_UINT32(102, r.pulses);
    TEST_ASSERT_EQUAL_UINT32(2, r.coast_pulses);
}

static void test_brake_by_alternating(void)
{
    RunParams p = params(100);
    p.dir = vdm::Dir::Close;
    p.brake_mode = VDM_BRAKE_ALTERNATE;
    p.brake_ms = 5;
    TEST_ASSERT_TRUE(run->start(p));
    feed(200, 200, 2);
    TEST_ASSERT_EQUAL(0, motor.disables);
    /* reversed at the target pulse, toggled on the sample right after it */
    TEST_ASSERT_EQUAL(2, motor.dir_changes);
    TEST_ASSERT_TRUE(motor.last_dir == vdm::Dir::Close);
    run->onPulse(); /* edges of the toggled current are ignored */
    for (int i = 0; i < 6; i++) {
        run->onSample(500);
    }
    TEST_ASSERT_TRUE(motor.disables >= 1);
    TEST_ASSERT_EQUAL(6, motor.dir_changes); /* switched once, toggled 5 times */
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::TargetReached, r.outcome);
    TEST_ASSERT_EQUAL_UINT32(100, r.pulses);
}

/* runs to the target with a pulse every 4 ms (timed edges); returns the
 * time of the last edge in us */
static uint32_t runToTarget(const RunParams &p)
{
    TEST_ASSERT_TRUE(run->start(p));
    uint32_t us = 0;
    for (uint32_t ms = 1; ms <= 2000 && !run->done(); ms++) {
        if (ms % 4 == 0 && motor.dir_changes == 0) {
            run->onPulse(us = ms * 1000u);
        }
        run->onSample(200);
        if (motor.dir_changes != 0) {
            break;
        }
    }
    return us;
}

static void test_adaptive_reverse_brake_ends_when_the_motor_stands(void)
{
    RunParams p = params(100);
    p.dir = vdm::Dir::Open;
    p.brake_mode = VDM_BRAKE_REVERSE_ADAPTIVE;
    p.brake_ms = 60;
    uint32_t us = runToTarget(p);
    TEST_ASSERT_EQUAL(1, motor.dir_changes);
    /* slowing down with the pattern of the revolution (9 / 4 / 6 ms), then none */
    uint32_t t0 = us;
    int ms = 0;
    for (; ms < 60 && motor.disables == 0; ms++) {
        if (ms == 9 || ms == 13 || ms == 19) {
            run->onPulse(t0 + (uint32_t)ms * 1000u);
        }
        run->onSample(400);
    }
    /* quiet for 3 typical intervals (12 ms) after the last edge at 19 ms */
    TEST_ASSERT_TRUE(motor.disables >= 1);
    TEST_ASSERT_INT_WITHIN(2, 32, ms);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL_UINT32(103, r.pulses);
    TEST_ASSERT_EQUAL_UINT32(3, r.coast_pulses);
}

static void test_adaptive_brake_waits_for_the_first_edge(void)
{
    RunParams p = params(100);
    p.dir = vdm::Dir::Close;
    p.brake_mode = VDM_BRAKE_REVERSE_ADAPTIVE;
    p.brake_ms = 40;
    uint32_t t0 = runToTarget(p);
    int ms = 0;
    for (; ms < 60 && motor.disables == 0; ms++) {
        if (ms == 30) { /* first edge late, as measured on valve 6 */
            TEST_ASSERT_EQUAL(0, motor.disables);
            run->onPulse(t0 + 30000u);
        }
        run->onSample(400);
    }
    /* the quiet time would end it at 42 ms: the cap of 40 ms comes first */
    TEST_ASSERT_INT_WITHIN(2, 41, ms);
    finishCoast();
    TEST_ASSERT_EQUAL_UINT32(101, run->result().pulses);
}

static void test_reverse_brake_stops_when_the_motor_turns_back(void)
{
    RunParams p = params(100);
    p.dir = vdm::Dir::Open;
    p.brake_mode = VDM_BRAKE_REVERSE;
    p.brake_ms = 60;
    uint32_t t0 = runToTarget(p);
    int ms = 0;
    for (; ms < 60 && motor.disables == 0; ms++) {
        /* the alternating pattern while slowing down (measured 9.1 / 4.3 /
         * 6.1 ms) is no turning back; edges keep coming: it is */
        if (ms == 9 || ms == 13 || ms == 19 || ms == 23 || ms == 27) {
            run->onPulse(t0 + (uint32_t)ms * 1000u);
        }
        if (ms == 20) {
            TEST_ASSERT_EQUAL(0, motor.disables);
        }
        run->onSample(400);
    }
    TEST_ASSERT_TRUE(motor.disables >= 1);
    TEST_ASSERT_INT_WITHIN(1, 28, ms);
    finishCoast();
    TEST_ASSERT_EQUAL_UINT32(105, run->result().pulses);
}

static void test_pulse_interval_statistics_and_holdoff(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    /* start-up: two slow intervals, not used */
    run->onPulse(us);
    run->onPulse(us += 30000);
    run->onPulse(us += 20000);
    /* steady 10 ms, one extra edge (3 ms after a pulse) and one missed
     * pulse (20 ms) */
    for (int i = 0; i < 20; i++) {
        run->onPulse(us += 10000);
    }
    run->onPulse(us += 3000); /* ignored */
    run->onPulse(us += 7000);
    for (int i = 0; i < 10; i++) {
        run->onPulse(us += 10000);
    }
    run->onPulse(us += 20000);
    for (int i = 0; i < 10; i++) {
        run->onPulse(us += 10000);
    }
    run->abort();
    run->onSample(200);
    run->onPulse(us += 15000); /* coasting: not in the statistics */
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::Aborted, r.outcome);
    TEST_ASSERT_EQUAL_UINT32(47, r.pulses); /* the missed one is added */
    TEST_ASSERT_EQUAL_UINT32(1, r.coast_pulses);
    TEST_ASSERT_EQUAL_UINT16(1, r.rejected);
    TEST_ASSERT_EQUAL_UINT16(1, r.inserted);
    TEST_ASSERT_EQUAL_UINT32(42, r.iv_count);
    TEST_ASSERT_EQUAL_UINT32(10000, r.iv_min_us);
    TEST_ASSERT_EQUAL_UINT32(20000, r.iv_max_us);
    TEST_ASSERT_EQUAL_UINT32(430000u / 42u, r.iv_mean_us);
    TEST_ASSERT_EQUAL_UINT16(1, r.iv_short);
    TEST_ASSERT_EQUAL_UINT16(1, r.iv_long);
    uint32_t sum = 0;
    for (unsigned i = 0; i < VDM_MOVE_HIST_BINS; i++) {
        sum += r.iv_hist[i];
    }
    /* the first interval sets the average; the ignored edge is included */
    TEST_ASSERT_EQUAL_UINT32(42, sum);
    TEST_ASSERT_EQUAL_UINT16(1, r.iv_hist[1]); /* 3 ms: 0.3 */
    TEST_ASSERT_EQUAL_UINT16(1, r.iv_hist[8]); /* 20 ms: 2.0 */
    TEST_ASSERT_EQUAL_UINT16(40, r.iv_hist[4]);
}

static void test_missed_pulse_pattern(void)
{
    /* no edge for every fourth commutation (2.5 ms apart): intervals
     * 2.5, 2.5, 2.5, 5 ms; 400 commutations, 300 edges */
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    run->onPulse(us);
    for (int k = 1; k <= 400; k++) {
        us += 2500;
        if (k % 4 != 0) {
            run->onPulse(us);
        }
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    vdm::RunResult r = run->result();
    /* all commutations but those before the typical interval was known
     * (and the last one, no edge follows) */
    TEST_ASSERT_UINT32_WITHIN(4, 396, r.pulses);
    TEST_ASSERT_UINT16_WITHIN(4, 96, r.inserted);
    TEST_ASSERT_EQUAL_UINT16(0, r.rejected);
    TEST_ASSERT_EQUAL_UINT16(0, r.resync);
}

static void test_split_and_missing_edge_in_every_revolution(void)
{
    /* valve 2, build 103, closing: six commutations per revolution, one
     * of them split (about 1.9 + 1.3 ms; the short part sometimes reaches
     * half the typical interval) and one edge missing (7.8 ms) */
    static const uint32_t kRev[] = {4400, 3700, 4200, 2000, 1200, 7800};
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    run->onPulse(us);
    for (int rev = 0; rev < 200; rev++) {
        for (uint32_t iv : kRev) {
            us += iv;
            run->onPulse(us);
        }
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    vdm::RunResult r = run->result();
    /* 6 per revolution; before: about 5 once the short part had lowered
     * the typical interval */
    TEST_ASSERT_UINT32_WITHIN(12, 1200, r.pulses);
}

/* a short closing step of valve 6 (build 105): slow start, then six
 * commutations per revolution with uneven intervals; returns the pulses */
static uint32_t shortStep(uint32_t hint_us)
{
    static const uint32_t kStart[] = {18000, 9000, 14000, 7000, 11000, 5000, 10000,
                                      6000,  9000, 4000,  9000, 5000,  9000};
    static const uint32_t kRev[] = {4900, 3400, 3400, 4000, 4500, 2800};
    RunParams p = params();
    p.iv_hint_us = hint_us;
    TEST_ASSERT_TRUE(run->start(p));
    uint32_t us = 0;
    run->onPulse(us);
    for (uint32_t iv : kStart) {
        us += iv;
        run->onPulse(us);
    }
    for (int rev = 0; rev < 6; rev++) {
        for (uint32_t iv : kRev) {
            us += iv;
            run->onPulse(us);
        }
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    return run->result().pulses;
}

static void test_hint_caps_the_holdoff_in_short_steps(void)
{
    /* 1 + 13 + 36 edges */
    uint32_t without = shortStep(0);
    delete run;
    run = new MotorRun(motor);
    uint32_t with = shortStep(3800);
    TEST_ASSERT_UINT32_WITHIN(1, 50, with);
    TEST_ASSERT_TRUE(without + 8u <= with);
}

static void test_steady_interval_after_a_long_run(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    for (uint32_t k = 0; k < 150; k++) {
        run->onPulse(k * 4000u);
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    TEST_ASSERT_UINT32_WITHIN(100, 4000, run->result().iv_steady_us);
}

static void test_hint_resyncs_a_typical_interval_far_too_long(void)
{
    /* valve 4 (DG, build 114): slow start, then one missing edge per
     * revolution. The hint lets the short intervals through the holdoff,
     * but the typical interval learned at the start has to follow, or the
     * 7.8 ms of the missing edge is never added. */
    static const uint32_t kRev[] = {4400, 3700, 4200, 3900, 7800};
    RunParams p = params();
    p.iv_hint_us = 3900;
    TEST_ASSERT_TRUE(run->start(p));
    uint32_t us = 0;
    run->onPulse(us);
    for (int k = 0; k < 10; k++) {
        us += 8000;
        run->onPulse(us);
    }
    for (int rev = 0; rev < 200; rev++) {
        for (uint32_t iv : kRev) {
            us += iv;
            run->onPulse(us);
        }
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    vdm::RunResult r = run->result();
    /* 11 + 6 per revolution; without the re-sync about 5 per revolution */
    TEST_ASSERT_UINT32_WITHIN(12, 1211, r.pulses);
    TEST_ASSERT_TRUE(r.resync >= 1);
    TEST_ASSERT_EQUAL_UINT16(0, r.rejected);
}

static void test_resync_after_slow_start(void)
{
    /* the first intervals are twice as long (slow start): the typical
     * interval is learned too long, then every real pulse looked like an
     * extra edge and only half the pulses were counted */
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    run->onPulse(us);
    for (int k = 0; k < 12; k++) {
        run->onPulse(us += 8000);
    }
    for (int k = 0; k < 400; k++) {
        run->onPulse(us += 3700);
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL_UINT16(1, r.resync);
    TEST_ASSERT_EQUAL_UINT16(0, r.rejected);
    TEST_ASSERT_EQUAL_UINT32(413, r.pulses);
}

static void test_resync_after_fast_start(void)
{
    /* typical interval learned too short (half): every interval looked
     * like a missed pulse */
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    run->onPulse(us);
    for (int k = 0; k < 12; k++) {
        run->onPulse(us += 1850);
    }
    for (int k = 0; k < 400; k++) {
        run->onPulse(us += 3700);
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL_UINT16(1, r.resync);
    TEST_ASSERT_EQUAL_UINT16(0, r.inserted);
    TEST_ASSERT_EQUAL_UINT32(413, r.pulses);
}

static void test_capture_classes(void)
{
    static vdm::RunCapture cap;
    cap.clear();
    run->setCapture(&cap);
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    run->onSample(200);
    run->onSample(200);
    run->onPulse(us = 2000);
    for (int i = 0; i < 20; i++) {
        run->onPulse(us += 10000);
    }
    run->onPulse(us += 3000); /* ignored */
    run->onPulse(us += 7000);
    run->onPulse(us += 20000); /* one missed */
    run->onPulse(us += 10000);
    run->abort();
    run->onSample(200);
    run->onPulse(us += 15000); /* coasting */
    finishCoast();
    run->setCapture(nullptr);
    TEST_ASSERT_EQUAL_UINT16(26, cap.edges);
    TEST_ASSERT_EQUAL_UINT16(2000, cap.iv_us[0]); /* ms since the start */
    TEST_ASSERT_EQUAL_UINT8(VDM_EDGE_COUNTED, cap.cls[1]);
    TEST_ASSERT_EQUAL_UINT8(VDM_EDGE_IGNORED, cap.cls[21]);
    TEST_ASSERT_EQUAL_UINT16(3000, cap.iv_us[21]);
    TEST_ASSERT_EQUAL_UINT16(7000, cap.iv_us[22]); /* raw: to the ignored edge */
    TEST_ASSERT_EQUAL_UINT8(VDM_EDGE_COUNTED, cap.cls[22]);
    TEST_ASSERT_EQUAL_UINT8(VDM_EDGE_ADDED, cap.cls[23]);
    TEST_ASSERT_EQUAL_UINT8(VDM_EDGE_COUNTED, cap.cls[24]);
    TEST_ASSERT_EQUAL_UINT8(VDM_EDGE_COAST, cap.cls[25]);
    TEST_ASSERT_EQUAL_UINT16(0, cap.samples); /* fewer than 10 samples */
}

static void test_capture_resync_flag(void)
{
    static vdm::RunCapture cap;
    cap.clear();
    run->setCapture(&cap);
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    run->onPulse(us);
    for (int k = 0; k < 12; k++) {
        run->onPulse(us += 8000);
    }
    for (int k = 0; k < 100; k++) {
        run->onPulse(us += 3700);
    }
    for (int k = 0; k < 30; k++) {
        run->onSample(200);
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    run->setCapture(nullptr);
    int flagged = 0;
    for (uint16_t i = 0; i < cap.edges; i++) {
        if (cap.cls[i] & VDM_EDGE_RESYNC_FLAG) {
            flagged++;
            TEST_ASSERT_EQUAL_UINT8(VDM_EDGE_COUNTED, cap.cls[i] & 0x7Fu);
        }
    }
    TEST_ASSERT_EQUAL_INT(1, flagged);
    TEST_ASSERT_EQUAL_UINT16(3, cap.samples);
}

static void test_holdoff_waits_for_the_average(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    /* early in the run nothing is ignored */
    run->onPulse(us);
    run->onPulse(us += 10000);
    run->onPulse(us += 1000);
    for (int i = 0; i < 12; i++) {
        run->onPulse(us += 10000);
    }
    run->onPulse(us += 1000); /* now ignored */
    run->abort();
    run->onSample(200);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL_UINT32(15, r.pulses);
    TEST_ASSERT_EQUAL_UINT16(1, r.rejected);
}

static void test_revolution_pattern(void)
{
    /* six intervals per revolution of different length, as measured on a
     * valve closing; some short edges are missing (merged with the one
     * before) and near the end one interval splits into two edges */
    static const uint32_t kRev[6] = {3000, 5100, 2500, 4400, 3300, 4400};
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    run->onPulse(us);
    uint32_t real = 1; /* the first edge counts */
    for (int rev = 0; rev < 200; rev++) {
        for (int i = 0; i < 6; i++) {
            us += kRev[i];
            real++;
            if (rev > 10 && rev % 7 == 0 && i == 1) {
                continue; /* edge after 5.1 ms missing */
            }
            if (rev >= 170 && i == 4) {
                run->onPulse(us - 1300); /* extra edge within 3.3 ms */
            }
            run->onPulse(us);
        }
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL_UINT32(real, r.pulses);
    TEST_ASSERT_EQUAL_UINT16(27, r.inserted);
    TEST_ASSERT_EQUAL_UINT16(30, r.rejected);
    TEST_ASSERT_EQUAL_UINT16(0, r.resync);
    TEST_ASSERT_TRUE(r.pattern_edges > 1000);
}

static void test_split_intervals_at_the_start(void)
{
    /* measured start-up of a closing move: the short interval of each
     * long/short pair is split by an extra edge (6.8 / 2.7 + 2.2 ms) until
     * the motor is up to speed; the holdoff has no average yet */
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 20000;
    run->onPulse(us);
    uint32_t real = 1;
    for (int i = 0; i < 8; i++) {
        uint32_t l = 7000 - i * 250;
        uint32_t sh = 4600 - i * 100;
        us += l;
        run->onPulse(us);
        us += sh / 2 + 200;
        run->onPulse(us); /* extra edge */
        us += sh / 2 - 200;
        run->onPulse(us);
        real += 2;
    }
    for (int i = 0; i < 200; i++) {
        us += 4200;
        run->onPulse(us);
        us += 3300;
        run->onPulse(us);
        real += 2;
    }
    run->abort();
    run->onSample(200);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL_UINT32(real, r.pulses);
    TEST_ASSERT_EQUAL_UINT16(8, r.rejected);
    TEST_ASSERT_EQUAL_UINT16(0, r.inserted);
}

static void test_load_profile(void)
{
    /* closing from the open end: little current while the spindle runs
     * free, the running current, then a rise until the endstop */
    TEST_ASSERT_TRUE(run->start(params()));
    uint32_t us = 0;
    uint32_t ms = 0;
    uint32_t pulses_at_settle = 0;
    uint32_t pulses_at_rise = 0;
    uint32_t n = 0;
    while (!run->done() && ms < 20000) {
        ms++;
        int16_t ma10;
        if (ms < 800) {
            ma10 = 150;
        } else if (ms < 6000) {
            ma10 = 220;
        } else {
            ma10 = static_cast<int16_t>(220 + (ms - 6000) / 10); /* +1 mA per 100 ms */
        }
        if (ms == 900) {
            pulses_at_settle = n;
        }
        if (ms == 6100) {
            pulses_at_rise = n;
        }
        if (ms % 4 == 0) {
            run->onPulse(us = ms * 1000u);
            n++;
        }
        run->onSample(ma10);
    }
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, r.outcome);
    TEST_ASSERT_UINT16_WITHIN(3, 220, r.plateau_ma10);
    /* 100 ms blocks: within one block (25 pulses) */
    TEST_ASSERT_UINT32_WITHIN(25, pulses_at_settle, r.settle_pulses);
    TEST_ASSERT_UINT32_WITHIN(30, r.pulses - pulses_at_rise, r.tail_pulses);
}

static void test_knee_on_a_wavy_plateau(void)
{
    /* measured: the running current wanders by +-0.4 mA, rises slowly
     * (0.5 mA per 100 ms) at the knee, and one block may dip. The knee and
     * the plateau must follow neither the dip nor the low points. */
    vdm::RunParams p = params();
    p.endstop_factor = 12;
    TEST_ASSERT_TRUE(run->start(p));
    uint32_t ms = 0;
    uint32_t n = 0;
    uint32_t pulses_at_rise = 0;
    while (!run->done() && ms < 20000) {
        ms++;
        double wave = 4.0 * std::sin(ms * 2.0 * 3.14159265 / 1300.0);
        double ma10 = 225.0 + wave;
        if (ms >= 3000 && ms < 3100) {
            ma10 -= 30.0; /* a dip of 3 mA for one block */
        }
        if (ms >= 6000) {
            ma10 += (ms - 6000) / 20.0;
        }
        if (ms == 6000) {
            pulses_at_rise = n;
        }
        if (ms % 4 == 0) {
            run->onPulse(ms * 1000u);
            n++;
        }
        run->onSample(static_cast<int16_t>(ma10));
    }
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, r.outcome);
    TEST_ASSERT_UINT16_WITHIN(5, 221, r.plateau_ma10);
    /* the wave shifts the knee a little: within 40 pulses (160 ms) */
    TEST_ASSERT_UINT32_WITHIN(40, r.pulses - pulses_at_rise, r.tail_pulses);
}

static void test_no_knee_without_rise(void)
{
    /* a move that stops by counting on the plateau: nothing rises */
    vdm::RunParams p = params();
    p.target_pulses = 2000;
    TEST_ASSERT_TRUE(run->start(p));
    uint32_t ms = 0;
    while (!run->done() && ms < 20000) {
        ms++;
        if (ms % 4 == 0) {
            run->onPulse(ms * 1000u);
        }
        run->onSample(static_cast<int16_t>(225.0 + 4.0 * std::sin(ms * 2.0 * 3.14159265 / 1300.0)));
    }
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL_UINT16(0, r.tail_pulses);
}

static void test_load_profile_short_run(void)
{
    TEST_ASSERT_TRUE(run->start(params(50)));
    feed(400, 200, 4);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL_UINT16(MotorRun::kNone, r.plateau_ma10);
    TEST_ASSERT_EQUAL_UINT16(MotorRun::kNone, r.settle_pulses);
    TEST_ASSERT_EQUAL_UINT16(MotorRun::kNone, r.tail_pulses);
}

static void test_endstop_relative_threshold(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    feed(1000, 200, 3);
    TEST_ASSERT_FALSE(run->done());
    feed(500, 400, 0); /* > 20 mA * 1.7 */
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, r.outcome);
    TEST_ASSERT_UINT16_WITHIN(20, 200, r.mean_ma10);
    TEST_ASSERT_TRUE(r.peak_ma10 > 340);
}

static void test_endstop_negative_current(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    feed(600, -200, 3);
    feed(500, -400, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, run->result().outcome);
}

static void test_inrush_is_blanked(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    feed(200, 900, 3); /* inrush 90 mA for 200 ms */
    feed(800, 200, 3);
    TEST_ASSERT_FALSE(run->done());
    run->abort();
    feed(2, 200, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::Aborted, run->result().outcome);
}

static void test_absolute_threshold_without_reference(void)
{
    RunParams p = params();
    p.ref_current_ma10 = 0;
    TEST_ASSERT_TRUE(run->start(p));
    feed(1000, 600, 3); /* 60 mA from the start: becomes the reference */
    TEST_ASSERT_FALSE(run->done());
    feed(200, 1100, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, run->result().outcome);
}

static void test_bad_reference_cannot_exceed_absolute(void)
{
    RunParams p = params();
    p.ref_current_ma10 = 900; /* 90 mA * 1.7 > 100 mA */
    TEST_ASSERT_TRUE(run->start(p));
    feed(500, 200, 3);
    feed(200, 1050, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, run->result().outcome);
}

static void test_open_circuit_needs_consecutive_low_current(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    /* alternating low/normal current must not trip */
    for (int k = 0; k < 20; k++) {
        feed(300, 10, 0);
        feed(50, 200, 1);
    }
    TEST_ASSERT_FALSE(run->done());
    feed(600, 5, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::OpenCircuit, run->result().outcome);
}

static void test_no_pulses(void)
{
    TEST_ASSERT_TRUE(run->start(params(100)));
    feed(1300, 200, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::NoPulses, run->result().outcome);
}

static void test_stall_is_an_endstop(void)
{
    /* run to the endstop: stall without any pulse (already at the end) */
    TEST_ASSERT_TRUE(run->start(params()));
    feed(1300, 250, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, run->result().outcome);
    run->release();

    /* move with a pulse target: stall after some pulses (obstruction) */
    TEST_ASSERT_TRUE(run->start(params(1000)));
    feed(600, 200, 3);
    feed(1300, 250, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, run->result().outcome);
}

static void test_mean_current_excludes_stall(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    feed(1000, 200, 3); /* turning at 20 mA */
    feed(1300, 250, 0); /* stalled at 25 mA until the stall detection */
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, r.outcome);
    TEST_ASSERT_UINT16_WITHIN(5, 200, r.mean_ma10);
}

static void test_dynamic_reference_without_calibration(void)
{
    RunParams p = params();
    p.ref_current_ma10 = 0;
    TEST_ASSERT_TRUE(run->start(p));
    feed(600, 150, 3);  /* free travel: 15 mA, not the running current */
    feed(1500, 200, 3); /* running current measured: 20 mA */
    TEST_ASSERT_FALSE(run->done());
    feed(200, 600, 3); /* 60 mA: above 1.7 x 20 mA, below the 100 mA limit */
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, r.outcome);
    TEST_ASSERT_EQUAL_UINT16(200, r.plateau_ma10);
    TEST_ASSERT_TRUE(r.duration_ms < 2100 + 100); /* by current, not by stall */
}

static void test_threshold_follows_the_running_current(void)
{
    /* stored reference 20 mA, this run runs at 15 mA: 1.3 x 15 = 19.5 mA
     * stops it, 1.3 x 20 would not */
    RunParams p = params();
    p.endstop_factor = 13;
    TEST_ASSERT_TRUE(run->start(p));
    feed(2500, 150, 3);
    TEST_ASSERT_FALSE(run->done());
    feed(500, 210, 3);
    finishCoast();
    vdm::RunResult r = run->result();
    TEST_ASSERT_EQUAL(RunOutcome::Endstop, r.outcome);
    TEST_ASSERT_TRUE(r.duration_ms < 2500 + 100);
}

static void test_overcurrent_even_during_blanking(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    feed(10, 2600, 0);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::Overcurrent, run->result().outcome);
}

static void test_short_spike_is_ignored(void)
{
    TEST_ASSERT_TRUE(run->start(params()));
    feed(500, 200, 3);
    feed(2, 2600, 0); /* 2 samples < kHardLimitSamples */
    feed(500, 200, 3);
    TEST_ASSERT_FALSE(run->done());
}

static void test_timeout(void)
{
    RunParams p = params();
    p.timeout_ms = 2000;
    TEST_ASSERT_TRUE(run->start(p));
    feed(2500, 200, 3);
    finishCoast();
    TEST_ASSERT_EQUAL(RunOutcome::Timeout, run->result().outcome);
    TEST_ASSERT_EQUAL_UINT32(2000, run->result().duration_ms);
}

static void test_pulses_ignored_when_idle(void)
{
    run->onPulse();
    run->onSample(200);
    TEST_ASSERT_FALSE(run->active());
    TEST_ASSERT_TRUE(run->start(params(5)));
    TEST_ASSERT_EQUAL_UINT32(0, run->livePulses());
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_target_reached_counts_coast_pulses);
    RUN_TEST(test_brake_by_reversing);
    RUN_TEST(test_brake_by_alternating);
    RUN_TEST(test_adaptive_reverse_brake_ends_when_the_motor_stands);
    RUN_TEST(test_adaptive_brake_waits_for_the_first_edge);
    RUN_TEST(test_reverse_brake_stops_when_the_motor_turns_back);
    RUN_TEST(test_pulse_interval_statistics_and_holdoff);
    RUN_TEST(test_holdoff_waits_for_the_average);
    RUN_TEST(test_capture_classes);
    RUN_TEST(test_capture_resync_flag);
    RUN_TEST(test_resync_after_slow_start);
    RUN_TEST(test_resync_after_fast_start);
    RUN_TEST(test_missed_pulse_pattern);
    RUN_TEST(test_split_and_missing_edge_in_every_revolution);
    RUN_TEST(test_hint_caps_the_holdoff_in_short_steps);
    RUN_TEST(test_steady_interval_after_a_long_run);
    RUN_TEST(test_hint_resyncs_a_typical_interval_far_too_long);
    RUN_TEST(test_revolution_pattern);
    RUN_TEST(test_split_intervals_at_the_start);
    RUN_TEST(test_load_profile);
    RUN_TEST(test_knee_on_a_wavy_plateau);
    RUN_TEST(test_no_knee_without_rise);
    RUN_TEST(test_load_profile_short_run);
    RUN_TEST(test_endstop_relative_threshold);
    RUN_TEST(test_endstop_negative_current);
    RUN_TEST(test_inrush_is_blanked);
    RUN_TEST(test_absolute_threshold_without_reference);
    RUN_TEST(test_bad_reference_cannot_exceed_absolute);
    RUN_TEST(test_open_circuit_needs_consecutive_low_current);
    RUN_TEST(test_no_pulses);
    RUN_TEST(test_stall_is_an_endstop);
    RUN_TEST(test_dynamic_reference_without_calibration);
    RUN_TEST(test_threshold_follows_the_running_current);
    RUN_TEST(test_mean_current_excludes_stall);
    RUN_TEST(test_overcurrent_even_during_blanking);
    RUN_TEST(test_short_spike_is_ignored);
    RUN_TEST(test_timeout);
    RUN_TEST(test_pulses_ignored_when_idle);
    return UNITY_END();
}
