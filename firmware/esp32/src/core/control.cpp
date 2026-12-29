/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "core/control.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace vdm
{

namespace
{

float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

bool eligibleMode(uint8_t mode)
{
    switch (mode) {
    case VDM_MODE_IDLE:
    case VDM_MODE_OPENING:
    case VDM_MODE_CLOSING:
    case VDM_MODE_CALIBRATING:
    case VDM_MODE_QUEUED:
        return true;
    default:
        return false;
    }
}

bool isTemperatureKind(uint8_t kind)
{
    return kind == VDM_SENSOR_TEMP_DS18B20 || kind == VDM_SENSOR_TEMP_DS2438;
}

/* a plain number, surrounding white space allowed */
bool parseNumber(const char *s, size_t len, float &out)
{
    char buf[32];
    if (len == 0 || len >= sizeof(buf)) {
        return false;
    }
    memcpy(buf, s, len);
    buf[len] = '\0';
    char *end = nullptr;
    double d = strtod(buf, &end);
    if (end == buf) {
        return false;
    }
    while (*end != '\0' && isspace(static_cast<unsigned char>(*end))) {
        end++;
    }
    if (*end != '\0' || !isfinite(d)) {
        return false;
    }
    out = static_cast<float>(d);
    return true;
}

/* field of a JSON payload, "a.b" for nested objects */
bool parseJsonField(const char *payload, size_t len, const char *field, float &out)
{
    static DynamicJsonDocument doc(2048);
    if (deserializeJson(doc, payload, len)) {
        return false;
    }
    JsonVariantConst v = doc.as<JsonVariantConst>();
    char key[32];
    const char *p = field;
    while (*p != '\0') {
        const char *dot = strchr(p, '.');
        size_t n = dot ? static_cast<size_t>(dot - p) : strlen(p);
        if (n == 0 || n >= sizeof(key)) {
            return false;
        }
        memcpy(key, p, n);
        key[n] = '\0';
        v = v[key];
        p += n + (dot ? 1 : 0);
    }
    if (v.is<float>() || v.is<long>()) {
        out = v.as<float>();
        return isfinite(out);
    }
    const char *s = v.as<const char *>();
    return s != nullptr && parseNumber(s, strlen(s), out);
}

} // namespace

const char *sourceStateName(SourceState s)
{
    switch (s) {
    case SourceState::Pending:
        return "pending";
    case SourceState::Ok:
        return "ok";
    case SourceState::Stale:
        return "stale";
    case SourceState::Missing:
        return "missing";
    }
    return "?";
}

const char *zoneActionName(ZoneAction a)
{
    switch (a) {
    case ZoneAction::Off:
        return "off";
    case ZoneAction::Idle:
        return "idle";
    case ZoneAction::Heating:
        return "heating";
    case ZoneAction::Manual:
        return "manual";
    case ZoneAction::Fallback:
        return "fallback";
    case ZoneAction::Hold:
        return "hold";
    case ZoneAction::Cooling:
        return "cooling";
    case ZoneAction::Paused:
        return "paused";
    }
    return "?";
}

const char *mediumName(Medium m)
{
    switch (m) {
    case Medium::Heat:
        return "heat";
    case Medium::Cool:
        return "cool";
    case Medium::None:
        return "none";
    }
    return "?";
}

/* ---------------------------------------------------------------------- */
/* PI controller                                                           */
/* ---------------------------------------------------------------------- */

void PiController::start(float error, float position)
{
    float p = kp() * error;
    integral_ = clampf(position - p, 0.0f, 100.0f);
    output_ = clampf(p + integral_, 0.0f, 100.0f);
    active_ = true;
}

void PiController::step(float error, float dt_s)
{
    float p = kp() * error;
    if (p_.ti_s > 0) {
        float i_new = integral_ + p * dt_s / static_cast<float>(p_.ti_s);
        float u = p + i_new;
        /* conditional integration: not while the output is saturated in
         * the direction of the error */
        bool saturated = (u > 100.0f && error > 0.0f) || (u < 0.0f && error < 0.0f);
        if (!saturated) {
            integral_ = clampf(i_new, 0.0f, 100.0f);
        }
    }
    output_ = clampf(p + integral_, 0.0f, 100.0f);
}

void PiController::restore(float integral, float output)
{
    integral_ = clampf(integral, 0.0f, 100.0f);
    output_ = clampf(output, 0.0f, 100.0f);
    active_ = true;
}

/* ---------------------------------------------------------------------- */
/* Engine                                                                  */
/* ---------------------------------------------------------------------- */

ControlEngine::ControlEngine() = default;

void ControlEngine::configure(const Config &cfg, uint32_t now_ms)
{
    if (!started_) {
        started_ = true;
        start_ms_ = now_ms;
    }
    cfg_ = &cfg;

    /* keep runtime state by id */
    static SourceRt old_src[kMaxSources];
    static ZoneRt old_zone[kMaxZones];
    for (uint8_t i = 0; i < kMaxSources; i++) {
        old_src[i] = src_[i];
    }
    for (uint8_t i = 0; i < kMaxZones; i++) {
        old_zone[i] = zone_[i];
    }

    for (uint8_t i = 0; i < kMaxSources; i++) {
        src_[i] = SourceRt();
        if (i >= cfg.source_count) {
            continue;
        }
        const SourceConfig &sc = cfg.sources[i];
        for (const SourceRt &o : old_src) {
            if (o.id[0] != '\0' && strcmp(o.id, sc.id) == 0) {
                src_[i] = o;
                break;
            }
        }
        strncpy(src_[i].id, sc.id, kIdSize - 1);
        if (sc.type == SourceType::OneWire) {
            uint8_t rom[8];
            if (parseRom(sc.rom, rom)) {
                if (memcmp(rom, src_[i].rom, 8) != 0) {
                    src_[i].has_value = false; /* another sensor */
                }
                memcpy(src_[i].rom, rom, 8);
            }
        }
    }

    for (uint8_t i = 0; i < kMaxZones; i++) {
        zone_[i] = ZoneRt();
        if (i >= cfg.zone_count) {
            continue;
        }
        const ZoneConfig &zc = cfg.zones[i];
        bool found = false;
        for (const ZoneRt &o : old_zone) {
            if (o.id[0] != '\0' && strcmp(o.id, zc.id) == 0) {
                zone_[i] = o;
                found = true;
                break;
            }
        }
        if (!found) {
            zone_[i].last_mode = zc.mode;
        }
        strncpy(zone_[i].id, zc.id, kIdSize - 1);
        zone_[i].pi.configure(piParams(zc));
    }
}

void ControlEngine::updateFromModel(const Model &m, uint32_t now_ms)
{
    (void)now_ms;
    model_valid_ = m.valves_valid;
    for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
        stm_mode_[ch] = m.valves[ch].mode;
        uint16_t t = m.valves[ch].target;
        /* the STM32 knows the stroke, the engine the position */
        stm_target_[ch] = cfg_ != nullptr && t <= 1000 ? valvePosition(cfg_->valves[ch], t) : t;
    }
    if (cfg_ == nullptr) {
        return;
    }
    for (uint8_t i = 0; i < cfg_->source_count; i++) {
        if (cfg_->sources[i].type != SourceType::OneWire) {
            continue;
        }
        SourceRt &s = src_[i];
        for (uint8_t k = 0; k < m.sensor_total && k < Model::kMaxSensors; k++) {
            const vdm_sensor_value_t &v = m.sensors[k];
            if (!isTemperatureKind(v.kind) || memcmp(v.rom, s.rom, 8) != 0 || v.age_s == 0xFFFF) {
                continue;
            }
            /* time of the last successful read, as seen at the fetch */
            uint32_t at = m.sensors_ms - static_cast<uint32_t>(v.age_s) * 1000u;
            if (!s.has_value || static_cast<int32_t>(at - s.value_ms) > 0) {
                s.value_ms = at;
            }
            s.raw = static_cast<float>(v.value) / 1000.0f;
            s.has_value = true;
            break;
        }
    }
}

bool ControlEngine::onMqtt(const char *topic, const char *payload, size_t len, uint32_t now_ms)
{
    if (cfg_ == nullptr) {
        return false;
    }
    bool matched = false;
    for (uint8_t i = 0; i < cfg_->source_count; i++) {
        const SourceConfig &sc = cfg_->sources[i];
        char def[sizeof(mqtt_base_) + 32];
        if (sc.type != SourceType::Mqtt) {
            continue;
        }
        if (strcmp(mqttTopic(i, def, sizeof(def)), topic) != 0) {
            continue;
        }
        matched = true;
        float v;
        bool ok = sc.field[0] == '\0' ? parseNumber(payload, len, v)
                                      : parseJsonField(payload, len, sc.field, v);
        if (ok && v > -55.0f && v < 125.0f) {
            src_[i].raw = v;
            src_[i].has_value = true;
            src_[i].value_ms = now_ms;
        }
    }
    return matched;
}

ControlEngine::Result ControlEngine::setManualTarget(uint8_t ch, uint16_t permille)
{
    if (ch >= VDM_MAX_CHANNELS || permille > 1000) {
        return Result::BadChannel;
    }
    if (cfg_ != nullptr) {
        int zi = cfg_->zoneIndex(cfg_->valves[ch].zone);
        if (zi >= 0 && cfg_->zones[zi].mode == ZoneMode::Control) {
            return Result::Controlled;
        }
    }
    manual_[ch] = permille;
    manual_set_[ch] = true;
    return Result::Ok;
}

ControlEngine::Result ControlEngine::testStart(uint8_t ch)
{
    if (ch >= VDM_MAX_CHANNELS) {
        return Result::BadChannel;
    }
    test_ch_ = ch;
    test_has_target_ = false;
    return Result::Ok;
}

void ControlEngine::testEnd()
{
    test_ch_ = -1;
    test_has_target_ = false;
}

void ControlEngine::setTestTarget(uint16_t permille)
{
    test_target_ = permille > 1000 ? 1000 : permille;
    test_has_target_ = true;
}

void ControlEngine::clearTestTarget()
{
    test_has_target_ = false;
}

void ControlEngine::setMqttBase(const char *base)
{
    strncpy(mqtt_base_, base, sizeof(mqtt_base_) - 1);
    mqtt_base_[sizeof(mqtt_base_) - 1] = '\0';
}

const char *ControlEngine::mqttTopic(uint8_t i, char *buf, size_t len) const
{
    const SourceConfig &sc = cfg_->sources[i];
    if (sc.topic[0] != '\0') {
        return sc.topic;
    }
    snprintf(buf, len, "%s/source/%s/set", mqtt_base_, sc.id);
    return buf;
}

void ControlEngine::controlSourcesText(uint8_t zi, char *buf, size_t len) const
{
    size_t n = 0;
    buf[0] = '\0';
    if (cfg_ == nullptr || zi >= cfg_->zone_count || len == 0) {
        return;
    }
    for (const auto &id : cfg_->zones[zi].control_sources) {
        int si = cfg_->sourceIndex(id);
        if (si < 0) {
            continue;
        }
        const SourceConfig &s = cfg_->sources[si];
        const SourceStatus &st = src_[si].status;
        const char *type = s.type == SourceType::Mqtt ? "MQTT" : "1-Wire";
        int w = st.state == SourceState::Ok
                    ? snprintf(buf + n, len - n, "%s%s (%s)", n ? ", " : "", s.name, type)
                    : snprintf(buf + n, len - n, "%s%s (%s, %s)", n ? ", " : "", s.name, type,
                               sourceStateName(st.state));
        if (w < 0 || static_cast<size_t>(w) >= len - n) {
            break;
        }
        n += static_cast<size_t>(w);
    }
}

const SourceStatus *ControlEngine::sourceById(const char *id) const
{
    if (cfg_ == nullptr) {
        return nullptr;
    }
    int i = cfg_->sourceIndex(id);
    return i < 0 ? nullptr : &src_[i].status;
}

uint32_t ControlEngine::pendingMs(const SourceConfig &s)
{
    uint32_t ms = s.max_age_s == 0 || s.max_age_s > kPendingMaxMs / 1000u ? kPendingMaxMs
                                                                          : s.max_age_s * 1000u;
    return ms < kStartupGraceMs ? kStartupGraceMs : ms;
}

void ControlEngine::evalSource(uint8_t i, uint32_t now_ms)
{
    const SourceConfig &sc = cfg_->sources[i];
    SourceRt &s = src_[i];
    SourceStatus &st = s.status;
    st.has_value = s.has_value;
    if (!s.has_value) {
        st.state = now_ms - start_ms_ < pendingMs(sc) ? SourceState::Pending : SourceState::Missing;
        st.age_s = 0;
        return;
    }
    int32_t age_ms = static_cast<int32_t>(now_ms - s.value_ms);
    st.age_s = age_ms > 0 ? static_cast<uint32_t>(age_ms) / 1000u : 0;
    st.value = s.raw + sc.offset;
    st.state =
        (sc.max_age_s != 0 && st.age_s > sc.max_age_s) ? SourceState::Stale : SourceState::Ok;
}

bool ControlEngine::zonePosition(uint8_t zi, float &pct) const
{
    float sum = 0.0f;
    int n = 0;
    for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
        const ValveConfig &v = cfg_->valves[ch];
        if (strcmp(v.zone, cfg_->zones[zi].id) != 0) {
            continue;
        }
        uint16_t t;
        if (valve_[ch].has_target) {
            t = valve_[ch].effective;
        } else if (model_valid_ && stm_target_[ch] <= 1000) {
            t = stm_target_[ch];
        } else {
            return false;
        }
        sum += static_cast<float>(t) / 10.0f * 100.0f / static_cast<float>(v.factor_pct);
        n++;
    }
    pct = n > 0 ? clampf(sum / static_cast<float>(n), 0.0f, 100.0f) : 0.0f;
    return true;
}

void ControlEngine::evalZone(uint8_t i, uint32_t now_ms)
{
    const ZoneConfig &zc = cfg_->zones[i];
    ZoneRt &z = zone_[i];
    ZoneStatus &st = z.status;

    /* mean of the valid control sources; if none is valid, the state of the
     * best one (pending before stale before missing) */
    float sum_ok = 0.0f, sum_any = 0.0f;
    int n_ok = 0, n_any = 0;
    bool pending = false, stale = false;
    for (const auto &id : zc.control_sources) {
        const SourceStatus *src = id[0] != '\0' ? sourceById(id) : nullptr;
        if (src == nullptr) {
            continue;
        }
        if (src->state == SourceState::Ok) {
            sum_ok += src->value;
            n_ok++;
        }
        if (src->has_value) {
            sum_any += src->value;
            n_any++;
        }
        pending = pending || src->state == SourceState::Pending;
        stale = stale || src->state == SourceState::Stale;
    }
    st.source = n_ok > 0  ? SourceState::Ok
                : pending ? SourceState::Pending
                : stale   ? SourceState::Stale
                          : SourceState::Missing;
    st.has_temperature = n_any > 0;
    st.has_control_source = false;
    for (const auto &id : zc.control_sources) {
        st.has_control_source = st.has_control_source || id[0] != '\0';
    }
    {
        /* supply temperature, shown in every state */
        const char *sid = zc.supply_source[0] != '\0' ? zc.supply_source : cfg_->hvac.supply_source;
        const SourceStatus *sup = sid[0] != '\0' ? sourceById(sid) : nullptr;
        st.has_supply = sup != nullptr && sup->has_value;
        st.supply = st.has_supply ? sup->value : 0.0f;
    }
    st.temperature = n_ok > 0    ? sum_ok / static_cast<float>(n_ok)
                     : n_any > 0 ? sum_any / static_cast<float>(n_any)
                                 : 0.0f;
    z.last_mode = zc.mode;

    if (zc.mode == ZoneMode::Manual) {
        z.pi.stopController();
        z.has_output = false;
        st.has_output = false;
        st.action = ZoneAction::Manual;
        return;
    }
    if (!zc.enabled) {
        z.pi.stopController();
        z.has_output = true;
        z.applied = 0.0f;
        st.has_output = true;
        st.output = 0.0f;
        st.action = ZoneAction::Off;
        return;
    }

    switch (st.source) {
    case SourceState::Ok: {
        Medium med = evalMedium(i, now_ms);
        st.medium = med;
        if (med == Medium::None) {
            /* the water delivers nothing: the controller is frozen and the
             * valves keep their position */
            z.sample_ms = now_ms;
            st.action = ZoneAction::Paused;
            st.has_output = z.has_output;
            st.output = z.applied;
            return;
        }
        if (z.pi.active() && z.pi_medium != med) {
            z.pi.stopController(); /* heating <-> cooling: restart bumpless */
        }
        z.pi_medium = med;
        float e =
            med == Medium::Heat ? zc.setpoint - st.temperature : st.temperature - zc.cool_setpoint;
        PiParams p = z.pi.params();
        if (!z.pi.active()) {
            float pos;
            if (!zonePosition(i, pos)) {
                break; /* valve positions not known yet: hold */
            }
            z.pi.start(e, pos);
            z.sample_ms = now_ms;
        } else if (now_ms - z.sample_ms >= p.sample_s * 1000u) {
            uint32_t dt = now_ms - z.sample_ms;
            if (dt > 2u * p.sample_s * 1000u) {
                dt = 2u * p.sample_s * 1000u; /* after a pause */
            }
            z.pi.step(e, static_cast<float>(dt) / 1000.0f);
            z.sample_ms = now_ms;
        }
        float u = z.pi.output();
        bool to_limit = (u <= 0.0f && z.applied > 0.0f) || (u >= 100.0f && z.applied < 100.0f);
        if (!z.has_output || fabsf(u - z.applied) >= kOutputDeadband || to_limit) {
            z.applied = u;
        }
        z.has_output = true;
        st.has_output = true;
        st.output = z.applied;
        st.action = z.applied < kHeatingThreshold ? ZoneAction::Idle
                    : med == Medium::Heat         ? ZoneAction::Heating
                                                  : ZoneAction::Cooling;
        return;
    }
    case SourceState::Pending:
        if (z.pi.active()) {
            /* restored after a restart: keep the output, but no values yet,
             * so neither heating nor cooling is claimed */
            z.has_output = true;
            st.has_output = true;
            st.output = z.applied;
            st.medium = z.pi_medium;
            st.action = ZoneAction::Hold;
            return;
        }
        break;
    case SourceState::Stale:
    case SourceState::Missing: {
        /* the controller keeps its state and continues when values return */
        int fb = zc.fallback_pct >= 0 ? zc.fallback_pct : cfg_->flow.fallback_pct;
        z.has_output = true;
        z.applied = static_cast<float>(fb);
        st.has_output = true;
        st.output = z.applied;
        st.action = ZoneAction::Fallback;
        return;
    }
    }
    z.has_output = false;
    st.has_output = false;
    st.action = ZoneAction::Hold;
}

Medium ControlEngine::evalMedium(uint8_t i, uint32_t now_ms)
{
    const ZoneConfig &zc = cfg_->zones[i];
    const HvacConfig &h = cfg_->hvac;
    ZoneRt &z = zone_[i];
    ZoneStatus &st = z.status;

    const char *sid = zc.supply_source[0] != '\0' ? zc.supply_source : h.supply_source;
    const SourceStatus *sup = sid[0] != '\0' ? sourceById(sid) : nullptr;
    st.has_supply = sup != nullptr && sup->has_value;
    st.supply = st.has_supply ? sup->value : 0.0f;

    if (sup == nullptr || sup->state != SourceState::Ok) {
        /* no supply information: forced mode, else the last known medium
         * (heating at the start); never paused */
        Medium m = h.mode == HvacMode::Cool   ? Medium::Cool
                   : h.mode == HvacMode::Heat ? Medium::Heat
                                              : z.delivered;
        z.medium = z.candidate = m;
        z.medium_init = false; /* decide at once when the supply returns */
        return m;
    }

    /* with hysteresis: a medium is kept down to half the margin */
    float d = sup->value - st.temperature;
    float m = h.supply_margin_k, keep = m / 2.0f;
    Medium cand;
    if (z.medium_init && z.medium == Medium::Heat && d > keep) {
        cand = Medium::Heat;
    } else if (z.medium_init && z.medium == Medium::Cool && d < -keep) {
        cand = Medium::Cool;
    } else {
        cand = d >= m ? Medium::Heat : (d <= -m ? Medium::Cool : Medium::None);
    }
    if ((h.mode == HvacMode::Heat && cand == Medium::Cool) ||
        (h.mode == HvacMode::Cool && cand == Medium::Heat)) {
        cand = Medium::None; /* forced mode: the other medium pauses */
    }

    if (!z.medium_init) {
        z.medium_init = true;
        z.medium = z.candidate = cand;
    } else if (cand == z.medium) {
        z.candidate = cand;
    } else if (cand != z.candidate) {
        z.candidate = cand;
        z.candidate_ms = now_ms;
    } else if (now_ms - z.candidate_ms >= kMediumDwellMs) {
        z.medium = cand;
    }
    if (z.medium != Medium::None) {
        z.delivered = z.medium;
    }
    return z.medium;
}

void ControlEngine::evalValves()
{
    for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
        const ValveConfig &v = cfg_->valves[ch];
        ValveStatus &s = valve_[ch];
        int zi = cfg_->zoneIndex(v.zone);
        bool controlled = zi >= 0 && cfg_->zones[zi].mode == ZoneMode::Control;
        bool stm_known = model_valid_ && stm_target_[ch] <= 1000;

        /* leaving control: the valve stays where it is */
        if (was_controlled_[ch] && !controlled && s.has_target) {
            manual_[ch] = s.effective;
            manual_set_[ch] = true;
        }
        was_controlled_[ch] = controlled;
        s.controlled = controlled;

        bool has = false;
        int32_t req = 0;
        if (controlled) {
            const ZoneStatus &z = zone_[zi].status;
            if (z.has_output) {
                float pos = z.action == ZoneAction::Fallback
                                ? z.output
                                : z.output * static_cast<float>(v.factor_pct) / 100.0f;
                req = static_cast<int32_t>(lroundf(pos * 10.0f));
                has = true;
            } else if (stm_known) {
                req = stm_target_[ch];
                has = true;
            }
        } else {
            if (!manual_set_[ch] && stm_known) {
                manual_[ch] = stm_target_[ch];
                manual_set_[ch] = true;
            }
            if (manual_set_[ch]) {
                req = manual_[ch];
                has = true;
            }
        }
        if (model_valid_ && stm_mode_[ch] == VDM_MODE_DISABLED) {
            has = false; /* the STM32 rejects targets for disabled channels */
        }
        s.test = ch == test_ch_;
        if (s.test) {
            /* by hand: no limits, not raised by the flow guard */
            s.has_target = test_has_target_;
            s.stroke = test_has_target_ ? test_target_ : 0;
            s.requested = s.effective = valvePosition(v, s.stroke);
            s.eligible = false;
            continue;
        }
        req = req < 0 ? 0 : (req > 1000 ? 1000 : req);
        int32_t lo = v.min_pct * 10, hi = v.max_pct * 10;
        s.has_target = has;
        s.requested = static_cast<uint16_t>(req);
        s.effective = has ? static_cast<uint16_t>(req < lo ? lo : (req > hi ? hi : req)) : 0;
        s.eligible = has && (!model_valid_ || eligibleMode(stm_mode_[ch]));
    }
}

uint16_t ControlEngine::fill(uint16_t deficit, bool priority)
{
    while (deficit > 0) {
        uint16_t n = 0;
        for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
            const ValveStatus &s = valve_[ch];
            if (s.eligible && cfg_->valves[ch].flow_priority == priority &&
                s.effective < cfg_->valves[ch].max_pct * 10) {
                n++;
            }
        }
        if (n == 0) {
            break;
        }
        uint16_t share = deficit / n > 0 ? static_cast<uint16_t>(deficit / n) : 1;
        for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS && deficit > 0; ch++) {
            ValveStatus &s = valve_[ch];
            uint16_t hi = static_cast<uint16_t>(cfg_->valves[ch].max_pct * 10);
            if (!s.eligible || cfg_->valves[ch].flow_priority != priority || s.effective >= hi) {
                continue;
            }
            uint16_t give = share;
            if (give > hi - s.effective) {
                give = static_cast<uint16_t>(hi - s.effective);
            }
            if (give > deficit) {
                give = deficit;
            }
            s.effective = static_cast<uint16_t>(s.effective + give);
            deficit = static_cast<uint16_t>(deficit - give);
        }
    }
    return deficit;
}

void ControlEngine::flowGuard()
{
    flow_ = FlowStatus();
    uint32_t total = 0;
    for (const ValveStatus &s : valve_) {
        if (s.eligible) {
            total += s.effective;
        }
    }
    uint32_t need = static_cast<uint32_t>(cfg_->flow.min_total_pct) * 10u;
    if (need > 0 && total < need) {
        uint16_t deficit = static_cast<uint16_t>(need - total);
        uint16_t left = fill(deficit, true);
        left = fill(left, false);
        flow_.added = static_cast<uint16_t>(deficit - left);
        flow_.active = flow_.added > 0;
        flow_.insufficient = left > 0;
        total += flow_.added;
    }
    flow_.total = static_cast<uint16_t>(total);
}

void ControlEngine::tick(uint32_t now_ms)
{
    if (cfg_ == nullptr) {
        return;
    }
    for (uint8_t i = 0; i < cfg_->source_count; i++) {
        evalSource(i, now_ms);
    }
    for (uint8_t i = 0; i < cfg_->zone_count; i++) {
        evalZone(i, now_ms);
    }
    evalValves();
    flowGuard();
    for (uint8_t ch = 0; ch < VDM_MAX_CHANNELS; ch++) {
        ValveStatus &v = valve_[ch];
        if (!v.test) {
            v.stroke = v.has_target ? valveStroke(cfg_->valves[ch], v.effective) : 0;
        }
    }
}

uint8_t ControlEngine::snapshot(PiSnapshot *out, uint8_t max) const
{
    uint8_t n = 0;
    if (cfg_ == nullptr) {
        return 0;
    }
    for (uint8_t i = 0; i < cfg_->zone_count && n < max; i++) {
        const ZoneRt &z = zone_[i];
        if (!z.pi.active()) {
            continue;
        }
        PiSnapshot &s = out[n++];
        memset(&s, 0, sizeof(s));
        strncpy(s.zone_id, z.id, kIdSize - 1);
        s.integral = z.pi.integral();
        s.output = z.applied;
        s.medium = static_cast<uint8_t>(z.pi_medium);
    }
    return n;
}

void ControlEngine::restore(const PiSnapshot *in, uint8_t count)
{
    if (cfg_ == nullptr) {
        return;
    }
    for (uint8_t k = 0; k < count; k++) {
        int i = cfg_->zoneIndex(in[k].zone_id);
        if (i < 0 || cfg_->zones[i].mode != ZoneMode::Control || !cfg_->zones[i].enabled) {
            continue;
        }
        ZoneRt &z = zone_[i];
        z.pi.restore(in[k].integral, in[k].output);
        z.pi_medium =
            in[k].medium == static_cast<uint8_t>(Medium::Cool) ? Medium::Cool : Medium::Heat;
        z.delivered = z.pi_medium;
        z.applied = z.pi.output();
        z.has_output = true;
        z.sample_ms = start_ms_;
    }
}

} // namespace vdm
