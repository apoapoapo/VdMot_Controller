/*
 * Host tests: collecting 1-Wire readings for the sensor calibration.
 */
#include <string.h>
#include <unity.h>

#include "core/sensor_calibration.h"

using vdm::SensorCalibration;

namespace
{

vdm::Model model;

void sensor(uint8_t i, uint8_t id, uint8_t kind, int32_t mdeg, uint16_t age_s = 0,
            uint8_t status = VDM_SSTAT_OK)
{
    vdm_sensor_value_t &s = model.sensors[i];
    memset(s.rom, 0, 8);
    s.rom[0] = 0x28;
    s.rom[7] = id;
    s.kind = kind;
    s.value = mdeg;
    s.age_s = age_s;
    s.status = status;
    if (model.sensor_total <= i) {
        model.sensor_total = static_cast<uint8_t>(i + 1);
    }
}

/* a new measurement cycle of the STM32 at `now` */
void cycle(uint32_t now, int32_t a, int32_t b)
{
    model.sensors[0].value = a;
    model.sensors[0].age_s = 0;
    model.sensors[2].value = b;
    model.sensors[2].age_s = 0;
    model.sensors_ms = now;
}

} // namespace

void setUp()
{
    model = vdm::Model();
}
void tearDown() {}

void test_collects_each_reading_once()
{
    sensor(0, 1, VDM_SENSOR_TEMP_DS18B20, 20000, 40); /* old reading: not counted */
    sensor(1, 2, VDM_SENSOR_VAD_DS2438, 5000);        /* not a temperature */
    sensor(2, 3, VDM_SENSOR_TEMP_DS2438, 21000, 40);
    model.sensors_ms = 100000;

    SensorCalibration cal;
    cal.start(model, 100000, 120000);
    TEST_ASSERT_EQUAL(SensorCalibration::State::Running, cal.state());
    TEST_ASSERT_EQUAL(2, cal.count());
    TEST_ASSERT_EQUAL(0, cal.stat(0).samples);

    /* cycles every 30 s; polled every second */
    int32_t a[] = {20000, 20100, 20200, 20100};
    int32_t b[] = {21000, 21000, 21500, 21500};
    for (int c = 0; c < 4; c++) {
        uint32_t t = 110000 + c * 30000;
        cycle(t, a[c], b[c]);
        for (uint32_t p = t; p < t + 30000 && p < 220000; p += 1000) {
            model.sensors[0].age_s = static_cast<uint16_t>((p - t) / 1000);
            cal.update(model, p);
        }
    }
    TEST_ASSERT_EQUAL(SensorCalibration::State::Running, cal.state());
    cal.update(model, 220000); /* duration over */
    TEST_ASSERT_EQUAL(SensorCalibration::State::Done, cal.state());
    TEST_ASSERT_EQUAL(4, cal.stat(0).samples);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 20.1f, cal.stat(0).mean());
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 20.0f, cal.stat(0).min);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 20.2f, cal.stat(0).max);
    TEST_ASSERT_EQUAL(4, cal.stat(1).samples);
    TEST_ASSERT_FLOAT_WITHIN(0.001f, 21.25f, cal.stat(1).mean());
    TEST_ASSERT_EQUAL_HEX8(3, cal.stat(1).rom[7]);
    TEST_ASSERT_EQUAL(VDM_SENSOR_TEMP_DS2438, cal.stat(1).kind);
    TEST_ASSERT_EQUAL(120000u, cal.elapsedMs(400000));
}

void test_failed_readings_and_stop()
{
    sensor(0, 1, VDM_SENSOR_TEMP_DS18B20, 20000, 0);
    model.sensors_ms = 1000;
    SensorCalibration cal;
    cal.start(model, 1000, 600000);
    TEST_ASSERT_EQUAL(1, cal.stat(0).samples); /* read right at the start */

    model.sensors[0].status = VDM_SSTAT_CRC_ERROR; /* not counted */
    model.sensors_ms = 31000;
    cal.update(model, 31000);
    TEST_ASSERT_EQUAL(1, cal.stat(0).samples);

    cal.stop(40000);
    TEST_ASSERT_EQUAL(SensorCalibration::State::Done, cal.state());
    TEST_ASSERT_EQUAL(39000u, cal.elapsedMs(90000));
    model.sensors[0].status = VDM_SSTAT_OK;
    model.sensors_ms = 61000;
    cal.update(model, 61000); /* stopped: nothing added */
    TEST_ASSERT_EQUAL(1, cal.stat(0).samples);
}

void test_deviation_from_cycle_median_with_drift()
{
    /* three sensors with errors +0.2, 0 and -0.1 K; the water warms up by
     * 1 K during the run; sensor 3 misses every second reading */
    sensor(0, 1, VDM_SENSOR_TEMP_DS18B20, 0, 0xFFFF);
    sensor(1, 2, VDM_SENSOR_TEMP_DS18B20, 0, 0xFFFF);
    sensor(2, 3, VDM_SENSOR_TEMP_DS18B20, 0, 0xFFFF);
    SensorCalibration cal;
    cal.start(model, 1000, 600000);
    const float err[3] = {0.2f, 0.0f, -0.1f};
    for (int c = 0; c < 60; c++) {
        uint32_t t = 5000 + c * 10000;
        float water = 20.0f + c / 60.0f;
        for (int i = 0; i < 3; i++) {
            model.sensors[i].value = static_cast<int32_t>((water + err[i]) * 1000.0f);
            /* sensor 3 keeps its older reading every second cycle */
            model.sensors[i].age_s = (i == 2 && c % 2) ? 10 : 0;
        }
        model.sensors_ms = t;
        cal.update(model, t);
        cal.update(model, t + 1000);
    }
    cal.stop(700000);
    TEST_ASSERT_TRUE(cal.cycles() >= 59);
    TEST_ASSERT_FLOAT_WITHIN(0.002f, 0.2f, cal.stat(0).deviation());
    TEST_ASSERT_FLOAT_WITHIN(0.002f, 0.0f, cal.stat(1).deviation());
    TEST_ASSERT_FLOAT_WITHIN(0.002f, -0.1f, cal.stat(2).deviation());
    TEST_ASSERT_EQUAL(30, cal.stat(2).samples);
}

int main()
{
    UNITY_BEGIN();
    RUN_TEST(test_collects_each_reading_once);
    RUN_TEST(test_failed_readings_and_stop);
    RUN_TEST(test_deviation_from_cycle_median_with_drift);
    return UNITY_END();
}
