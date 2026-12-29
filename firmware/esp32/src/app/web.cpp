/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "app/web.h"

#include <ArduinoJson.h>
#include <LittleFS.h>
#include <Update.h>
#include <WebServer.h>
#include <esp_ota_ops.h>
#include <math.h>
#include <time.h>

#include "app/capture_store.h"
#include "app/control.h"
#include "app/mqtt.h"
#include "app/network.h"
#include "app/ota_guard.h"
#include "app/settings.h"
#include "app/shared.h"
#include "app/web_page.h"
#include "core/config_store.h"
#include "core/stm32_flasher.h"
#include "vdm/codec.h"

#ifndef FW_BUILD
#define FW_BUILD 0
#endif

namespace app
{

namespace
{

WebServer server(80);
vdm::Model &g_model = loopModel();        /* shared main loop copy, see shared.h */
vdm::Config &g_next = *new vdm::Config(); /* configuration being changed */
bool g_upload_ok = false;
String g_upload_error;
size_t g_upload_size = 0;
File g_upload_file;
uint32_t g_reboot_at = 0;

const esp_partition_t *otherApp(esp_app_desc_t *desc);

bool authorized()
{
    const vdm::DeviceConfig &d = config().device;
    if (d.web_user[0] == '\0') {
        return true;
    }
    if (server.authenticate(d.web_user, d.web_pwd)) {
        return true;
    }
    server.requestAuthentication(BASIC_AUTH, "VdMot");
    return false;
}

/* JSON straight into the connection, buffered: no String copy of the
 * whole document on the heap */
class ClientWriter
{
  public:
    explicit ClientWriter(WiFiClient c) : c_(c) {}
    ~ClientWriter()
    {
        flush();
    }
    size_t write(uint8_t b)
    {
        buf_[n_++] = b;
        if (n_ == sizeof(buf_)) {
            flush();
        }
        return 1;
    }
    size_t write(const uint8_t *s, size_t len)
    {
        for (size_t i = 0; i < len; i++) {
            write(s[i]);
        }
        return len;
    }
    void flush()
    {
        if (n_ > 0) {
            c_.write(buf_, n_);
            n_ = 0;
        }
    }

  private:
    WiFiClient c_;
    uint8_t buf_[1024];
    size_t n_ = 0;
};

void sendJson(const JsonDocument &doc)
{
    server.setContentLength(measureJson(doc));
    server.send(200, "application/json", "");
    ClientWriter w(server.client());
    serializeJson(doc, w);
}

/* false (and a 503 answer) if the document could not get its memory; logged
 * at most once a minute */
bool docAllocated(const JsonDocument &doc, size_t wanted)
{
    if (doc.capacity() > 0) {
        return true;
    }
    static uint32_t last_log = 0;
    if (last_log == 0 || millis() - last_log > 60000) {
        last_log = millis();
        espLog(VDM_LOG_WARN, "web %s: no memory for %u bytes (free %lu, largest block %lu)",
               server.uri().c_str(), static_cast<unsigned>(wanted),
               static_cast<unsigned long>(ESP.getFreeHeap()),
               static_cast<unsigned long>(ESP.getMaxAllocHeap()));
    }
    server.send(503, "application/json", "{\"ok\":false,\"error\":\"ESP32 out of memory\"}");
    return false;
}

void reply(bool ok, const String &error = String())
{
    StaticJsonDocument<192> doc;
    doc["ok"] = ok;
    if (!ok) {
        doc["error"] = error;
    }
    String out;
    serializeJson(doc, out);
    server.send(ok ? 200 : 400, "application/json", out);
}

String romString(const uint8_t *rom)
{
    char b[24];
    snprintf(b, sizeof(b), "%02X-%02X-%02X-%02X-%02X-%02X-%02X-%02X", rom[0], rom[1], rom[2],
             rom[3], rom[4], rom[5], rom[6], rom[7]);
    return b;
}

/* "all" -> every enabled channel, otherwise a channel number 0..11 */
bool channelMask(uint16_t &mask)
{
    String ch = server.arg("ch");
    if (ch == "all") {
        char err[8];
        mask = VDM_CHANNEL_MASK_ALL;
        if (readModel(g_model, err, sizeof(err)) && g_model.valves_valid) {
            mask = 0;
            for (uint8_t c = 0; c < VDM_MAX_CHANNELS; c++) {
                if (g_model.valves[c].mode != VDM_MODE_DISABLED) {
                    mask |= static_cast<uint16_t>(1u << c);
                }
            }
        }
        return mask != 0;
    }
    long c = ch.toInt();
    if (ch.length() == 0 || c < 0 || c >= VDM_MAX_CHANNELS) {
        return false;
    }
    mask = static_cast<uint16_t>(1u << c);
    return true;
}

bool command(CommandType t, uint16_t value = 0, uint8_t ch = 0)
{
    Command c{};
    c.type = t;
    c.value = value;
    c.channel = ch;
    return sendCommand(c);
}

/* ---------------------------------------------------------------------- */
/* Handlers                                                                */
/* ---------------------------------------------------------------------- */

void handleIndex()
{
    if (!authorized()) {
        return;
    }
    /* always the page of the running firmware, also after an update:
     * "no-cache" alone let browsers show the old page from their
     * back/forward cache */
    server.sendHeader("Cache-Control", "no-store, must-revalidate");
    server.send_P(200, "text/html", kIndexHtml);
}

void putSystemConfig(JsonObject o, const vdm_system_config_t &c)
{
    o["link_timeout_s"] = c.link_timeout_s;
    o["failsafe_pos"] = c.failsafe_pos;
    o["startup_pos"] = c.startup_pos;
    o["sensor_interval_s"] = c.sensor_interval_s;
    o["recal_after_moves"] = c.recal_after_moves;
    o["recal_after_days"] = c.recal_after_days;
}

void putMotorParams(JsonObject o, const vdm_motor_params_t &m)
{
    o["endstop_factor_open"] = m.endstop_factor_open;
    o["endstop_factor_close"] = m.endstop_factor_close;
    o["endstop_abs_ma"] = m.endstop_abs_ma;
    o["inrush_blank_ms"] = m.inrush_blank_ms;
    o["opencircuit_ma10"] = m.opencircuit_ma10;
    o["opencircuit_ms"] = m.opencircuit_ms;
    o["move_timeout_s"] = m.move_timeout_s;
    o["min_stroke_counts"] = m.min_stroke_counts;
    o["max_calib_retries"] = m.max_calib_retries;
    o["brake_mode"] = m.brake_mode;
    o["brake_ms"] = m.brake_ms;
}

/* live values of the room control */
void putControl(JsonObject o)
{
    const vdm::Config &c = config();
    const vdm::ControlEngine &e = engine();

    JsonArray zones = o.createNestedArray("zones");
    for (uint8_t i = 0; i < c.zone_count; i++) {
        const vdm::ZoneConfig &zc = c.zones[i];
        const vdm::ZoneStatus &z = e.zone(i);
        JsonObject zo = zones.createNestedObject();
        zo["id"] = zc.id;
        zo["name"] = zc.name;
        zo["mode"] = vdm::zoneModeName(zc.mode);
        zo["enabled"] = zc.enabled;
        zo["setpoint"] = zc.setpoint;
        zo["cool_setpoint"] = zc.cool_setpoint;
        zo["medium"] = vdm::mediumName(z.medium);
        char srcs[200];
        e.controlSourcesText(i, srcs, sizeof(srcs));
        zo["sources"] = srcs;
        zo["has_source"] = z.has_control_source;
        if (z.has_supply) {
            zo["supply"] = roundf(z.supply * 10.0f) / 10.0f;
        }
        zo["source"] = vdm::sourceStateName(z.source);
        if (z.has_temperature) {
            zo["temperature"] = roundf(z.temperature * 100.0f) / 100.0f;
        }
        if (z.has_output) {
            zo["output"] = roundf(z.output * 10.0f) / 10.0f;
        }
        zo["action"] = vdm::zoneActionName(z.action);
    }

    JsonArray valves = o.createNestedArray("valves");
    for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
        const vdm::ValveStatus &v = e.valve(ch);
        JsonObject vo = valves.createNestedObject();
        vo["name"] = c.valves[ch].name;
        vo["zone"] = c.valves[ch].zone;
        vo["controlled"] = v.controlled;
        vo["eligible"] = v.eligible;
        if (v.test) {
            vo["test"] = true;
        }
        if (v.has_target) {
            vo["requested"] = v.requested;
            vo["effective"] = v.effective;
        }
        if (c.valves[ch].stroke_lo_pct != 0 || c.valves[ch].stroke_hi_pct != 100) {
            vo["stroke_lo"] = c.valves[ch].stroke_lo_pct;
            vo["stroke_hi"] = c.valves[ch].stroke_hi_pct;
        }
    }

    JsonArray sources = o.createNestedArray("sources");
    for (uint8_t i = 0; i < c.source_count; i++) {
        const vdm::SourceStatus &s = e.source(i);
        JsonObject so = sources.createNestedObject();
        so["id"] = c.sources[i].id;
        so["state"] = vdm::sourceStateName(s.state);
        if (s.has_value) {
            so["value"] = roundf(s.value * 100.0f) / 100.0f;
            so["age"] = s.age_s;
        }
    }

    const vdm::FlowStatus &f = e.flow();
    JsonObject fo = o.createNestedObject("flow");
    fo["active"] = f.active;
    fo["insufficient"] = f.insufficient;
    fo["total"] = f.total;
    fo["added"] = f.added;
    fo["min_total"] = c.flow.min_total_pct * 10u;
}

void handleState()
{
    if (!authorized()) {
        return;
    }
    char err[64];
    readModel(g_model, err, sizeof(err));
    const vdm::Model &m = g_model;

    /* sized from the content, so no large block is needed (a fragmented heap
     * may not have one): fixed part, valves, sensors, zones, sources */
    const vdm::Config &cfg = config();
    size_t cap = 6144 + VDM_MAX_CHANNELS * 400u + m.sensor_total * 160u + cfg.zone_count * 560u +
                 cfg.source_count * 96u;
    DynamicJsonDocument doc(cap);
    if (!docAllocated(doc, cap)) {
        return;
    }
    JsonObject esp = doc.createNestedObject("esp");
    char v[24];
    snprintf(v, sizeof(v), "%d.%d.%d+%lu", FW_VERSION_MAJOR, FW_VERSION_MINOR, FW_VERSION_PATCH,
             static_cast<unsigned long>(FW_BUILD));
    esp["version"] = v;
    esp["uptime_s"] = millis() / 1000;
    esp["heap"] = ESP.getFreeHeap();
    esp["heap_size"] = ESP.getHeapSize();
    esp["heap_min"] = ESP.getMinFreeHeap();
    esp["heap_block"] = ESP.getMaxAllocHeap();
    esp["trial_s"] = otaGuardTrialLeft();
    esp_app_desc_t prev;
    if (otherApp(&prev) != nullptr) {
        JsonObject o = esp.createNestedObject("previous");
        o["version"] = prev.version;
        o["date"] = prev.date;
        o["project"] = prev.project_name;
    }

    NetStatus ns = netStatus();
    JsonObject net = doc.createNestedObject("net");
    net["interface"] = ns.interface;
    net["ip"] = ns.ip;
    net["mac"] = ns.mac;
    net["rssi"] = ns.rssi;
    net["ap"] = ns.ap_active;
    net["ap_ssid"] = ns.ap_ssid;
    net["hostname"] = hostname();
    net["mqtt"] = mqttState();
    time_t now_s = time(nullptr);
    if (now_s > 1600000000) {
        struct tm lt;
        localtime_r(&now_s, &lt);
        char tb[24];
        strftime(tb, sizeof(tb), "%Y-%m-%d %H:%M", &lt);
        net["time"] = tb;
    }
    doc["device"] = config().device.name;
    doc["config"] = settingsLoadInfo();
    doc["move_seq"] = m.move_seq;
    if (m.capture_valid) {
        const vdm_capture_info_t &ci = m.capture;
        JsonObject cap = doc.createNestedObject("capture");
        static const char *const kStates[] = {"idle", "armed", "recording", "done"};
        cap["state"] = kStates[ci.state <= VDM_CAPTURE_STATE_LAST ? ci.state : 0];
        if (ci.channel < VDM_MAX_CHANNELS) {
            cap["ch"] = ci.channel;
        }
        cap["seq"] = ci.seq;
        cap["runs"] = ci.runs;
        cap["edges"] = ci.edges;
        cap["samples"] = ci.samples;
        cap["overflow"] = ci.overflow != 0;
        cap["got"] = m.capture_edges_got + m.capture_samples_got;
        vdm_capture_info_t si;
        cap["ready"] = m.capture_complete && captureStore().info(si) && si.seq == ci.seq;
        cap["fetching"] = m.capture_fetching;
        if (m.capture_error[0] != '\0') {
            cap["error"] = m.capture_error;
        }
    }

    JsonObject link = doc.createNestedObject("link");
    link["state"] = vdm::linkStateName(m.state);
    link["paused_s"] = m.pause_left_s;
    JsonObject st = link.createNestedObject("stats");
    st["requests"] = m.stats.requests;
    st["retries"] = m.stats.retries;
    st["timeouts"] = m.stats.timeouts;
    st["link_ups"] = m.stats.link_ups;
    st["stm_reboots"] = m.stats.stm_reboots;
    st["events"] = m.stats.events;
    st["events_lost"] = m.stats.evt_lost;
    st["hard_resets"] = m.stats.hard_resets;

    if (m.hello_valid) {
        JsonObject stm = doc.createNestedObject("stm");
        snprintf(v, sizeof(v), "%u.%u.%u+%lu", m.hello.fw_major, m.hello.fw_minor, m.hello.fw_patch,
                 static_cast<unsigned long>(m.hello.fw_build));
        stm["version"] = v;
        stm["proto"] = m.hello.proto_version;
        stm["mcu"] =
            m.hello.mcu == VDM_MCU_F411 ? "F411" : (m.hello.mcu == VDM_MCU_F401 ? "F401" : "?");
        stm["hw"] = m.hello.hw_rev == VDM_HW_C1 ? "C1" : "C2/C3";
        stm["reset_cause"] = m.hello.reset_cause;
        stm["boot_count"] = m.hello.boot_count;
    }

    JsonArray valves = doc.createNestedArray("valves");
    for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
        const vdm_valve_state_t &s = m.valves[ch];
        JsonObject o = valves.createNestedObject();
        o["ch"] = ch;
        o["mode"] = m.valves_valid ? s.mode : static_cast<uint8_t>(VDM_MODE_UNKNOWN);
        o["flags"] = s.flags;
        o["fault"] = s.fault;
        o["actual"] = m.valves_valid ? s.actual : VDM_POS_UNKNOWN;
        o["target"] = s.target;
        o["current"] = s.current_ma10;
        if (m.detail_valid[ch]) {
            const vdm_valve_detail_t &d = m.details[ch];
            o["open_counts"] = d.open_counts;
            o["close_counts"] = d.close_counts;
            o["top_counts"] = d.top_counts;
            o["bottom_counts"] = d.bottom_counts;
            o["iv_open_us"] = d.iv_open_us;
            o["iv_close_us"] = d.iv_close_us;
            o["moves"] = d.moves_total;
            o["calib_age_h"] = d.calib_age_h;
            o["last_fault"] = d.last_fault;
            o["mean_open"] = d.mean_current_open_ma10;
            o["mean_close"] = d.mean_current_close_ma10;
            o["peak"] = d.peak_current_ma10;
        }
    }

    JsonArray sensors = doc.createNestedArray("sensors");
    for (uint8_t i = 0; i < m.sensor_total && i < vdm::Model::kMaxSensors; i++) {
        const vdm_sensor_value_t &s = m.sensors[i];
        JsonObject o = sensors.createNestedObject();
        o["rom"] = romString(s.rom);
        o["kind"] = s.kind;
        o["status"] = s.status;
        o["age"] = s.age_s;
        o["value"] = s.value;
    }
    if (m.scan_valid) {
        JsonObject sc = doc.createNestedObject("scan");
        sc["total"] = m.scan.total;
        sc["bus_ok"] = m.scan.bus_ok;
    }

    if (m.sys_valid) {
        putSystemConfig(doc.createNestedObject("sys"), m.sys);
    }
    if (m.motor_valid) {
        putMotorParams(doc.createNestedObject("motor"), m.motor);
    }
    /* defaults of this ESP32 firmware's protocol library, for comparison */
    JsonObject defs = doc.createNestedObject("defaults");
    putSystemConfig(defs.createNestedObject("sys"), vdm_system_config_default);
    putMotorParams(defs.createNestedObject("motor"), vdm_motor_params_default);
    if (m.diag_valid) {
        JsonObject o = doc.createNestedObject("diag");
        o["stm_uptime_s"] = m.diag.uptime_s;
        o["stm_rx_ok"] = m.diag.rx_frames_ok;
        o["stm_rx_crc_err"] = m.diag.rx_crc_err;
        o["stm_rx_malformed"] = m.diag.rx_malformed;
        o["stm_rx_overflow"] = m.diag.rx_overflow;
        o["stm_rx_duplicate"] = m.diag.rx_duplicate;
        o["ow_crc_err"] = m.diag.ow_crc_err;
        o["ow_bus_err"] = m.diag.ow_bus_err;
        o["eeprom_writes"] = m.diag.eeprom_writes;
        o["eeprom_err"] = m.diag.eeprom_err;
        o["stm_loop_max_us"] = m.diag.loop_max_us;
    }

    UpdateStatus u = updateStatus();
    JsonObject up = doc.createNestedObject("update");
    up["active"] = u.active;
    up["percent"] = u.percent;
    up["phase"] = u.phase;
    up["result"] = u.result;
    up["detail"] = u.detail;

    putControl(doc.createNestedObject("ctl"));

    doc["error"] = err;
    if (doc.overflowed()) {
        doc["truncated"] = true;
        espLog(VDM_LOG_WARN, "web /api/state: %u bytes were not enough",
               static_cast<unsigned>(cap));
    }
    sendJson(doc);
    otaGuardHealthy(); /* a client got the full state: an update on trial works */
}

/* the logs of both controllers, entry by entry (chunked), without a large
 * document */
void sendLogEntry(const vdm::LogEntry &e, const char *src, bool &first)
{
    StaticJsonDocument<96> d;
    d["ms"] = e.ms;
    d["level"] = e.level;
    d["text"] = e.text; /* const: referenced, serialized right away */
    d["src"] = src;
    char buf[sizeof(e.text) * 2 + 80];
    size_t n = 0;
    if (!first) {
        buf[n++] = ',';
    }
    first = false;
    n += serializeJson(d, buf + n, sizeof(buf) - n);
    server.sendContent(buf, n);
}

void handleLog()
{
    if (!authorized()) {
        return;
    }
    char err[8];
    readModel(g_model, err, sizeof(err));
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "application/json", "");
    server.sendContent("[");
    bool first = true;
    /* both logs are in time order (ESP32 time); merge them, oldest first */
    vdm::LogEntry e; /* one at a time: no copy of the whole log */
    uint8_t i = 0, j = 0;
    bool have_esp = espLogGet(j, e);
    while (i < g_model.log_count || have_esp) {
        const vdm::LogEntry *stm = i < g_model.log_count
                                       ? &g_model.log[(g_model.log_head + i) % vdm::Model::kLogSize]
                                       : nullptr;
        if (stm != nullptr && (!have_esp || static_cast<int32_t>(stm->ms - e.ms) <= 0)) {
            sendLogEntry(*stm, "stm", first);
            i++;
        } else {
            sendLogEntry(e, "esp", first);
            have_esp = espLogGet(++j, e);
        }
    }
    server.sendContent("]");
    server.sendContent(""); /* end of the chunked answer */
}

/* reports of the last motor runs (EVT_MOVE), newest first; ?ch= filters */
void handleMoves()
{
    if (!authorized()) {
        return;
    }
    char err[8];
    readModel(g_model, err, sizeof(err));
    long ch = server.hasArg("ch") ? server.arg("ch").toInt() : -1;
    uint32_t now = millis();
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "application/json", "");
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "{\"seq\":%lu,\"moves\":[",
                     static_cast<unsigned long>(g_model.move_seq));
    server.sendContent(buf, n);
    bool first = true;
    for (int i = g_model.move_count - 1; i >= 0; i--) {
        const vdm::MoveEntry &e = g_model.move(static_cast<uint8_t>(i));
        const vdm_evt_move_t &m = e.m;
        if (ch >= 0 && m.channel != ch) {
            continue;
        }
        n = snprintf(
            buf, sizeof(buf),
            "%s{\"age_s\":%lu,\"ch\":%u,\"job\":%u,\"open\":%u,\"end\":%u,"
            "\"from\":%u,\"to\":%u,\"target\":%u,\"target_pulses\":%lu,"
            "\"pulses\":%lu,\"coast\":%u,\"ms\":%lu,\"mean_ma10\":%u,"
            "\"peak_ma10\":%u,\"iv_min\":%u,\"iv_mean\":%u,\"iv_max\":%u,"
            "\"iv_short\":%u,\"iv_long\":%u,\"rejected\":%u,\"inserted\":%u,\"resync\":%u,"
            "\"pattern\":%u,\"plateau_ma10\":%u,\"settle\":%u,\"tail\":%u,\"hist\":"
            "[%u,%u,%u,%u,%"
            "u,%u,%u,%u,%u,%"
            "u,%u]}",
            first ? "" : ",", static_cast<unsigned long>((now - e.ms) / 1000u), m.channel, m.job,
            m.open, m.end, m.from, m.to, m.target, static_cast<unsigned long>(m.target_pulses),
            static_cast<unsigned long>(m.pulses), m.coast_pulses,
            static_cast<unsigned long>(m.duration_ms), m.mean_ma10, m.peak_ma10, m.iv_min_10us,
            m.iv_mean_10us, m.iv_max_10us, m.iv_short, m.iv_long, m.rejected, m.inserted, m.resync,
            m.pattern_edges, m.plateau_ma10, m.settle_pulses, m.tail_pulses, m.iv_hist[0],
            m.iv_hist[1], m.iv_hist[2], m.iv_hist[3], m.iv_hist[4], m.iv_hist[5], m.iv_hist[6],
            m.iv_hist[7], m.iv_hist[8], m.iv_hist[9], m.iv_hist[10]);
        if (n > 0 && n < static_cast<int>(sizeof(buf))) {
            server.sendContent(buf, n);
            first = false;
        }
    }
    server.sendContent("]}");
    server.sendContent("");
}

void handleTarget()
{
    if (!authorized()) {
        return;
    }
    long ch = server.arg("ch").toInt();
    float pos = server.arg("pos").toFloat();
    if (!server.hasArg("ch") || !server.hasArg("pos") || ch < 0 || ch >= VDM_MAX_CHANNELS ||
        pos < 0.0f || pos > 100.0f) {
        reply(false, "ch 0..11 and pos 0..100 required");
        return;
    }
    switch (controlSetTarget(static_cast<uint8_t>(ch), static_cast<uint16_t>(pos * 10.0f + 0.5f))) {
    case vdm::ControlEngine::Result::Ok:
        reply(true);
        break;
    case vdm::ControlEngine::Result::Controlled:
        reply(false, "the valve belongs to a zone in mode control: change the setpoint or "
                     "switch the zone to manual");
        break;
    default:
        reply(false, "invalid channel or position");
        break;
    }
}

/* valve test: action=start&ch= | end | open | close | release |
 * step&delta=<0.1 %> | goto&pos=<%> */
void handleValveTest()
{
    if (!authorized()) {
        return;
    }
    String a = server.arg("action");
    bool ok = false;
    const char *err = "no valve test active";
    if (a == "start") {
        long ch = server.arg("ch").toInt();
        ok = server.hasArg("ch") && ch >= 0 && ch < VDM_MAX_CHANNELS &&
             valveTestStart(static_cast<uint8_t>(ch)) == vdm::ControlEngine::Result::Ok;
        err = "ch 0..11 required";
    } else if (a == "end") {
        valveTestEnd();
        ok = true;
    } else if (a == "open" || a == "close") {
        ok = valveTestMove(a == "open" ? 1 : -1);
    } else if (a == "release") {
        ok = valveTestRelease();
    } else if (a == "step") {
        long d = server.arg("delta").toInt();
        if (d < -1000 || d > 1000) {
            err = "delta -1000..1000 (0.1 %) required";
        } else {
            ok = valveTestStep(static_cast<int>(d));
            err = "no valve test active or position unknown";
        }
    } else if (a == "goto") {
        float pos = server.arg("pos").toFloat();
        if (!server.hasArg("pos") || pos < 0.0f || pos > 100.0f) {
            err = "pos 0..100 required";
        } else {
            ok = valveTestGoto(static_cast<uint16_t>(pos * 10.0f + 0.5f));
        }
    } else {
        err = "unknown action";
    }
    reply(ok, err);
}

/* run capture: ch=<0..11> arms the next job of the channel, ch=off disarms,
 * ch=fetch fetches the finished capture again */
void handleCapture()
{
    if (!authorized()) {
        return;
    }
    String a = server.arg("ch");
    long ch = a.toInt();
    if (a == "fetch") {
        reply(command(CommandType::CaptureFetch), "queue full");
        return;
    }
    if (a == "off") {
        ch = VDM_CAPTURE_OFF;
    } else if (!server.hasArg("ch") || ch < 0 || ch >= VDM_MAX_CHANNELS) {
        reply(false, "ch 0..11 or off required");
        return;
    }
    reply(command(CommandType::CaptureArm, 0, static_cast<uint8_t>(ch)), "queue full");
}

const char *edgeClass(uint8_t c)
{
    switch (c & 0x7Fu) {
    case VDM_EDGE_COUNTED:
        return "counted";
    case VDM_EDGE_IGNORED:
        return "ignored";
    case VDM_EDGE_ADDED:
        return "added";
    case VDM_EDGE_COAST:
        return "coast";
    case VDM_EDGE_COAST_IGNORED:
        return "coast_ignored";
    case VDM_EDGE_MERGED:
        return "merged";
    default:
        return "?";
    }
}

void csvPos(char *out, size_t len, uint16_t p)
{
    if (p == VDM_POS_UNKNOWN) {
        snprintf(out, len, "?");
    } else {
        snprintf(out, len, "%u.%u", p / 10u, p % 10u);
    }
}

/* the last complete capture as CSV: runs, edges, current */
void handleCaptureCsv()
{
    if (!authorized()) {
        return;
    }
    vdm_capture_info_t ci;
    if (!captureStore().info(ci)) {
        server.send(404, "text/plain", "no capture");
        return;
    }
    static const char *const kJobs[] = {"move", "reference", "calibration", "detection"};
    static const char *const kEnds[] = {"target",  "endstop",   "open_circuit", "overcurrent",
                                        "timeout", "no_pulses", "aborted",      "early_endstop"};
    char name[64];
    snprintf(name, sizeof(name), "attachment; filename=\"capture_valve%u_%u.csv\"", ci.channel + 1u,
             ci.seq);
    server.sendHeader("Content-Disposition", name);
    server.sendHeader("Cache-Control", "no-cache");
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);
    server.send(200, "text/csv", "");
    static char buf[1536];
    int n = snprintf(buf, sizeof(buf),
                     "# VdMot run capture\n# seq,valve,runs,edges,samples,overflow,sample_ms\n"
                     "# %u,%u,%u,%u,%u,%u,%u\n\nruns\nrun,job,dir,end,from,to,edge_start,"
                     "sample_start\n",
                     ci.seq, ci.channel + 1u, ci.runs, ci.edges, ci.samples, ci.overflow,
                     VDM_CAPTURE_SAMPLE_MS);
    server.sendContent(buf, n);
    for (uint8_t r = 0; r < ci.runs; r++) {
        const vdm_capture_run_t &run = ci.run[r];
        char from[8], to[8];
        csvPos(from, sizeof(from), run.from);
        csvPos(to, sizeof(to), run.to);
        n = snprintf(buf, sizeof(buf), "%u,%s,%s,%s,%s,%s,%u,%u\n", r,
                     run.job <= VDM_JOB_LAST ? kJobs[run.job] : "?", run.open ? "open" : "close",
                     run.end <= VDM_RUN_LAST ? kEnds[run.end] : "?", from, to, run.edge_start,
                     run.sample_start);
        server.sendContent(buf, n);
    }

    /* edges: t_us since the start of the run (sum of the intervals) */
    server.sendContent("\nedges\nrun,index,t_us,iv_us,class,resync\n");
    constexpr uint16_t kBatch = 32;
    uint16_t iv[kBatch];
    uint8_t cls[kBatch];
    uint8_t run = 0;
    uint32_t t = 0;
    for (uint16_t off = 0; off < ci.edges;) {
        uint16_t got = captureStore().edges(ci.seq, off, kBatch, iv, cls);
        if (got == 0) {
            server.sendContent("# aborted: a new capture arrived\n");
            break;
        }
        n = 0;
        for (uint16_t k = 0; k < got; k++) {
            uint16_t i = static_cast<uint16_t>(off + k);
            while (run + 1u < ci.runs && i >= ci.run[run + 1u].edge_start) {
                run++;
                t = 0;
            }
            if (run < ci.runs && i == ci.run[run].edge_start) {
                t = 0;
            }
            t += iv[k];
            n += snprintf(buf + n, sizeof(buf) - n, "%u,%u,%lu,%u,%s,%u\n", run, i,
                          static_cast<unsigned long>(t), iv[k], edgeClass(cls[k]),
                          (cls[k] & VDM_EDGE_RESYNC_FLAG) ? 1u : 0u);
        }
        server.sendContent(buf, n);
        off = static_cast<uint16_t>(off + got);
    }

    server.sendContent("\ncurrent\nrun,index,t_ms,ma\n");
    int16_t ma[kBatch];
    run = 0;
    for (uint16_t off = 0; off < ci.samples;) {
        uint16_t got = captureStore().samples(ci.seq, off, kBatch, ma);
        if (got == 0) {
            server.sendContent("# aborted: a new capture arrived\n");
            break;
        }
        n = 0;
        for (uint16_t k = 0; k < got; k++) {
            uint16_t i = static_cast<uint16_t>(off + k);
            while (run + 1u < ci.runs && i >= ci.run[run + 1u].sample_start) {
                run++;
            }
            uint16_t first = run < ci.runs ? ci.run[run].sample_start : 0;
            int v = ma[k];
            n += snprintf(buf + n, sizeof(buf) - n, "%u,%u,%lu,%s%d.%d\n", run, i,
                          static_cast<unsigned long>((i - first + 1u) * VDM_CAPTURE_SAMPLE_MS),
                          v < 0 ? "-" : "", abs(v) / 10, abs(v) % 10);
        }
        server.sendContent(buf, n);
        off = static_cast<uint16_t>(off + got);
    }
    server.sendContent("");
}

/* --- configuration ------------------------------------------------------ */

void handleConfigGet()
{
    if (!authorized()) {
        return;
    }
    DynamicJsonDocument doc(vdm::kConfigJsonWriteCapacity);
    if (!docAllocated(doc, vdm::kConfigJsonWriteCapacity)) {
        return;
    }
    vdm::configToJson(config(), doc.to<JsonObject>(), false);
    char mqtt_base[96];
    mqttBaseTopic(mqtt_base, sizeof(mqtt_base));
    doc["mqtt_base"] = mqtt_base;
    if (doc.overflowed()) {
        server.send(500, "application/json", "{\"error\":\"configuration too large\"}");
        return;
    }
    sendJson(doc);
}

bool restartNeeded(const vdm::Config &a, const vdm::Config &b)
{
    const vdm::NetworkConfig &x = a.network, &y = b.network;
    return x.mode != y.mode || x.dhcp != y.dhcp || x.ip != y.ip || x.mask != y.mask ||
           x.gateway != y.gateway || x.dns != y.dns || strcmp(x.ssid, y.ssid) != 0 ||
           strcmp(x.wifi_pwd, y.wifi_pwd) != 0 || strcmp(a.device.name, b.device.name) != 0 ||
           strcmp(a.device.tz, b.device.tz) != 0 || strcmp(a.device.ntp, b.device.ntp) != 0;
}

void replyCommit(const vdm::Config &next)
{
    bool restart = restartNeeded(config(), next);
    if (!settingsCommit(next)) {
        reply(false, "the configuration could not be saved (unchanged); see the free heap "
                     "under System → Diagnostics");
        return;
    }
    StaticJsonDocument<96> doc;
    doc["ok"] = true;
    doc["restart"] = restart;
    String out;
    serializeJson(doc, out);
    server.send(200, "application/json", out);
}

void handleConfigSection()
{
    if (!authorized()) {
        return;
    }
    char err[128];
    {
        /* freed before saving, which needs its own buffers; sized from the
         * request (a section is usually small) */
        const String &body = server.arg("plain");
        size_t want = body.length() * 4u + 1024u;
        want = want < 16384u ? want : 16384u;
        DynamicJsonDocument in(want);
        if (!docAllocated(in, want)) {
            return;
        }
        DeserializationError e = deserializeJson(in, body);
        if (e) {
            reply(false, String("invalid JSON: ") + e.c_str());
            return;
        }
        if (!vdm::configApplySection(config(), server.arg("section").c_str(),
                                     in.as<JsonVariantConst>(), g_next, err, sizeof(err))) {
            reply(false, err);
            return;
        }
    }
    replyCommit(g_next);
}

void handleConfigExport()
{
    if (!authorized()) {
        return;
    }
    std::string text;
    if (!vdm::ConfigStore::toText(config(), true, true, text)) {
        server.send(503, "text/plain", "ESP32 out of memory");
        return;
    }
    char disp[96];
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s-config.json\"", hostname());
    server.sendHeader("Content-Disposition", disp);
    server.send(200, "application/json", text.c_str());
}

void handleConfigImport()
{
    if (!authorized()) {
        return;
    }
    char err[128];
    std::string text(server.arg("plain").c_str());
    if (!vdm::ConfigStore::fromText(text, g_next, err, sizeof(err))) {
        reply(false, err);
        return;
    }
    if (!settingsCommit(g_next)) {
        reply(false, "the configuration could not be saved");
        return;
    }
    espLog(VDM_LOG_INFO, "configuration imported, restarting");
    reply(true);
    g_reboot_at = millis() + 1000;
}

bool argTemp(const char *name, float lo, float hi, float &out, String &err)
{
    if (!server.hasArg(name)) {
        return true;
    }
    float v = server.arg(name).toFloat();
    if (v < lo || v > hi) {
        err = String(name) + " must be " + String(lo, 0) + ".." + String(hi, 0) + " \u00b0C";
        return false;
    }
    out = roundf(v * 10.0f) / 10.0f;
    return true;
}

/* 1-Wire calibration: POST action=start&minutes=N | stop; GET the statistics */
void handleCalibrationPost()
{
    if (!authorized()) {
        return;
    }
    String a = server.arg("action");
    if (a == "start") {
        long min = server.arg("minutes").toInt();
        if (min < 1 || min > 120) {
            reply(false, "minutes 1..120 required");
            return;
        }
        sensorCalibrationStart(static_cast<uint32_t>(min) * 60u);
        reply(true);
    } else if (a == "stop") {
        sensorCalibrationStop();
        reply(true);
    } else {
        reply(false, "action start or stop required");
    }
}

void handleCalibrationGet()
{
    if (!authorized()) {
        return;
    }
    const vdm::SensorCalibration &c = sensorCalibration();
    size_t cap = 512 + vdm::SensorCalibration::kMaxSensors * 192u;
    DynamicJsonDocument doc(cap);
    if (!docAllocated(doc, cap)) {
        return;
    }
    static const char *const kStates[] = {"idle", "running", "done"};
    doc["state"] = kStates[static_cast<uint8_t>(c.state())];
    doc["elapsed_s"] = c.elapsedMs(millis()) / 1000u;
    doc["duration_s"] = c.durationMs() / 1000u;
    doc["cycles"] = c.cycles();
    JsonArray a = doc.createNestedArray("sensors");
    for (uint8_t i = 0; i < c.count(); i++) {
        const vdm::SensorCalibration::Stat &s = c.stat(i);
        JsonObject o = a.createNestedObject();
        o["rom"] = romString(s.rom);
        o["kind"] = s.kind;
        o["samples"] = s.samples;
        if (s.samples) {
            o["mean"] = roundf(s.mean() * 1000.0f) / 1000.0f;
            o["min"] = s.min;
            o["max"] = s.max;
        }
        o["dev_samples"] = s.dev_samples;
        if (s.dev_samples) {
            o["dev"] = roundf(s.deviation() * 1000.0f) / 1000.0f;
        }
    }
    sendJson(doc);
}

/* setpoints, mode and on/off of one zone; all values are checked first */
void handleZone()
{
    if (!authorized()) {
        return;
    }
    int zi = config().zoneIndex(server.arg("id").c_str());
    if (zi < 0) {
        reply(false, "unknown zone");
        return;
    }
    vdm::ZoneConfig z = config().zones[zi];
    String err;
    if (!argTemp("setpoint", 5.0f, 30.0f, z.setpoint, err) ||
        !argTemp("cool_setpoint", 15.0f, 35.0f, z.cool_setpoint, err)) {
        reply(false, err);
        return;
    }
    if (server.hasArg("mode")) {
        String m = server.arg("mode");
        if (m != "control" && m != "manual") {
            reply(false, "mode must be control or manual");
            return;
        }
        z.mode = m == "control" ? vdm::ZoneMode::Control : vdm::ZoneMode::Manual;
    }
    for (const char *k : {"enabled", "heating"}) {
        if (server.hasArg(k)) {
            z.enabled = server.arg(k) == "1" || server.arg(k) == "true";
        }
    }
    settingsEdit().zones[zi] = z;
    settingsChanged();
    reply(true);
}

void handleMaskCommand(CommandType t)
{
    if (!authorized()) {
        return;
    }
    uint16_t mask;
    if (!channelMask(mask)) {
        reply(false, "ch must be 0..11 or all (at least one channel enabled)");
        return;
    }
    reply(command(t, mask), "queue full");
}

void handleSimple(CommandType t)
{
    if (!authorized()) {
        return;
    }
    reply(command(t), "queue full");
}

bool argU16(const char *name, uint16_t &v)
{
    if (!server.hasArg(name)) {
        return false;
    }
    long x = server.arg(name).toInt();
    if (x < 0 || x > 65535) {
        return false;
    }
    v = static_cast<uint16_t>(x);
    return true;
}

bool argU8(const char *name, uint8_t &v)
{
    uint16_t x;
    if (!argU16(name, x) || x > 255) {
        return false;
    }
    v = static_cast<uint8_t>(x);
    return true;
}

void handleSystemConfig()
{
    if (!authorized()) {
        return;
    }
    Command c{};
    c.type = CommandType::SetSystemConfig;
    vdm_system_config_t &s = c.sys;
    uint8_t buf[VDM_SYSTEM_CONFIG_LEN];
    size_t n;
    if (!argU16("link_timeout_s", s.link_timeout_s) || !argU16("failsafe_pos", s.failsafe_pos) ||
        !argU16("startup_pos", s.startup_pos) ||
        !argU16("sensor_interval_s", s.sensor_interval_s) ||
        !argU16("recal_after_moves", s.recal_after_moves) ||
        !argU8("recal_after_days", s.recal_after_days) ||
        !vdm_enc_system_config(&s, buf, sizeof(buf), &n)) {
        reply(false, "missing or out-of-range value (see docs/protocol)");
        return;
    }
    /* the failsafe position follows the fallback position (flow settings) */
    s.failsafe_pos = static_cast<uint16_t>(config().flow.fallback_pct * 10u);
    reply(sendCommand(c), "queue full");
}

void handleMotorParams()
{
    if (!authorized()) {
        return;
    }
    Command c{};
    c.type = CommandType::SetMotorParams;
    vdm_motor_params_t &m = c.motor;
    uint8_t buf[VDM_MOTOR_PARAMS_LEN];
    size_t n;
    /* brake: optional, the default if missing */
    m.brake_mode = vdm_motor_params_default.brake_mode;
    m.brake_ms = vdm_motor_params_default.brake_ms;
    if ((server.hasArg("brake_mode") && !argU8("brake_mode", m.brake_mode)) ||
        (server.hasArg("brake_ms") && !argU8("brake_ms", m.brake_ms)) ||
        !argU8("endstop_factor_open", m.endstop_factor_open) ||
        !argU8("endstop_factor_close", m.endstop_factor_close) ||
        !argU16("endstop_abs_ma", m.endstop_abs_ma) ||
        !argU16("inrush_blank_ms", m.inrush_blank_ms) ||
        !argU16("opencircuit_ma10", m.opencircuit_ma10) ||
        !argU16("opencircuit_ms", m.opencircuit_ms) ||
        !argU16("move_timeout_s", m.move_timeout_s) ||
        !argU16("min_stroke_counts", m.min_stroke_counts) ||
        !argU8("max_calib_retries", m.max_calib_retries) ||
        !vdm_enc_motor_params(&m, buf, sizeof(buf), &n)) {
        reply(false, "missing or out-of-range value (see docs/protocol)");
        return;
    }
    reply(sendCommand(c), "queue full");
}

void handleChannels()
{
    if (!authorized()) {
        return;
    }
    uint16_t mask = 0;
    for (int i = 0; i < server.args(); i++) {
        if (server.argName(i) == "ch") {
            long ch = server.arg(i).toInt();
            if (ch >= 0 && ch < VDM_MAX_CHANNELS) {
                mask |= static_cast<uint16_t>(1u << ch);
            }
        }
    }
    reply(command(CommandType::SetChannels, mask), "queue full");
}

/* --- STM32 image upload ------------------------------------------------ */

void handleStmUploadData()
{
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
        g_upload_ok = false;
        g_upload_size = 0;
        g_upload_error = "";
        if (!authorized()) {
            g_upload_error = "not authorized";
            return;
        }
        if (updateStatus().active) {
            g_upload_error = "an update is already running";
            return;
        }
        g_upload_file = LittleFS.open(kStm32ImagePath, "w");
        if (!g_upload_file) {
            g_upload_error = "cannot store the file";
        }
    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (g_upload_file && g_upload_file.write(up.buf, up.currentSize) != up.currentSize) {
            g_upload_error = "file system full";
            g_upload_file.close();
        }
        g_upload_size += up.currentSize;
    } else if (up.status == UPLOAD_FILE_END) {
        if (g_upload_file) {
            g_upload_file.close();
        }
        if (g_upload_error.length() == 0) {
            File f = LittleFS.open(kStm32ImagePath, "r");
            uint8_t head[8] = {};
            size_t n = f ? f.read(head, sizeof(head)) : 0;
            size_t size = f ? f.size() : 0;
            if (f) {
                f.close();
            }
            g_upload_ok = vdm::Stm32Flasher::plausibleImage(head, n, size);
            if (!g_upload_ok) {
                g_upload_error = "not an STM32 application image";
            }
        }
    } else if (up.status == UPLOAD_FILE_ABORTED) {
        if (g_upload_file) {
            g_upload_file.close();
        }
        g_upload_error = "upload aborted";
    }
}

void handleStmUploadDone()
{
    if (!g_upload_ok) {
        reply(false, g_upload_error.length() ? g_upload_error : String("upload failed"));
        return;
    }
    UpdateStatus s;
    s.active = true;
    strlcpy(s.phase, "queued", sizeof(s.phase));
    setUpdateStatus(s);
    reply(command(CommandType::FlashStm32), "queue full");
}

/* --- ESP32 OTA ------------------------------------------------------ */

void handleEspUploadData()
{
    HTTPUpload &up = server.upload();
    if (up.status == UPLOAD_FILE_START) {
        g_upload_ok = false;
        g_upload_error = "";
        if (!authorized()) {
            g_upload_error = "not authorized";
            return;
        }
        if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) {
            g_upload_error = Update.errorString();
        }
    } else if (up.status == UPLOAD_FILE_WRITE) {
        if (g_upload_error.length() == 0 &&
            Update.write(up.buf, up.currentSize) != up.currentSize) {
            g_upload_error = Update.errorString();
        }
    } else if (up.status == UPLOAD_FILE_END) {
        if (g_upload_error.length() == 0) {
            g_upload_ok = Update.end(true);
            if (!g_upload_ok) {
                g_upload_error = Update.errorString();
            }
        } else {
            Update.abort();
        }
    } else if (up.status == UPLOAD_FILE_ABORTED) {
        Update.abort();
        g_upload_error = "upload aborted";
    }
}

void handleEspUploadDone()
{
    reply(g_upload_ok, g_upload_error.length() ? g_upload_error : String("update failed"));
    if (g_upload_ok) {
        otaGuardArm();
        espLog(VDM_LOG_INFO, "ESP32 update written, restarting");
    } else {
        espLog(VDM_LOG_ERROR, "ESP32 update failed: %s", g_upload_error.c_str());
    }
    if (g_upload_ok) {
        g_reboot_at = millis() + 1000;
    }
}

/* debug: any request to the STM32. msg=<id> (decimal or 0x..),
 * payload=<hex> (optional, at most 40 bytes). Waits up to 1.5 s for the
 * answer; the main loop is blocked meanwhile. The answer is processed by
 * the link client like a normal one as well. */
void handleDebugStm32()
{
    if (!authorized()) {
        return;
    }
    char *end = nullptr;
    String ms = server.arg("msg");
    long msg = strtol(ms.c_str(), &end, 0);
    if (ms.length() == 0 || *end != '\0' || msg < 1 || msg >= VDM_EVT_BOOT) {
        reply(false, "msg 1..0x7F required");
        return;
    }
    Command c{};
    c.type = CommandType::RawRequest;
    c.channel = static_cast<uint8_t>(msg);
    String hex = server.arg("payload");
    uint8_t nib = 0;
    bool half = false;
    for (size_t i = 0; i < hex.length(); i++) {
        char ch = hex[i];
        if (ch == ' ' || ch == ':' || ch == '-') {
            continue;
        }
        int v = isdigit(static_cast<unsigned char>(ch)) ? ch - '0'
                : (ch >= 'a' && ch <= 'f')              ? ch - 'a' + 10
                : (ch >= 'A' && ch <= 'F')              ? ch - 'A' + 10
                                                        : -1;
        if (v < 0 || (!half && c.raw_len == sizeof(c.raw))) {
            reply(false, "payload: hex bytes, at most 40");
            return;
        }
        if (half) {
            c.raw[c.raw_len++] = static_cast<uint8_t>(nib << 4 | v);
        } else {
            nib = static_cast<uint8_t>(v);
        }
        half = !half;
    }
    if (half) {
        reply(false, "payload: odd number of hex digits");
        return;
    }
    static uint16_t next_id = 0;
    next_id = static_cast<uint16_t>(next_id + 1u == 0 ? 1u : next_id + 1u);
    c.value = next_id;
    if (!sendCommand(c)) {
        reply(false, "queue full");
        return;
    }
    char err[8];
    uint32_t start = millis();
    bool done = false;
    while (millis() - start < 1500) {
        delay(10);
        readModel(g_model, err, sizeof(err));
        if (g_model.raw.id == next_id) {
            done = true;
            break;
        }
    }
    StaticJsonDocument<1024> doc;
    doc["msg"] = msg;
    if (!done || !g_model.raw.answered) {
        doc["ok"] = false;
        doc["error"] = done ? "no answer after all retries" : "no answer within 1.5 s";
        sendJson(doc);
        return;
    }
    const vdm::RawResponse &rr = g_model.raw;
    static const char *const kStatus[] = {"ok",           "unknown message", "bad length",
                                          "out of range", "invalid channel", "busy",
                                          "wrong state",  "storage error",   "not ready"};
    char buf[2 * VDM_PAYLOAD_MAX + 1];
    for (uint8_t i = 0; i < rr.len; i++) {
        snprintf(buf + 2 * i, 3, "%02x", rr.payload[i]);
    }
    buf[2 * rr.len] = '\0';
    uint8_t st = rr.len > 0 ? rr.payload[0] : 0xFF;
    doc["ok"] = true;
    doc["status"] = st;
    doc["status_name"] = st < sizeof(kStatus) / sizeof(kStatus[0]) ? kStatus[st]
                         : st == VDM_ERR_INTERNAL                  ? "internal error"
                                                                   : "?";
    doc["response"] = buf; /* [status] [detail]? [body]? */
    sendJson(doc);
}

/* no authentication: used by the update self-test (app/ota_guard); also
 * checks that the heap still has a block for the state document */
void handleHealth()
{
    void *p = malloc(16384);
    if (p == nullptr) {
        server.send(503, "text/plain", "low memory");
        return;
    }
    free(p);
    server.send(200, "text/plain", "ok");
}

/* the other OTA slot: after an update it still holds the previous firmware */
const esp_partition_t *otherApp(esp_app_desc_t *desc)
{
    const esp_partition_t *p = esp_ota_get_next_update_partition(nullptr);
    if (p == nullptr || esp_ota_get_partition_description(p, desc) != ESP_OK) {
        return nullptr;
    }
    return p;
}

void handleRollback()
{
    if (!authorized()) {
        return;
    }
    esp_app_desc_t desc;
    const esp_partition_t *p = otherApp(&desc);
    if (p == nullptr) {
        reply(false, "no previous firmware found");
        return;
    }
    if (esp_ota_set_boot_partition(p) != ESP_OK) {
        reply(false, "cannot select the previous firmware");
        return;
    }
    reply(true);
    g_reboot_at = millis() + 500;
}

void handleReboot()
{
    if (!authorized()) {
        return;
    }
    reply(true);
    g_reboot_at = millis() + 500;
}

} // namespace

void webBegin()
{
    server.on("/", HTTP_GET, handleIndex);
    server.on("/api/state", HTTP_GET, handleState);
    server.on("/api/log", HTTP_GET, handleLog);
    server.on("/api/onewire/calibration", HTTP_GET, handleCalibrationGet);
    server.on("/api/onewire/calibration", HTTP_POST, handleCalibrationPost);
    server.on("/api/target", HTTP_POST, handleTarget);
    server.on("/api/valvetest", HTTP_POST, handleValveTest);
    server.on("/api/moves", HTTP_GET, handleMoves);
    server.on("/api/capture", HTTP_POST, handleCapture);
    server.on("/api/capture.csv", HTTP_GET, handleCaptureCsv);
    server.on("/api/calibrate", HTTP_POST, [] { handleMaskCommand(CommandType::Calibrate); });
    server.on("/api/reference", HTTP_POST, [] {
        if (!authorized()) {
            return;
        }
        uint16_t mask;
        String es = server.arg("endstop");
        if (!channelMask(mask) || (es != "open" && es != "close")) {
            reply(false, "ch (0..11 or all) and endstop (open or close) required");
            return;
        }
        uint8_t e = es == "open" ? VDM_REF_OPEN : VDM_REF_CLOSE;
        reply(command(CommandType::Reference, mask, e), "queue full");
    });
    server.on("/api/detect", HTTP_POST, [] { handleMaskCommand(CommandType::Detect); });
    server.on("/api/stop", HTTP_POST, [] { handleMaskCommand(CommandType::Stop); });
    server.on("/api/scan", HTTP_POST, [] { handleSimple(CommandType::SensorScan); });
    server.on("/api/stm32/reset", HTTP_POST, [] { handleSimple(CommandType::ResetStm32); });
    server.on("/api/stm32/hardreset", HTTP_POST, [] { handleSimple(CommandType::HardResetStm32); });
    server.on("/api/link/pause", HTTP_POST, [] {
        if (!authorized()) {
            return;
        }
        long sec = server.arg("seconds").toInt();
        if (!server.hasArg("seconds") || sec < 0 || sec > 3600) {
            reply(false, "seconds 0..3600 required");
            return;
        }
        reply(command(CommandType::PauseLink, static_cast<uint16_t>(sec)), "queue full");
    });
    server.on("/api/config", HTTP_GET, handleConfigGet);
    server.on("/api/config", HTTP_POST, handleConfigSection);
    server.on("/api/config/export", HTTP_GET, handleConfigExport);
    server.on("/api/config/import", HTTP_POST, handleConfigImport);
    server.on("/api/zone", HTTP_POST, handleZone);
    server.on("/api/config/system", HTTP_POST, handleSystemConfig);
    server.on("/api/config/motor", HTTP_POST, handleMotorParams);
    server.on("/api/config/channels", HTTP_POST, handleChannels);
    server.on("/api/stm32/firmware", HTTP_POST, handleStmUploadDone, handleStmUploadData);
    server.on("/api/esp/firmware", HTTP_POST, handleEspUploadDone, handleEspUploadData);
    server.on("/api/reboot", HTTP_POST, handleReboot);
    server.on("/api/esp/rollback", HTTP_POST, handleRollback);
    server.on("/api/health", HTTP_GET, handleHealth);
    server.on("/api/debug/stm32", HTTP_POST, handleDebugStm32);
    server.onNotFound([] { server.send(404, "text/plain", "not found"); });
    server.begin();
}

void webLoop()
{
    server.handleClient();
    if (g_reboot_at != 0 && static_cast<int32_t>(millis() - g_reboot_at) >= 0) {
        ESP.restart();
    }
}

} // namespace app
