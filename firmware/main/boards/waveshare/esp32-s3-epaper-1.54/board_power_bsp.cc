#include <stdio.h>
#include <driver/gpio.h>
#include <freertos/FreeRTOS.h>
#include "board_power_bsp.h"

BoardPowerBsp::BoardPowerBsp(int epdPowerPin, int audioPowerPin, int vbatPowerPin) : epdPowerPin_(epdPowerPin), audioPowerPin_(audioPowerPin), vbatPowerPin_(vbatPowerPin) {
    gpio_config_t gpio_conf = {};
    gpio_conf.intr_type     = GPIO_INTR_DISABLE;
    gpio_conf.mode          = GPIO_MODE_OUTPUT;
    gpio_conf.pin_bit_mask  = (0x1ULL << epdPowerPin_) | (0x1ULL << audioPowerPin_) | (0x1ULL << vbatPowerPin_);
    gpio_conf.pull_down_en  = GPIO_PULLDOWN_DISABLE;
    gpio_conf.pull_up_en    = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));
    // CaccaGotchi: the status LED (GPIO3, lit when low) stays off to save
    // battery; the e-paper already shows that the board is on.
    gpio_config_t led_conf = {};
    led_conf.intr_type     = GPIO_INTR_DISABLE;
    led_conf.mode          = GPIO_MODE_OUTPUT;
    led_conf.pin_bit_mask  = (0x1ULL << GPIO_NUM_3);
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&led_conf));
    gpio_set_level(GPIO_NUM_3, 1);
    // CaccaGotchi (battery): with light sleep, CONFIG_PM_SLP_DISABLE_GPIO
    // disconnects every GPIO while the chip sleeps (no output, no pull). On
    // battery the board stays powered only while vbatPowerPin holds the power
    // latch on: released, the board switched itself off at the first light
    // sleep (doze, wake word off). Keep these outputs driven while asleep: the
    // power latch, the e-paper and audio power switches, the status LED (off).
    const int keep[] = {vbatPowerPin_, epdPowerPin_, audioPowerPin_, (int)GPIO_NUM_3};
    for (int pin : keep) {
        gpio_sleep_sel_dis((gpio_num_t)pin);
    }
}

BoardPowerBsp::~BoardPowerBsp() {
}

void BoardPowerBsp::PowerEpdOn() {
    gpio_set_level((gpio_num_t) epdPowerPin_, 0);
}

void BoardPowerBsp::PowerEpdOff() {
    gpio_set_level((gpio_num_t) epdPowerPin_, 1);
}

void BoardPowerBsp::PowerAudioOn() {
    gpio_set_level((gpio_num_t) audioPowerPin_, 0);
}

void BoardPowerBsp::PowerAudioOff() {
    gpio_set_level((gpio_num_t) audioPowerPin_, 1);
}

void BoardPowerBsp::VbatPowerOn() {
    gpio_set_level((gpio_num_t) vbatPowerPin_, 1);
}

void BoardPowerBsp::VbatPowerOff() {
    gpio_set_level((gpio_num_t) vbatPowerPin_, 0);
}