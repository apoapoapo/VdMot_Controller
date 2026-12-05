/*
 * Integration test: ESP32 LinkClient <-> STM32 Controller (real firmware
 * core of firmware/stm32) with valve, 1-Wire and EEPROM simulators,
 * connected by a wire that can drop or corrupt bytes.
 */
#include <stdlib.h>
#include <unity.h>

#include <deque>
#include <memory>
#include <new>

#include "core/link_client.h"

/* STM32 core sources (unity build) */
#include "core/controller.cpp"
#include "core/link_server.cpp"
#include "core/motor_run.cpp"
#include "core/onewire.cpp"
#include "core/sensor_manager.cpp"
#include "core/storage.cpp"
#include "core/valve_manager.cpp"
#include "support/fake_eeprom.h"
#include "support/fake_onewire.h"
#include "support/sim.h"

namespace
{

struct Wire {
    std::deque<uint8_t> q;
    uint32_t error_per_mille = 0;
    uint32_t dropped = 0;
    bool cut = false;
    void put(const uint8_t *d, size_t n)
    {
        for (size_t i = 0; i < n; i++) {
            if (cut)
                continue;
            uint8_t b = d[i];
            if (error_per_mille && (uint32_t)(rand() % 1000) < error_per_mille) {
                if (rand() % 2) {
                    dropped++;
                    continue;
                }
                b ^= (uint8_t)(1u << (rand() % 8));
            }
            q.push_back(b);
        }
    }
};

struct ToStm : vdm::ByteSink {
    Wire w;
    void write(const uint8_t *d, size_t n) override
    {
        w.put(d, n);
    }
};
struct ToEsp : vdm::LinkPort {
    Wire w;
    void write(const uint8_t *d, size_t n) override
    {
        w.put(d, n);
    }
};

struct NoSystem : vdm::SystemPort {
    int resets = 0;
    void reset() override
    {
        resets++;
    }
    vdm::PlatformDiag diag() override
    {
        return {0, 0, 0};
    }
    void clearDiag() override {}
};

const vdm::BoardInfo kInfo = {2, 0, 0, 1, VDM_HW_C2, VDM_MCU_F411, {0}, VDM_CAP_DS18B20, 0};

/* the STM32 side; can be "rebooted" by recreating it */
struct Stm {
    sim::Board board;
    vdm::MotorRun run{board};
    vdm::ValveManager vm{board, run};
    vdm::Storage storage;
    sim::FakeBus bus;
    vdm::SensorManager sensors{bus};
    NoSystem system;
    vdm::Controller ctl;
    Stm(sim::FakeEeprom &e, ToEsp &out, double x0)
        : storage(e), ctl(kInfo, vm, sensors, storage, system, out)
    {
        for (int ch = 2; ch < 12; ch++)
            board.v[ch].connected = false;
        board.v[0].x = x0;
        static vdm::RunCapture capture;
        vm.setCaptureBuffer(&capture);
        for (uint32_t i = 0; i < 3; i++) {
            sim::OwDevice d = sim::makeDevice(vdm::onewire::kFamilyDs18b20, 0x40 + i);
            d.temp_mc = 21000 + (int32_t)i * 100;
            bus.devs.push_back(d);
        }
    }
};

struct Rig {
    sim::FakeEeprom eeprom;
    ToStm to_stm;
    ToEsp to_esp;
    std::unique_ptr<Stm> stm;
    vdm::LinkClient client{to_stm};
    uint32_t now = 0;
    bool stm_alive = true;

    Rig()
    {
        reboot(0.3);
    }

    /* the ESP32 restarts: a fresh LinkClient that knows nothing */
    void restartEsp()
    {
        client.~LinkClient();
        new (&client) vdm::LinkClient(to_stm);
        to_esp.w.q.clear();
    }

    void reboot(double x0)
    {
        double x = stm ? stm->board.v[0].x : x0;
        stm.reset(new Stm(eeprom, to_esp, x));
        stm->ctl.begin(now);
    }

    void step()
    {
        now++;
        if (stm_alive) {
            int pulses;
            int16_t i = stm->board.step(&pulses);
            for (int k = 0; k < pulses; k++)
                stm->run.onPulse();
            stm->run.onSample(i);
            /* ~11 bytes per ms at 115200 baud */
            for (int k = 0; k < 11 && !to_stm.w.q.empty(); k++) {
                stm->ctl.onLinkByte(to_stm.w.q.front(), now);
                to_stm.w.q.pop_front();
            }
            stm->ctl.tick(now);
        } else {
            to_stm.w.q.clear();
        }
        for (int k = 0; k < 11 && !to_esp.w.q.empty(); k++) {
            client.onByte(to_esp.w.q.front(), now);
            to_esp.w.q.pop_front();
        }
        client.tick(now);
    }
    void runMs(uint32_t ms)
    {
        for (uint32_t i = 0; i < ms; i++)
            step();
    }
    const vdm::Model &m() const
    {
        return client.model();
    }
};

} // namespace

void setUp(void)
{
    srand(1);
}
void tearDown(void) {}

static void test_handshake_and_initial_data(void)
{
    Rig r;
    r.runMs(3000);
    TEST_ASSERT_EQUAL(vdm::LinkState::Connected, r.m().state);
    TEST_ASSERT_TRUE(r.m().hello_valid);
    TEST_ASSERT_EQUAL_UINT8(VDM_MCU_F411, r.m().hello.mcu);
    TEST_ASSERT_TRUE(r.m().valves_valid);
    TEST_ASSERT_TRUE(r.m().sys_valid);
    TEST_ASSERT_TRUE(r.m().motor_valid);
    TEST_ASSERT_TRUE(r.m().diag_valid);
    TEST_ASSERT_EQUAL_UINT16(1000, r.m().sys.failsafe_pos);
    TEST_ASSERT_EQUAL_UINT8(3, r.m().sensor_total);
    TEST_ASSERT_EQUAL_INT32(21000, r.m().sensors[0].value);
    /* channel 5 has no valve; it is checked after channel 0 is calibrated */
    TEST_ASSERT_NOT_EQUAL(VDM_MODE_IDLE, r.m().valves[5].mode);
    r.runMs(120000);
    TEST_ASSERT_EQUAL_UINT8(VDM_MODE_NOT_CONNECTED, r.m().valves[5].mode);
    TEST_ASSERT_EQUAL_UINT32(1, r.m().stats.link_ups);
    TEST_ASSERT_EQUAL_UINT32(0, r.m().stats.timeouts);
}

static void test_target_via_link(void)
{
    Rig r;
    r.runMs(2000);
    TEST_ASSERT_TRUE(r.client.setTarget(0, 650));
    r.runMs(10u * 60u * 1000u);
    const vdm_valve_state_t &s = r.m().valves[0];
    TEST_ASSERT_EQUAL_UINT8(VDM_MODE_IDLE, s.mode);
    TEST_ASSERT_EQUAL_UINT16(650, s.target);
    TEST_ASSERT_UINT16_WITHIN(6, 650, s.actual);
    TEST_ASSERT_DOUBLE_WITHIN(0.006, 0.65, r.stm->board.v[0].x);
    TEST_ASSERT_TRUE(r.m().calibration_valid[0]);
    bool logged = false;
    for (uint8_t i = 0; i < r.m().log_count; i++) {
        logged = logged || strstr(r.m().log[i].text, "valve 1 calibrated") != nullptr;
    }
    TEST_ASSERT_TRUE(logged);
    TEST_ASSERT_TRUE(r.m().detail_valid[0]);

    /* run reports: the last one of valve 1 is the move to 65 % */
    int last = -1;
    for (uint8_t i = 0; i < r.m().move_count; i++) {
        if (r.m().move(i).m.channel == 0) {
            last = i;
        }
    }
    TEST_ASSERT_TRUE(last >= 0);
    const vdm_evt_move_t &mv = r.m().move(static_cast<uint8_t>(last)).m;
    TEST_ASSERT_EQUAL_UINT8(VDM_JOB_MOVE, mv.job);
    TEST_ASSERT_EQUAL_UINT16(650, mv.target);
    TEST_ASSERT_EQUAL_UINT16(s.actual, mv.to);
}

static void test_detail_follows_calibration(void)
{
    /* the detail of a calibrated valve is fetched right away, not in the
     * round robin over all channels */
    Rig r;
    uint32_t ms = 0;
    while (!r.m().calibration_valid[0] && ms < 10u * 60u * 1000u) {
        r.runMs(10);
        ms += 10;
    }
    TEST_ASSERT_TRUE(r.m().calibration_valid[0]);
    r.runMs(500);
    TEST_ASSERT_TRUE(r.m().detail_valid[0]);
    TEST_ASSERT_EQUAL_UINT32(r.m().calibration[0].open_counts, r.m().details[0].open_counts);
    TEST_ASSERT_EQUAL_UINT32(r.m().calibration[0].close_counts, r.m().details[0].close_counts);
}

struct TestSink : vdm::CaptureSink {
    vdm_capture_info_t info{};
    std::vector<uint16_t> iv;
    std::vector<uint8_t> cls;
    std::vector<int16_t> ma10;
    int begins = 0;
    int ends = 0;
    bool captureBegin(const vdm_capture_info_t &i) override
    {
        info = i;
        iv.clear();
        cls.clear();
        ma10.clear();
        begins++;
        return true;
    }
    void captureChunk(const vdm_capture_chunk_t &c) override
    {
        for (uint8_t k = 0; k < c.count; k++) {
            if (c.part == VDM_CAPTURE_PART_EDGES) {
                iv.push_back(c.iv_us[k]);
                cls.push_back(c.cls[k]);
            } else {
                ma10.push_back(c.ma10[k]);
            }
        }
    }
    void captureEnd(const vdm_capture_info_t &) override
    {
        ends++;
    }
};

static void test_capture_via_link(void)
{
    Rig r;
    TestSink sink;
    r.client.setCaptureSink(&sink);
    r.runMs(2000);
    TEST_ASSERT_TRUE(r.client.setTarget(0, 650));
    r.runMs(5u * 60u * 1000u);
    TEST_ASSERT_TRUE(r.client.captureArm(0));
    r.runMs(500);
    TEST_ASSERT_TRUE(r.m().capture_valid);
    TEST_ASSERT_EQUAL_UINT8(VDM_CAPTURE_ARMED, r.m().capture.state);
    TEST_ASSERT_TRUE(r.client.setTarget(0, 300));
    r.runMs(60000);
    const vdm_capture_info_t &ci = r.m().capture;
    TEST_ASSERT_EQUAL_UINT8(VDM_CAPTURE_DONE, ci.state);
    TEST_ASSERT_TRUE(r.m().capture_complete);
    TEST_ASSERT_FALSE(r.m().capture_fetching);
    TEST_ASSERT_EQUAL_INT(1, sink.begins);
    TEST_ASSERT_EQUAL_INT(1, sink.ends);
    TEST_ASSERT_EQUAL_UINT8(1, ci.runs);
    TEST_ASSERT_EQUAL_UINT8(0, ci.run[0].open);
    TEST_ASSERT_TRUE(ci.edges > 1000);
    TEST_ASSERT_EQUAL_size_t(ci.edges, sink.iv.size());
    TEST_ASSERT_EQUAL_size_t(ci.samples, sink.ma10.size());
    const vdm::RunCapture *rc = r.stm->vm.captureBuffer();
    TEST_ASSERT_EQUAL_MEMORY(rc->iv_us, sink.iv.data(), ci.edges * sizeof(uint16_t));
    TEST_ASSERT_EQUAL_MEMORY(rc->cls, sink.cls.data(), ci.edges);
    TEST_ASSERT_EQUAL_MEMORY(rc->ma10, sink.ma10.data(), ci.samples * sizeof(int16_t));
    TEST_ASSERT_EQUAL_UINT32(0, r.m().stats.timeouts);
    /* nothing is fetched twice */
    r.runMs(20000);
    TEST_ASSERT_EQUAL_INT(1, sink.begins);

    /* the ESP32 restarts: it finds the finished capture and fetches it */
    r.restartEsp();
    TestSink sink2;
    r.client.setCaptureSink(&sink2);
    r.runMs(20000);
    TEST_ASSERT_TRUE(r.m().capture_complete);
    TEST_ASSERT_EQUAL_UINT8(VDM_CAPTURE_DONE, r.m().capture.state);
    TEST_ASSERT_EQUAL_size_t(ci.edges, sink2.iv.size());
    TEST_ASSERT_EQUAL_INT(0, r.m().capture_error[0]);

    /* fetch again on request; a lost STM32 capture gives an error */
    TEST_ASSERT_TRUE(r.client.captureFetch());
    r.runMs(20000);
    TEST_ASSERT_EQUAL_INT(2, sink2.begins);
    TEST_ASSERT_TRUE(r.m().capture_complete);
    r.reboot(0.3);
    r.runMs(3000);
    TEST_ASSERT_TRUE(r.client.captureFetch());
    r.runMs(3000);
    TEST_ASSERT_FALSE(r.m().capture_complete);
    TEST_ASSERT_FALSE(r.m().capture_fetching);
    TEST_ASSERT_TRUE(strstr(r.m().capture_error, "status") != nullptr);
}

static void test_raw_request(void)
{
    Rig r;
    r.runMs(2000);
    TEST_ASSERT_TRUE(r.client.rawRequest(7, VDM_MSG_GET_DIAG, nullptr, 0));
    r.runMs(200);
    TEST_ASSERT_EQUAL_UINT16(7, r.m().raw.id);
    TEST_ASSERT_TRUE(r.m().raw.answered);
    TEST_ASSERT_EQUAL_UINT8(VDM_OK, r.m().raw.payload[0]);
    TEST_ASSERT_EQUAL_UINT8(1u + VDM_DIAG_LEN, r.m().raw.len);
    const uint8_t ch = 0;
    TEST_ASSERT_TRUE(r.client.rawRequest(8, VDM_MSG_GET_VALVE_DETAIL, &ch, 1));
    TEST_ASSERT_TRUE(r.client.rawRequest(9, 0x7E, nullptr, 0));
    r.runMs(300);
    TEST_ASSERT_EQUAL_UINT16(9, r.m().raw.id);
    TEST_ASSERT_EQUAL_UINT8(VDM_ERR_UNKNOWN_MSG, r.m().raw.payload[0]);
    TEST_ASSERT_FALSE(r.client.rawRequest(0, VDM_MSG_PING, nullptr, 0));
    TEST_ASSERT_FALSE(r.client.rawRequest(10, VDM_EVT_MOVE, nullptr, 0));
    uint8_t big[vdm::LinkClient::kRequestMax + 1] = {};
    TEST_ASSERT_FALSE(r.client.rawRequest(11, VDM_MSG_PING, big, sizeof(big)));
}

static void test_noisy_wire(void)
{
    Rig r;
    r.to_stm.w.error_per_mille = 5;
    r.to_esp.w.error_per_mille = 5;
    r.runMs(3000);
    TEST_ASSERT_TRUE(r.client.setTarget(0, 400));
    TEST_ASSERT_TRUE(r.client.setTarget(1, 300));
    r.runMs(20u * 60u * 1000u);
    TEST_ASSERT_EQUAL(vdm::LinkState::Connected, r.m().state);
    TEST_ASSERT_TRUE(r.m().stats.retries > 0);
    TEST_ASSERT_UINT16_WITHIN(6, 400, r.m().valves[0].actual);
    TEST_ASSERT_UINT16_WITHIN(6, 300, r.m().valves[1].actual);
    TEST_ASSERT_DOUBLE_WITHIN(0.006, 0.40, r.stm->board.v[0].x);
    TEST_ASSERT_DOUBLE_WITHIN(0.006, 0.30, r.stm->board.v[1].x);
    /* every channel was calibrated exactly once despite retransmissions */
    TEST_ASSERT_EQUAL_UINT32(0, r.stm->board.violations);
}

static void test_stm_reboot_resends_targets(void)
{
    Rig r;
    r.runMs(2000);
    r.client.setTarget(0, 500);
    r.runMs(5u * 60u * 1000u);
    TEST_ASSERT_UINT16_WITHIN(6, 500, r.m().valves[0].actual);
    /* the target is not stored yet on the STM32 (lazy write), so after a
     * reboot it comes up with its startup target ... */
    r.reboot(0);
    r.runMs(5u * 60u * 1000u);
    TEST_ASSERT_EQUAL_UINT32(1, r.m().stats.stm_reboots);
    TEST_ASSERT_EQUAL(vdm::LinkState::Connected, r.m().state);
    /* ... and the ESP32 sends the user's target again */
    TEST_ASSERT_EQUAL_UINT16(500, r.m().valves[0].target);
    TEST_ASSERT_UINT16_WITHIN(6, 500, r.m().valves[0].actual);
}

static void test_silent_stm_requests_hard_reset(void)
{
    Rig r;
    r.runMs(2000);
    r.stm_alive = false;
    r.runMs(6000); /* noticed with the next poll (detail every 5 s) */
    TEST_ASSERT_EQUAL(vdm::LinkState::Disconnected, r.m().state);
    TEST_ASSERT_FALSE(r.client.takeHardResetRequest());
    r.runMs(25000); /* 30 s after the last answer */
    TEST_ASSERT_TRUE(r.client.takeHardResetRequest());
    r.runMs(60000);
    TEST_ASSERT_FALSE(r.client.takeHardResetRequest()); /* not again so soon */
    r.runMs(5u * 60u * 1000u);
    TEST_ASSERT_TRUE(r.client.takeHardResetRequest());
    r.stm_alive = true;
    r.runMs(3000);
    TEST_ASSERT_EQUAL(vdm::LinkState::Connected, r.m().state);
}

static void test_commands_and_errors(void)
{
    Rig r;
    r.runMs(2000);
    vdm_system_config_t c = r.m().sys;
    c.link_timeout_s = 120;
    TEST_ASSERT_TRUE(r.client.setSystemConfig(c));
    r.runMs(500);
    TEST_ASSERT_EQUAL_UINT16(120, r.m().sys.link_timeout_s);

    TEST_ASSERT_TRUE(r.client.setChannels(0x0001));
    r.runMs(500);
    TEST_ASSERT_EQUAL_UINT8(VDM_MODE_DISABLED, r.m().valves[3].mode);
    /* a target for a disabled channel is rejected and dropped */
    r.client.setTarget(3, 200);
    r.runMs(500);
    TEST_ASSERT_TRUE(strlen(r.client.lastError()) > 0);
    r.runMs(5000);
    TEST_ASSERT_EQUAL_UINT32(0, r.m().stats.timeouts);

    TEST_ASSERT_TRUE(r.client.sensorScan());
    r.runMs(1000);
    TEST_ASSERT_TRUE(r.m().scan_valid);
    TEST_ASSERT_EQUAL_UINT8(3, r.m().scan.total);
}

static void test_restart_stm32_via_link(void)
{
    Rig r;
    r.runMs(3000);
    TEST_ASSERT_TRUE(r.client.resetStm32());
    r.runMs(200);
    TEST_ASSERT_EQUAL_INT(1, r.stm->system.resets); /* the STM32 executed the reset */
    /* the real STM32 restarts now: simulate it with the reset cause */
    r.reboot(0);
    r.runMs(3000);
    TEST_ASSERT_EQUAL(vdm::LinkState::Connected, r.m().state);
    TEST_ASSERT_EQUAL_UINT32(1, r.m().stats.stm_reboots);
    bool logged = false;
    for (uint8_t i = 0; i < r.m().log_count; i++) {
        logged = logged || strstr(r.m().log[i].text, "STM32 restarted") != nullptr;
    }
    TEST_ASSERT_TRUE(logged);
}

static void test_pause_link_triggers_failsafe(void)
{
    Rig r;
    r.runMs(2000);
    vdm_system_config_t c = r.m().sys;
    c.link_timeout_s = 30;
    TEST_ASSERT_TRUE(r.client.setSystemConfig(c));
    r.client.setTarget(0, 200);
    r.runMs(3u * 60u * 1000u);
    TEST_ASSERT_FALSE(r.stm->ctl.failsafeActive());

    r.client.pause(r.now, 45000);
    r.runMs(40000);
    TEST_ASSERT_TRUE(r.stm->ctl.failsafeActive());
    TEST_ASSERT_TRUE(r.m().pause_left_s > 0);
    TEST_ASSERT_FALSE(r.client.takeHardResetRequest()); /* no reset because of a pause */
    r.runMs(3u * 60u * 1000u);
    TEST_ASSERT_FALSE(r.stm->ctl.failsafeActive()); /* ended by the next request */
    TEST_ASSERT_EQUAL_UINT32(0, r.m().pause_left_s);
    bool logged = false;
    for (uint8_t i = 0; i < r.m().log_count; i++) {
        logged = logged || strstr(r.m().log[i].text, "failsafe (link timeout)") != nullptr;
    }
    TEST_ASSERT_TRUE(logged);
    /* the valve was opened by the failsafe and goes back to the user's target */
    TEST_ASSERT_UINT16_WITHIN(6, 200, r.m().valves[0].actual);
}

/* hardware test 2: the ESP32 restarts during the failsafe */
static void test_failsafe_with_esp_restart_restores_targets(void)
{
    Rig r;
    r.runMs(2000);
    vdm_system_config_t c = r.m().sys;
    c.link_timeout_s = 30;
    TEST_ASSERT_TRUE(r.client.setSystemConfig(c));
    r.client.setTarget(0, 200);
    r.runMs(3u * 60u * 1000u);
    r.client.pause(r.now, 60000);
    r.runMs(5000);
    r.restartEsp(); /* forgets the pause and the user's target */
    r.stm_alive = true;
    /* the new ESP32 needs a while to come up again */
    for (uint32_t k = 0; k < 40000; k++) {
        int pulses;
        int16_t i = r.stm->board.step(&pulses);
        for (int p = 0; p < pulses; p++)
            r.stm->run.onPulse();
        r.stm->run.onSample(i);
        r.now++;
        r.stm->ctl.tick(r.now);
    }
    TEST_ASSERT_TRUE(r.stm->ctl.failsafeActive());
    r.runMs(3u * 60u * 1000u);
    TEST_ASSERT_FALSE(r.stm->ctl.failsafeActive());
    TEST_ASSERT_EQUAL_UINT16(200, r.m().valves[0].target);
    TEST_ASSERT_UINT16_WITHIN(6, 200, r.m().valves[0].actual);
}

static bool logHas(Rig &r, const char *text)
{
    for (uint8_t i = 0; i < r.m().log_count; i++) {
        const vdm::LogEntry &e = r.m().log[(r.m().log_head + i) % vdm::Model::kLogSize];
        if (strstr(e.text, text) != nullptr)
            return true;
    }
    return false;
}

static void test_unplug_and_replug_are_logged(void)
{
    Rig r;
    r.client.setTarget(1, 300);
    r.runMs(5u * 60u * 1000u);
    TEST_ASSERT_EQUAL_UINT8(VDM_MODE_IDLE, r.m().valves[1].mode);
    TEST_ASSERT_FALSE(logHas(r, "not connected")); /* empty channels at start: no entries */
    r.stm->board.v[1].connected = false;
    r.client.setTarget(1, 600);
    r.runMs(10000);
    TEST_ASSERT_EQUAL_UINT8(VDM_MODE_NOT_CONNECTED, r.m().valves[1].mode);
    TEST_ASSERT_TRUE(logHas(r, "valve 2 not connected"));
    r.stm->board.v[1].connected = true;
    r.runMs(3u * 60u * 1000u); /* re-detection after 1 min */
    TEST_ASSERT_TRUE(logHas(r, "valve 2 connected again"));
}

static void test_reference_run_logs_the_drift(void)
{
    Rig r;
    r.client.setTarget(0, 500);
    r.runMs(5u * 60u * 1000u);
    TEST_ASSERT_UINT16_WITHIN(6, 500, r.m().valves[0].actual);
    r.stm->board.v[0].x -= 0.05; /* slipped without being counted */
    TEST_ASSERT_TRUE(r.client.reference(1u << 0, VDM_REF_CLOSE));
    r.runMs(2u * 60u * 1000u);
    TEST_ASSERT_TRUE(logHas(r, "valve 1 at the closing endstop"));
    bool found = false;
    for (uint8_t i = 0; i < r.m().log_count; i++) {
        const char *d = strstr(r.m().log[i].text, "drift ");
        if (d != nullptr) {
            long drift = strtol(d + 6, nullptr, 10);
            TEST_ASSERT_INT32_WITHIN(20, -250, drift); /* 5 % of the 5000-pulse close stroke */
            found = true;
        }
    }
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_DOUBLE_WITHIN(0.006, 0.5, r.stm->board.v[0].x); /* back at the target */
}

static void test_early_endstop_is_logged_once(void)
{
    Rig r;
    r.client.setTarget(0, 500);
    r.runMs(5u * 60u * 1000u);
    r.stm->board.v[0].x -= 0.10; /* really 10 % more closed */
    TEST_ASSERT_TRUE(r.client.reference(1u << 0, VDM_REF_CLOSE));
    r.runMs(2u * 60u * 1000u);
    TEST_ASSERT_TRUE(logHas(r, "far too early, checking again"));
    TEST_ASSERT_TRUE(logHas(r, "valve 1: closing endstop confirmed"));
    TEST_ASSERT_DOUBLE_WITHIN(0.006, 0.5, r.stm->board.v[0].x);
}

static void test_suspend_for_update(void)
{
    Rig r;
    r.runMs(2000);
    r.client.suspend(r.now);
    r.runMs(60000);
    TEST_ASSERT_EQUAL(vdm::LinkState::Updating, r.m().state);
    TEST_ASSERT_FALSE(r.client.takeHardResetRequest());
    r.client.resume(r.now);
    r.runMs(3000);
    TEST_ASSERT_EQUAL(vdm::LinkState::Connected, r.m().state);
}

int main(void)
{
    UNITY_BEGIN();
    RUN_TEST(test_handshake_and_initial_data);
    RUN_TEST(test_target_via_link);
    RUN_TEST(test_detail_follows_calibration);
    RUN_TEST(test_capture_via_link);
    RUN_TEST(test_raw_request);
    RUN_TEST(test_noisy_wire);
    RUN_TEST(test_stm_reboot_resends_targets);
    RUN_TEST(test_silent_stm_requests_hard_reset);
    RUN_TEST(test_commands_and_errors);
    RUN_TEST(test_restart_stm32_via_link);
    RUN_TEST(test_pause_link_triggers_failsafe);
    RUN_TEST(test_failsafe_with_esp_restart_restores_targets);
    RUN_TEST(test_unplug_and_replug_are_logged);
    RUN_TEST(test_reference_run_logs_the_drift);
    RUN_TEST(test_early_endstop_is_logged_once);
    RUN_TEST(test_suspend_for_update);
    return UNITY_END();
}
