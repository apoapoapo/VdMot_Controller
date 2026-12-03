/*
 * OtaGuard - automatic return to the previous ESP32 firmware if an update
 * installed through the web interface does not work.
 *
 * After a web update the new firmware runs "on trial". It counts as good
 * once the network is up and the web server answers a request from the
 * ESP32 itself (/api/health, which also needs a 16 KB block of free heap).
 * If that does not happen within kTrialMs after the start, or the new
 * firmware restarts more than kMaxTrialBoots times without getting there,
 * the previous firmware is started again. A firmware flashed over the
 * serial port is never on trial.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include <stdint.h>

namespace app
{

constexpr uint32_t kTrialMs = 10UL * 60UL * 1000UL;
constexpr uint8_t kMaxTrialBoots = 3;

/* first thing in setup(): counts the boots of a firmware on trial and
 * returns to the previous one after too many */
void otaGuardBoot();
/* after the log is available: reports a fallback that happened */
void otaGuardReport();
/* a web update was written: the running firmware is the fallback */
void otaGuardArm();
/* main loop: starts the self-test, falls back after kTrialMs */
void otaGuardLoop();
/* a real client was served (e.g. /api/state): the firmware works */
void otaGuardHealthy();
/* the firmware runs on trial; seconds left, 0 if not */
uint32_t otaGuardTrialLeft();

} // namespace app
