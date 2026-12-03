/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "app/control.h"

#include <Arduino.h>
#include <esp_attr.h>
#include <string.h>

#include "app/settings.h"
#include "app/shared.h"
#include "vdm/crc16.h"

namespace app
{

namespace
{

constexpr uint32_t kTickMs = 1000;
constexpr uint32_t kFailsafeSyncMs = 30000;
constexpr uint32_t kValveTestTimeoutMs = 30UL * 60UL * 1000UL;
constexpr uint32_t kRtcMagic = 0x56444d33; /* "VDM3" (layout 3) */
/* 1-Wire interval during a sensor calibration: the STM32's minimum */
constexpr uint16_t kCalibrationIntervalS = 5;

struct RtcState {
    uint32_t magic;
    uint8_t count;
    vdm::PiSnapshot snaps[vdm::kMaxZones];
    uint16_t interval_restore; /* 1-Wire interval to restore after a calibration, 0: none */
    uint16_t crc;
};

RTC_NOINIT_ATTR RtcState g_rtc;

vdm::ControlEngine g_engine;
vdm::SensorCalibration g_cal;
uint16_t g_interval_restore = 0;         /* see RtcState */
vdm::Model &g_model = *new vdm::Model(); /* copy of the link model, large: heap */
uint32_t g_last_tick = 0;
bool g_kick = true;
uint32_t g_last_failsafe_sync = 0;
uint16_t g_sent[VDM_MAX_CHANNELS] = {};
uint16_t g_sent_valid = 0;
vdm::ZoneAction g_last_action[vdm::kMaxZones] = {};
vdm::SourceState g_last_source[vdm::kMaxSources] = {};
bool g_heap_low = false;
bool g_last_insufficient = false;
uint32_t g_test_ms = 0; /* last valve test action */

uint16_t rtcCrc()
{
    return vdm_crc16(reinterpret_cast<const uint8_t *>(&g_rtc), offsetof(RtcState, crc));
}

void saveRtc()
{
    RtcState s;
    memset(&s, 0, sizeof(s));
    s.magic = kRtcMagic;
    s.count = g_engine.snapshot(s.snaps, vdm::kMaxZones);
    s.interval_restore = g_interval_restore;
    g_rtc = s;
    g_rtc.crc = rtcCrc();
}

void restoreRtc()
{
    if (g_rtc.magic != kRtcMagic || g_rtc.count > vdm::kMaxZones || g_rtc.crc != rtcCrc()) {
        return;
    }
    g_interval_restore = g_rtc.interval_restore; /* calibration interrupted by the restart */
    for (uint8_t i = 0; i < g_rtc.count; i++) {
        g_rtc.snaps[i].zone_id[vdm::kIdSize - 1] = '\0';
    }
    g_engine.restore(g_rtc.snaps, g_rtc.count);
    espLog(VDM_LOG_INFO, "controller state of %u zone(s) restored after the restart", g_rtc.count);
}

void logChanges()
{
    const vdm::Config &c = config();
    for (uint8_t i = 0; i < c.zone_count; i++) {
        vdm::ZoneAction a = g_engine.zone(i).action;
        vdm::ZoneAction was = g_last_action[i];
        g_last_action[i] = a;
        if (a == was) {
            continue;
        }
        if (a == vdm::ZoneAction::Fallback) {
            espLog(VDM_LOG_WARN, "zone %s: temperature %s, fallback position", c.zones[i].name,
                   vdm::sourceStateName(g_engine.zone(i).source));
        } else if (was == vdm::ZoneAction::Fallback) {
            espLog(VDM_LOG_INFO, "zone %s: temperature available again", c.zones[i].name);
        }
    }
    for (uint8_t i = 0; i < c.source_count; i++) {
        vdm::SourceState st = g_engine.source(i).state;
        vdm::SourceState was = g_last_source[i];
        g_last_source[i] = st;
        bool bad = st == vdm::SourceState::Stale || st == vdm::SourceState::Missing;
        bool was_bad = was == vdm::SourceState::Stale || was == vdm::SourceState::Missing;
        if (bad && !was_bad) {
            espLog(VDM_LOG_WARN, "source %s: %s", c.sources[i].name, vdm::sourceStateName(st));
        } else if (!bad && was_bad && st == vdm::SourceState::Ok) {
            espLog(VDM_LOG_INFO, "source %s: values again", c.sources[i].name);
        }
    }

    /* memory: warn once below 30 kB, again after it recovered above 45 kB */
    uint32_t heap = ESP.getFreeHeap();
    if (!g_heap_low && heap < 30000) {
        g_heap_low = true;
        espLog(VDM_LOG_WARN, "ESP32 memory low: %lu bytes free", static_cast<unsigned long>(heap));
    } else if (g_heap_low && heap > 45000) {
        g_heap_low = false;
    }

    bool insufficient = g_engine.flow().insufficient;
    if (insufficient != g_last_insufficient) {
        g_last_insufficient = insufficient;
        espLog(insufficient ? VDM_LOG_WARN : VDM_LOG_INFO,
               insufficient ? "flow guard: minimum total opening cannot be reached"
                            : "flow guard: minimum total opening reached again");
    }
}

void sendTargets()
{
    Command cmd{};
    cmd.type = CommandType::SetTargets;
    for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
        const vdm::ValveStatus &v = g_engine.valve(ch);
        uint16_t bit = static_cast<uint16_t>(1u << ch);
        if (v.has_target && (!(g_sent_valid & bit) || g_sent[ch] != v.effective)) {
            cmd.mask |= bit;
            cmd.targets[ch] = v.effective;
        }
    }
    if (cmd.mask == 0 || !sendCommand(cmd)) {
        return;
    }
    for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
        if ((cmd.mask >> ch) & 1u) {
            g_sent[ch] = cmd.targets[ch];
        }
    }
    g_sent_valid |= cmd.mask;
}

/* Settings the ESP32 keeps on the STM32, in one message so they do not
 * overwrite each other: the failsafe position follows the fallback
 * position; the 1-Wire interval is the minimum during a sensor
 * calibration and restored afterwards (also after an ESP32 restart). */
void syncSystemConfig(uint32_t now)
{
    if (!g_model.sys_valid || g_model.state != vdm::LinkState::Connected) {
        return;
    }
    vdm_system_config_t want = g_model.sys;
    want.failsafe_pos = static_cast<uint16_t>(config().flow.fallback_pct * 10u);
    bool running = g_cal.state() == vdm::SensorCalibration::State::Running;
    if (running) {
        want.sensor_interval_s = kCalibrationIntervalS;
    } else if (g_interval_restore != 0) {
        want.sensor_interval_s = g_interval_restore;
        if (g_model.sys.sensor_interval_s == g_interval_restore) {
            g_interval_restore = 0; /* restored */
        }
    }
    bool fs = want.failsafe_pos != g_model.sys.failsafe_pos;
    bool iv = want.sensor_interval_s != g_model.sys.sensor_interval_s;
    if ((!fs && !iv) || now - g_last_failsafe_sync < kFailsafeSyncMs) {
        return;
    }
    g_last_failsafe_sync = now;
    Command cmd{};
    cmd.type = CommandType::SetSystemConfig;
    cmd.sys = want;
    if (!sendCommand(cmd)) {
        return;
    }
    if (fs) {
        espLog(VDM_LOG_INFO, "STM32 failsafe position set to the fallback position %u %%",
               config().flow.fallback_pct);
    }
    if (iv) {
        espLog(VDM_LOG_INFO, "STM32 1-Wire interval set to %u s%s", want.sensor_interval_s,
               running ? " for the calibration" : " (restored)");
    }
}

void evaluate(uint32_t now)
{
    char err[8];
    readModel(g_model, err, sizeof(err));
    g_engine.updateFromModel(g_model, now);
    g_engine.tick(now);
    bool was_running = g_cal.state() == vdm::SensorCalibration::State::Running;
    g_cal.update(g_model, now);
    if (was_running && g_cal.state() == vdm::SensorCalibration::State::Done) {
        espLog(VDM_LOG_INFO, "1-Wire calibration finished (%u sensors)", g_cal.count());
    }
}

} // namespace

static void setBase()
{
    char base[96];
    mqttBaseTopic(base, sizeof(base));
    g_engine.setMqttBase(base);
}

void controlBegin()
{
    setBase();
    g_engine.configure(config(), millis());
    restoreRtc();
}

void controlReconfigure()
{
    setBase();
    g_engine.configure(config(), millis());
    g_kick = true;
}

void controlMqtt(const char *topic, const char *payload, size_t len)
{
    g_engine.onMqtt(topic, payload, len, millis());
}

const vdm::SensorCalibration &sensorCalibration()
{
    return g_cal;
}

void sensorCalibrationStart(uint32_t duration_s)
{
    char err[8];
    readModel(g_model, err, sizeof(err));
    g_cal.start(g_model, millis(), duration_s * 1000u);
    /* faster 1-Wire readings during the run, the old interval is restored */
    if (g_model.sys_valid && g_interval_restore == 0 &&
        g_model.sys.sensor_interval_s > kCalibrationIntervalS) {
        g_interval_restore = g_model.sys.sensor_interval_s;
    }
    g_last_failsafe_sync = 0;
    g_kick = true;
    espLog(VDM_LOG_INFO, "1-Wire calibration started: %u sensors, %lu min", g_cal.count(),
           static_cast<unsigned long>(duration_s / 60u));
}

void sensorCalibrationStop()
{
    g_cal.stop(millis());
    g_last_failsafe_sync = 0; /* restore the interval at once */
    g_kick = true;
}

/* the next target for the channel is sent even if it equals the last one */
static void forgetSent(int ch)
{
    if (ch >= 0) {
        g_sent_valid &= static_cast<uint16_t>(~(1u << ch));
    }
}

vdm::ControlEngine::Result valveTestStart(uint8_t ch)
{
    int old = g_engine.testChannel();
    if (old == ch) {
        g_test_ms = millis();
        return vdm::ControlEngine::Result::Ok;
    }
    if (old >= 0) {
        valveTestEnd();
    }
    vdm::ControlEngine::Result r = g_engine.testStart(ch);
    if (r == vdm::ControlEngine::Result::Ok) {
        g_test_ms = millis();
        forgetSent(ch);
        g_kick = true;
        espLog(VDM_LOG_INFO, "valve test started: valve %u", ch + 1u);
    }
    return r;
}

void valveTestEnd()
{
    int ch = g_engine.testChannel();
    if (ch < 0) {
        return;
    }
    valveTestRelease();
    g_engine.testEnd();
    forgetSent(ch);
    g_kick = true;
    espLog(VDM_LOG_INFO, "valve test ended: valve %u", ch + 1u);
}

bool valveTestMove(int dir)
{
    if (g_engine.testChannel() < 0) {
        return false;
    }
    g_test_ms = millis();
    g_engine.setTestTarget(dir > 0 ? 1000 : 0);
    g_kick = true;
    return true;
}

bool valveTestRelease()
{
    int ch = g_engine.testChannel();
    if (ch < 0) {
        return false;
    }
    g_test_ms = millis();
    g_engine.clearTestTarget();
    forgetSent(ch);
    g_kick = true;
    Command cmd{};
    cmd.type = CommandType::Stop;
    cmd.value = static_cast<uint16_t>(1u << ch);
    return sendCommand(cmd);
}

bool valveTestStep(int delta_permille)
{
    int ch = g_engine.testChannel();
    if (ch < 0) {
        return false;
    }
    /* from the test target, else from where the STM32 stopped the valve */
    int32_t base;
    const vdm::ValveStatus &v = g_engine.valve(ch);
    if (v.has_target) {
        base = v.effective;
    } else if (g_model.valves_valid && g_model.valves[ch].actual <= 1000) {
        base = g_model.valves[ch].actual;
    } else {
        return false;
    }
    int32_t t = base + delta_permille;
    return valveTestGoto(static_cast<uint16_t>(t < 0 ? 0 : (t > 1000 ? 1000 : t)));
}

bool valveTestGoto(uint16_t permille)
{
    if (g_engine.testChannel() < 0) {
        return false;
    }
    g_test_ms = millis();
    g_engine.setTestTarget(permille);
    g_kick = true;
    return true;
}

void controlKick()
{
    g_kick = true;
}

void controlLoop()
{
    uint32_t now = millis();
    if (!g_kick && now - g_last_tick < kTickMs) {
        return;
    }
    g_kick = false;
    g_last_tick = now;
    if (g_engine.testChannel() >= 0 && now - g_test_ms > kValveTestTimeoutMs) {
        espLog(VDM_LOG_INFO, "valve test: no action for 30 min");
        valveTestEnd();
    }
    evaluate(now);
    sendTargets();
    syncSystemConfig(now);
    logChanges();
    saveRtc();
}

const vdm::ControlEngine &engine()
{
    return g_engine;
}

vdm::ControlEngine::Result controlSetTarget(uint8_t ch, uint16_t permille)
{
    vdm::ControlEngine::Result r = g_engine.setManualTarget(ch, permille);
    if (r == vdm::ControlEngine::Result::Ok) {
        g_kick = true;
    }
    return r;
}

} // namespace app
