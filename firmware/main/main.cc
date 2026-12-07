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
#if CONFIG_CACCAGOTCHI_DEV_TASK_STATS
#include "system_info.h"
#endif
#include "dev/caccagotchi_dev.h"

#define TAG "main"

#if CONFIG_CACCAGOTCHI_DEV_TASK_STATS
// CaccaGotchi dev: per-task CPU usage and free heap, measured in a
// lowest-priority task so the main loop and audio are never blocked.
static void DevTaskStats(void*) {
    for (;;) {
        SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(CONFIG_CACCAGOTCHI_DEV_TASK_STATS_PERIOD_S * 1000));
        SystemInfo::PrintHeapStats();
    }
}
#endif

extern "C" void app_main(void)
{
#if CONFIG_CACCAGOTCHI_DEV_TASK_STATS
    xTaskCreate(DevTaskStats, "dev_stats", 4096, nullptr, 1, nullptr);
#endif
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
    caccagotchi_dev::Start();  // CaccaGotchi: dev console / audio trace (no-op unless enabled)
    app.Run();  // This function runs the main event loop and never returns
}
