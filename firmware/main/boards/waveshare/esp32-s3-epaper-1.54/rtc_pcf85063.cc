// CaccaGotchi: see rtc_pcf85063.h.
#include "rtc_pcf85063.h"

#include <esp_log.h>
#include <sys/time.h>
#include <ctime>

#define TAG "rtc"

namespace {

constexpr uint16_t kAddress = 0x51;
constexpr int kTimeoutMs = 100;
constexpr uint8_t kRegControl1 = 0x00;
constexpr uint8_t kStop = 0x20, k12Hour = 0x02;  // Control_1
constexpr uint8_t kRegSeconds = 0x04;            // seconds ... years: 7 registers
constexpr uint8_t kOscillatorStopped = 0x80;     // in the seconds: the time is not valid

i2c_master_dev_handle_t g_dev = nullptr;

uint8_t ToBcd(int v) { return (uint8_t)((v / 10) << 4 | v % 10); }
int FromBcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }

esp_err_t Read(uint8_t reg, uint8_t* data, size_t len) {
    return i2c_master_transmit_receive(g_dev, &reg, 1, data, len, kTimeoutMs);
}

}  // namespace

bool RtcLoad(i2c_master_bus_handle_t bus) {
    if (i2c_master_probe(bus, kAddress, kTimeoutMs) != ESP_OK) {
        ESP_LOGW(TAG, "No clock chip");
        return false;
    }
    i2c_device_config_t config = {};
    config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    config.device_address = kAddress;
    config.scl_speed_hz = 400 * 1000;
    if (i2c_master_bus_add_device(bus, &config, &g_dev) != ESP_OK) {
        g_dev = nullptr;
        return false;
    }
    uint8_t r[7];
    if (Read(kRegSeconds, r, sizeof r) != ESP_OK) return false;
    if (r[0] & kOscillatorStopped) {
        ESP_LOGI(TAG, "The clock chip lost its power: waiting for the time from the network");
        return false;
    }
    struct tm t = {};
    t.tm_sec = FromBcd(r[0] & 0x7F);
    t.tm_min = FromBcd(r[1] & 0x7F);
    t.tm_hour = FromBcd(r[2] & 0x3F);
    t.tm_mday = FromBcd(r[3] & 0x3F);
    t.tm_mon = FromBcd(r[5] & 0x1F) - 1;
    t.tm_year = FromBcd(r[6]) + 100;
    if (t.tm_sec > 59 || t.tm_min > 59 || t.tm_hour > 23 || t.tm_mday < 1 || t.tm_mday > 31 || t.tm_mon < 0 ||
        t.tm_mon > 11 || t.tm_year < 124) {
        ESP_LOGW(TAG, "The clock chip was never set");
        return false;
    }
    struct timeval tv = {.tv_sec = mktime(&t), .tv_usec = 0};
    settimeofday(&tv, nullptr);
    ESP_LOGI(TAG, "Clock from the chip: %04d-%02d-%02d %02d:%02d:%02d", t.tm_year + 1900, t.tm_mon + 1, t.tm_mday,
             t.tm_hour, t.tm_min, t.tm_sec);
    return true;
}

void RtcStore() {
    if (g_dev == nullptr) return;
    time_t now = time(nullptr);
    struct tm t;
    localtime_r(&now, &t);
    // Running, 24-hour count.
    uint8_t control = 0;
    esp_err_t err = Read(kRegControl1, &control, 1);
    if (err == ESP_OK && (control & (kStop | k12Hour))) {
        const uint8_t run[] = {kRegControl1, (uint8_t)(control & ~(kStop | k12Hour))};
        err = i2c_master_transmit(g_dev, run, sizeof run, kTimeoutMs);
    }
    if (err == ESP_OK) {
        // Written in one go; this also clears the "oscillator stopped" flag.
        const uint8_t data[] = {kRegSeconds,      ToBcd(t.tm_sec),  ToBcd(t.tm_min),     ToBcd(t.tm_hour),
                                ToBcd(t.tm_mday), (uint8_t)t.tm_wday, ToBcd(t.tm_mon + 1), ToBcd(t.tm_year % 100)};
        err = i2c_master_transmit(g_dev, data, sizeof data, kTimeoutMs);
    }
    if (err == ESP_OK) ESP_LOGI(TAG, "Clock chip set");
    else ESP_LOGW(TAG, "Clock chip not set: %s", esp_err_to_name(err));
}
