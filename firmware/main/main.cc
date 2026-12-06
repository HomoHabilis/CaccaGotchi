#include <cstdlib>
#include <cstring>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_err.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <driver/gpio.h>
#include <esp_event.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "application.h"

#define TAG "main"

extern "C" void app_main(void)
{
#if CONFIG_CACCAGOTCHI_QEMU
    // Emulator OTA test only: the build with this version is a deliberately
    // broken firmware that crashes before it can mark itself valid, so the
    // bootloader must roll back.
    if (strcmp(esp_app_get_description()->version, CONFIG_CACCAGOTCHI_QEMU_CRASH_VERSION) == 0) {
        ESP_LOGE(TAG, "CACCAGOTCHI_CRASH_TEST: crashing on purpose");
        abort();
    }
#endif

    // Initialize NVS flash for WiFi configuration
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "Erasing NVS flash to fix corruption");
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // Initialize and run the application
    auto& app = Application::GetInstance();
    app.Initialize();
    app.Run();  // This function runs the main event loop and never returns
}
