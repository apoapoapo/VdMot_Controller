/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "core/sensor_calibration.h"

#include <string.h>

namespace vdm
{

namespace
{

bool isTemperature(uint8_t kind)
{
    return kind == VDM_SENSOR_TEMP_DS18B20 || kind == VDM_SENSOR_TEMP_DS2438;
}

} // namespace

void SensorCalibration::start(const Model &m, uint32_t now_ms, uint32_t duration_ms)
{
    count_ = 0;
    for (uint8_t k = 0; k < m.sensor_total && k < Model::kMaxSensors && count_ < kMaxSensors; k++) {
        const vdm_sensor_value_t &v = m.sensors[k];
        if (!isTemperature(v.kind)) {
            continue;
        }
        Stat &s = stat_[count_++];
        memset(&s, 0, sizeof(s));
        memcpy(s.rom, v.rom, 8);
        s.kind = v.kind;
    }
    start_ms_ = now_ms;
    duration_ms_ = duration_ms;
    end_ms_ = now_ms;
    state_ = State::Running;
    update(m, now_ms);
}

void SensorCalibration::stop(uint32_t now_ms)
{
    if (state_ == State::Running) {
        state_ = State::Done;
        end_ms_ = now_ms;
    }
}

uint32_t SensorCalibration::elapsedMs(uint32_t now_ms) const
{
    if (state_ == State::Idle) {
        return 0;
    }
    return (state_ == State::Running ? now_ms : end_ms_) - start_ms_;
}

void SensorCalibration::update(const Model &m, uint32_t now_ms)
{
    if (state_ != State::Running) {
        return;
    }
    for (uint8_t i = 0; i < count_; i++) {
        Stat &s = stat_[i];
        for (uint8_t k = 0; k < m.sensor_total && k < Model::kMaxSensors; k++) {
            const vdm_sensor_value_t &v = m.sensors[k];
            if (v.kind != s.kind || memcmp(v.rom, s.rom, 8) != 0) {
                continue;
            }
            if (v.status != VDM_SSTAT_OK || v.age_s == 0xFFFF) {
                break;
            }
            /* time of this reading; a reading counts once */
            uint32_t read_ms = m.sensors_ms - static_cast<uint32_t>(v.age_s) * 1000u;
            /* only readings taken after the start */
            if (static_cast<int32_t>(read_ms - start_ms_) < -1000) {
                break;
            }
            if (s.samples > 0 && static_cast<int32_t>(read_ms - s.last_read_ms) < 1500) {
                break;
            }
            float t = static_cast<float>(v.value) / 1000.0f;
            s.min = s.samples ? (t < s.min ? t : s.min) : t;
            s.max = s.samples ? (t > s.max ? t : s.max) : t;
            s.sum += t;
            if (s.samples < 0xFFFF) {
                s.samples++;
            }
            s.last_read_ms = read_ms;
            break;
        }
    }
    if (now_ms - start_ms_ >= duration_ms_) {
        state_ = State::Done;
        end_ms_ = now_ms;
    }
}

} // namespace vdm
