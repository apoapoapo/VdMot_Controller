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
    memset(in_cycle_, 0, sizeof(in_cycle_));
    cycle_open_ = false;
    cycles_ = 0;
    start_ms_ = now_ms;
    duration_ms_ = duration_ms;
    end_ms_ = now_ms;
    state_ = State::Running;
    update(m, now_ms);
}

void SensorCalibration::stop(uint32_t now_ms)
{
    if (state_ == State::Running) {
        closeCycle();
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

/* median of the open cycle and every sensor's deviation from it */
void SensorCalibration::closeCycle()
{
    if (!cycle_open_) {
        return;
    }
    cycle_open_ = false;
    /* the median of the readings corrected by each sensor's deviation so
     * far: it stays an estimate of the water temperature even if a sensor
     * misses a cycle */
    float v[kMaxSensors];
    uint8_t n = 0;
    for (uint8_t i = 0; i < count_; i++) {
        if (in_cycle_[i]) {
            v[n++] = cycle_value_[i] - stat_[i].deviation();
        }
    }
    if (n >= 2) {
        /* insertion sort: at most kMaxSensors values */
        for (uint8_t i = 1; i < n; i++) {
            float x = v[i];
            int j = i - 1;
            while (j >= 0 && v[j] > x) {
                v[j + 1] = v[j];
                j--;
            }
            v[j + 1] = x;
        }
        float median = n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2.0f;
        for (uint8_t i = 0; i < count_; i++) {
            if (in_cycle_[i]) {
                stat_[i].dev_sum += cycle_value_[i] - median;
                stat_[i].dev_samples++;
            }
        }
        cycles_++;
    }
    memset(in_cycle_, 0, sizeof(in_cycle_));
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

            /* cycles: a reading far from the open cycle starts a new one */
            if (cycle_open_) {
                int32_t d = static_cast<int32_t>(read_ms - cycle_ms_);
                if (d > static_cast<int32_t>(kCycleGapMs) ||
                    d < -static_cast<int32_t>(kCycleGapMs) || in_cycle_[i]) {
                    closeCycle();
                }
            }
            if (!cycle_open_) {
                cycle_open_ = true;
                cycle_ms_ = read_ms;
            }
            in_cycle_[i] = true;
            cycle_value_[i] = t;
            break;
        }
    }
    if (now_ms - start_ms_ >= duration_ms_) {
        closeCycle();
        state_ = State::Done;
        end_ms_ = now_ms;
    }
}

} // namespace vdm
