/*
 * Control - runs the ControlEngine in the main loop task: feeds it with the
 * link model, sends the effective valve targets to the link task, keeps
 * the STM32 failsafe position in line with the fallback position and keeps
 * the controller state in RTC RAM over a restart.
 *
 * SPDX-License-Identifier: GPL-3.0-only
 */
#pragma once

#include "core/control.h"
#include "core/sensor_calibration.h"

namespace app
{

void controlBegin();
void controlLoop();
/* the configuration changed (called by app/settings) */
void controlReconfigure();

const vdm::ControlEngine &engine();

/* external valve target (web, later MQTT/KNX); evaluated at once */
vdm::ControlEngine::Result controlSetTarget(uint8_t ch, uint16_t permille);

/* a message on a subscribed topic (MQTT temperature sources) */
void controlMqtt(const char *topic, const char *payload, size_t len);

/* evaluates and sends right away instead of waiting for the next tick */
void controlKick();

/* 1-Wire sensor calibration (water bath), fed with the link model */
const vdm::SensorCalibration &sensorCalibration();
void sensorCalibrationStart(uint32_t duration_s);
void sensorCalibrationStop();

/* Valve test (web): one valve moved by hand, outside of the control. It
 * ends with valveTestEnd() or 30 min after the last action. */
vdm::ControlEngine::Result valveTestStart(uint8_t ch);
void valveTestEnd();
/* runs towards open (dir > 0) or closed (dir < 0) until released */
bool valveTestMove(int dir);
/* stops the valve where it is */
bool valveTestRelease();
/* relative to the current target, in 0.1 % */
bool valveTestStep(int delta_permille);
bool valveTestGoto(uint16_t permille);

} // namespace app
