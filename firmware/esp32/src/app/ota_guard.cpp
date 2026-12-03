/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
#include "app/ota_guard.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WiFiClient.h>
#include <esp_ota_ops.h>
#include <string.h>

#include "app/network.h"
#include "app/shared.h"

namespace app
{

namespace
{

constexpr const char *kNs = "otaguard";
constexpr uint32_t kSelfTestEveryMs = 20000;

bool g_trial = false;
volatile bool g_healthy = false;
bool g_test_running = false;
uint32_t g_last_test = 0;
char g_prev[17] = ""; /* label of the fallback partition */

void fallBack(const char *why)
{
    const esp_partition_t *p =
        esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, g_prev);
    Preferences prefs;
    prefs.begin(kNs, false);
    prefs.putBool("trial", false);
    if (p == nullptr || esp_ota_set_boot_partition(p) != ESP_OK) {
        prefs.putString("note", String("update on trial failed (") + why +
                                    "), but the previous firmware could not be selected");
        prefs.end();
        return;
    }
    const esp_app_desc_t *d = esp_ota_get_app_description();
    char note[160];
    snprintf(note, sizeof(note), "firmware %s (%s %s) %s: started the previous firmware again",
             d->version, d->date, d->time, why);
    prefs.putString("note", note);
    prefs.end();
    Serial.println(note);
    delay(200);
    ESP.restart();
}

/* GET /api/health from the ESP32 itself: TCP stack, web server and heap */
void selfTest(void *)
{
    WiFiClient c;
    bool ok = false;
    if (c.connect(IPAddress(127, 0, 0, 1), 80, 3000)) {
        c.print("GET /api/health HTTP/1.0\r\nHost: localhost\r\n\r\n");
        uint32_t start = millis();
        char line[32];
        size_t n = 0;
        while (millis() - start < 5000 && n < sizeof(line) - 1) {
            int ch = c.read();
            if (ch < 0) {
                if (!c.connected()) {
                    break;
                }
                delay(10);
                continue;
            }
            if (ch == '\n') {
                break;
            }
            line[n++] = static_cast<char>(ch);
        }
        line[n] = '\0';
        ok = strncmp(line, "HTTP/1.", 7) == 0 && strstr(line, " 200") != nullptr;
        c.stop();
    }
    if (ok) {
        g_healthy = true;
    }
    g_test_running = false;
    vTaskDelete(nullptr);
}

} // namespace

void otaGuardBoot()
{
    Preferences prefs;
    if (!prefs.begin(kNs, false)) {
        return;
    }
    g_trial = prefs.getBool("trial", false);
    if (g_trial) {
        prefs.getString("prev", g_prev, sizeof(g_prev));
        uint8_t boots = static_cast<uint8_t>(prefs.getUChar("boots", 0) + 1u);
        prefs.putUChar("boots", boots);
        prefs.end();
        if (boots > kMaxTrialBoots) {
            fallBack("restarted too often");
        }
        return;
    }
    prefs.end();
}

void otaGuardReport()
{
    Preferences prefs;
    if (!prefs.begin(kNs, false)) {
        return;
    }
    if (prefs.isKey("note")) {
        String note = prefs.getString("note", "");
        prefs.remove("note");
        espLog(VDM_LOG_WARN, "update: %s", note.c_str());
    }
    prefs.end();
    if (g_trial) {
        espLog(VDM_LOG_INFO,
               "update: new firmware on trial, falls back to %s in %lu min "
               "unless the web server works",
               g_prev, static_cast<unsigned long>(kTrialMs / 60000UL));
    }
}

void otaGuardArm()
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == nullptr) {
        return;
    }
    Preferences prefs;
    if (!prefs.begin(kNs, false)) {
        return;
    }
    prefs.putString("prev", running->label);
    prefs.putUChar("boots", 0);
    prefs.putBool("trial", true);
    prefs.end();
}

void otaGuardLoop()
{
    if (!g_trial) {
        return;
    }
    if (g_healthy) {
        g_trial = false;
        Preferences prefs;
        if (prefs.begin(kNs, false)) {
            prefs.putBool("trial", false);
            prefs.putUChar("boots", 0);
            prefs.end();
        }
        espLog(VDM_LOG_INFO, "update: new firmware works (network and web server), kept");
        return;
    }
    uint32_t now = millis();
    if (now >= kTrialMs) {
        fallBack("did not get the web server working");
        return;
    }
    if (!g_test_running && networkUp() &&
        (g_last_test == 0 || now - g_last_test >= kSelfTestEveryMs)) {
        g_last_test = now;
        g_test_running = true;
        if (xTaskCreate(selfTest, "selftest", 4096, nullptr, 1, nullptr) != pdPASS) {
            g_test_running = false;
        }
    }
}

void otaGuardHealthy()
{
    if (g_trial) {
        g_healthy = true;
    }
}

uint32_t otaGuardTrialLeft()
{
    if (!g_trial) {
        return 0;
    }
    uint32_t now = millis();
    return now >= kTrialMs ? 0 : (kTrialMs - now) / 1000u;
}

} // namespace app
