/*
 * SensorCalibration - collects the readings of all 1-Wire temperature
 * sensors for a while, e.g. while they lie together in a water bath.
 *
 * Every new reading of a sensor (one per measurement cycle of the STM32)
 * is added once. The statistics are raw values (without offsets); the web
 * page computes the reference (a given temperature or the mean of the
 * selected sensors) and the offsets from them.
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

    enum class State : uint8_t { Idle, Running, Done };

    struct Stat {
        uint8_t rom[8];
        uint8_t kind;
        uint16_t samples;
        float sum;
        float min;
        float max;
        uint32_t last_read_ms; /* ESP time of the last counted reading */

        float mean() const
        {
            return samples ? sum / static_cast<float>(samples) : 0.0f;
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

  private:
    State state_ = State::Idle;
    uint32_t start_ms_ = 0;
    uint32_t end_ms_ = 0;
    uint32_t duration_ms_ = 0;
    uint8_t count_ = 0;
    Stat stat_[kMaxSensors] = {};
};

} // namespace vdm
