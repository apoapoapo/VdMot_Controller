/*
 * SensorCalibration - collects the readings of all 1-Wire temperature
 * sensors for a while, e.g. while they lie together in a water bath.
 *
 * Every new reading of a sensor is counted once (absolute statistics).
 * The STM32 starts the conversion of all sensors at the same time, so the
 * readings of one measurement cycle belong together: per cycle the median
 * of all sensors (each corrected by its deviation so far) is taken and
 * every sensor's deviation from it is averaged. This relative result does
 * not depend on the water temperature drifting during the run, and a
 * single outlier or a missed reading does not shift it.
 *
 * All values are raw (without offsets). The web page computes the offsets:
 * -deviation (relative to the other sensors), or reference - mean when a
 * reference temperature is given.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <stdint.h>

#include "core/model.h"

namespace vdm
{

class SensorCalibration
{
  public:
    static constexpr uint8_t kMaxSensors = 32;
    /* readings closer together than this belong to the same cycle */
    static constexpr uint32_t kCycleGapMs = 2500;

    enum class State : uint8_t { Idle, Running, Done };

    struct Stat {
        uint8_t rom[8];
        uint8_t kind;
        uint16_t samples;
        float sum;
        float min;
        float max;
        uint32_t last_read_ms; /* ESP time of the last counted reading */
        uint16_t dev_samples;  /* cycles with at least one other sensor */
        float dev_sum;         /* sum of (reading - cycle median) */

        float mean() const
        {
            return samples ? sum / static_cast<float>(samples) : 0.0f;
        }
        float deviation() const
        {
            return dev_samples ? dev_sum / static_cast<float>(dev_samples) : 0.0f;
        }
    };

    /* starts with the temperature sensors currently known in the model */
    void start(const Model &m, uint32_t now_ms, uint32_t duration_ms);
    void stop(uint32_t now_ms);
    /* adds new readings; ends the run when the duration is over */
    void update(const Model &m, uint32_t now_ms);

    State state() const
    {
        return state_;
    }
    uint32_t durationMs() const
    {
        return duration_ms_;
    }
    uint32_t elapsedMs(uint32_t now_ms) const;
    uint8_t count() const
    {
        return count_;
    }
    const Stat &stat(uint8_t i) const
    {
        return stat_[i];
    }
    uint16_t cycles() const
    {
        return cycles_;
    }

  private:
    void closeCycle();

    State state_ = State::Idle;
    uint32_t start_ms_ = 0;
    uint32_t end_ms_ = 0;
    uint32_t duration_ms_ = 0;
    uint8_t count_ = 0;
    Stat stat_[kMaxSensors] = {};

    /* readings of the open cycle */
    bool in_cycle_[kMaxSensors] = {};
    float cycle_value_[kMaxSensors] = {};
    uint32_t cycle_ms_ = 0;
    bool cycle_open_ = false;
    uint16_t cycles_ = 0;
};

} // namespace vdm
