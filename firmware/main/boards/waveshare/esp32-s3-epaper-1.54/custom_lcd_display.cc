#include <stdio.h>
#include <string.h>
#include <esp_lcd_panel_io.h>
#include <freertos/FreeRTOS.h>
#include <vector>
#include <esp_log.h>
#include "custom_lcd_display.h"
#include "board.h"
#include "config.h"
#include "esp_lvgl_port.h"
#include "settings.h"
#include <esp_timer.h>  // CaccaGotchi: LVGL clock (lv_tick_set_cb)
// CaccaGotchi: development hooks (refresh timing, frame dump over serial)
#if CONFIG_CACCAGOTCHI_DEV_EPD_TIMING || CONFIG_CACCAGOTCHI_DEV_SCREEN_DUMP
#include <esp_timer.h>
#include <mbedtls/base64.h>
#endif

#if CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE || CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
#include "dev/caccagotchi_dev.h"
#endif

#define TAG "CustomLcdDisplay"

#define BYTES_PER_PIXEL (LV_COLOR_FORMAT_GET_SIZE(LV_COLOR_FORMAT_RGB565))
#define BUFF_SIZE (EXAMPLE_LCD_WIDTH * EXAMPLE_LCD_HEIGHT * BYTES_PER_PIXEL)

const uint8_t WF_Full_1IN54[159] =
{											
    0x80,0x48,0x40,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x40,0x48,0x80,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x80,0x48,0x40,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x40,0x48,0x80,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0xA,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x8,0x1,0x0,0x8,0x1,0x0,0x2,				
    0xA,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,				
    0x22,0x22,0x22,0x22,0x22,0x22,0x0,0x0,0x0,			
    0x22,0x17,0x41,0x0,0x32,0x20
};

const uint8_t WF_PARTIAL_1IN54_0[159] =
{
    0x0,0x40,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x80,0x80,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x40,0x40,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x80,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0xF,0x0,0x0,0x0,0x0,0x0,0x0,
    0x1,0x1,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x0,0x0,0x0,0x0,0x0,0x0,0x0,
    0x22,0x22,0x22,0x22,0x22,0x22,0x0,0x0,0x0,
    0x02,0x17,0x41,0xB0,0x32,0x28,
};

void CustomLcdDisplay::lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *color_p) {
    assert(disp != NULL);
    CustomLcdDisplay *driver = (CustomLcdDisplay *) lv_display_get_user_data(disp);
    uint16_t         *buffer = (uint16_t *) color_p;
#if CONFIG_CACCAGOTCHI_DEV_EPD_TIMING || CONFIG_CACCAGOTCHI_DEV_SCREEN_DUMP
    static uint32_t frame_no = 0;
    frame_no++;
    int64_t t0 = esp_timer_get_time();
#endif
    driver->EPD_Clear();
    for (int y = area->y1; y <= area->y2; y++) {
        for (int x = area->x1; x <= area->x2; x++) {
            uint8_t color = (*buffer < 0x7fff) ? DRIVER_COLOR_BLACK : DRIVER_COLOR_WHITE;
            driver->EPD_DrawColorPixel(x, y, color);
            buffer++;
        }
    }
    // CaccaGotchi (battery): LVGL redraws whenever a widget is touched, even
    // with the same pixels (a label set to the same text). The panel keeps
    // its image without power, so a frame identical to the one shown is not
    // sent at all.
    const int len = driver->lcd_spi_data.buffer_len;
    int kind = driver->ScreenKind();
    bool kind_changed = driver->shown_kind_ >= 0 && kind != driver->shown_kind_;
    driver->shown_kind_ = kind;
    bool forced = driver->force_full_;
    driver->force_full_ = false;
    if (!forced && memcmp(driver->buffer, driver->shown_, len) == 0) {
        lv_disp_flush_ready(disp);
        return;
    }
    // CaccaGotchi (ghosting): partial refreshes leave a faint trace of what
    // was there before, and Waveshare warns that only ever doing partial ones
    // can damage the panel for good. A full refresh (the panel flashes black
    // and white for about 2 s) cleans it, only when the screen has to change
    // anyway:
    // - when a menu opens or closes or the game starts or ends (the kind of
    //   screen changes, most of the screen changes at once);
    // - otherwise, the first change at least CONFIG_CACCAGOTCHI_EPD_CLEAN_MINUTES
    //   after the last full refresh (whatever is going on: talking, the idle
    //   animation...);
    // - and, as a safety, every CONFIG_CACCAGOTCHI_EPD_IDLE_CLEAN_HOURS with
    //   no full refresh even if nothing moves (CleanTimerCb, forced).
    bool full = forced || kind_changed;
#if CONFIG_CACCAGOTCHI_EPD_CLEAN_MINUTES > 0
    if (!full) {
        full = esp_timer_get_time() - driver->last_full_us_ >=
               CONFIG_CACCAGOTCHI_EPD_CLEAN_MINUTES * 60LL * 1000000LL;
    }
#endif
#if CONFIG_CACCAGOTCHI_DEV_EPD_TIMING || CONFIG_CACCAGOTCHI_DEV_SCREEN_DUMP
    int64_t t1 = esp_timer_get_time(), t2 = t1;
#endif
    if (full) {
        driver->EPD_FullRefresh();  // wakes the panel too
        driver->partials_ = 0;
        driver->last_full_us_ = esp_timer_get_time();
        if (driver->clean_timer_) lv_timer_reset(driver->clean_timer_);
    } else {
        if (driver->panel_asleep_) driver->EPD_Wake();
#if CONFIG_CACCAGOTCHI_DEV_EPD_TIMING || CONFIG_CACCAGOTCHI_DEV_SCREEN_DUMP
        t1 = esp_timer_get_time();
#endif
        // same steps as EPD_DisplayPart(), timed one by one
        driver->EPD_SendCommand(0x24);
        driver->writeBytes(driver->buffer, len);
#if CONFIG_CACCAGOTCHI_DEV_EPD_TIMING || CONFIG_CACCAGOTCHI_DEV_SCREEN_DUMP
        t2 = esp_timer_get_time();
#endif
        driver->EPD_TurnOnDisplayPart();
        driver->partials_++;
    }
    memcpy(driver->shown_, driver->buffer, len);
#if CONFIG_CACCAGOTCHI_EPD_SLEEP
    // the panel sleeps once nothing has been drawn for a while
    if (driver->sleep_timer_) {
        lv_timer_reset(driver->sleep_timer_);
        lv_timer_resume(driver->sleep_timer_);
    }
#endif
#if CONFIG_CACCAGOTCHI_DEV_EPD_TIMING || CONFIG_CACCAGOTCHI_DEV_SCREEN_DUMP
    int64_t t3 = esp_timer_get_time();
#if CONFIG_CACCAGOTCHI_DEV_EPD_TIMING
    ESP_LOGI(TAG, "EPD_REFRESH type=%s n=%lu t_ms=%lld draw_us=%lld spi_us=%lld busy_us=%lld",
             full ? "full" : "partial", (unsigned long) frame_no, t0 / 1000, t1 - t0, t2 - t1, t3 - t2);
#endif
#if CONFIG_CACCAGOTCHI_DEV_SCREEN_DUMP
    static unsigned char b64[6700];
    size_t               b64_len = 0;
    if (mbedtls_base64_encode(b64, sizeof(b64), &b64_len, driver->buffer, 5000) == 0) {
        // printf, not ESP_LOG: one unbroken line the capture script can parse
        printf("EPD_FRAME n=%lu t_ms=%lld w=200 h=200 b64=%.*s\n", (unsigned long) frame_no, t0 / 1000,
               (int) b64_len, b64);
    }
#endif
#endif
    lv_disp_flush_ready(disp);
}

// CaccaGotchi (battery): the panel's deep sleep (mode 1: keeps its RAM, so the
// next update can still be partial) once nothing has been drawn for
// kPanelSleepMs. Waking it takes a hardware reset and its settings again.
static constexpr uint32_t kPanelSleepMs = 3000;

// No full refresh for CONFIG_CACCAGOTCHI_EPD_IDLE_CLEAN_HOURS (nothing moved,
// or only partial changes before the hourly rule could apply): redraw the
// screen as it is, with a full refresh.
void CustomLcdDisplay::CleanTimerCb(lv_timer_t *timer) {
    CustomLcdDisplay *driver = (CustomLcdDisplay *) lv_timer_get_user_data(timer);
    driver->force_full_ = true;
    lv_obj_invalidate(lv_screen_active());
}

void CustomLcdDisplay::SleepTimerCb(lv_timer_t *timer) {
    // LVGL task, lock held: never at the same time as a flush
    CustomLcdDisplay *driver = (CustomLcdDisplay *) lv_timer_get_user_data(timer);
    lv_timer_pause(timer);
    if (!driver->panel_asleep_) driver->EPD_Sleep();
}

void CustomLcdDisplay::EPD_Sleep() {
    EPD_SendCommand(0x10);  // DEEP_SLEEP_MODE
    EPD_SendData(0x01);     // mode 1, RAM kept
    panel_asleep_ = true;
}

void CustomLcdDisplay::EPD_Wake() {
    EPD_Reset();
    EPD_Config();
    EPD_PartialSetup();
    // The partial waveform drives each pixel from the "old" RAM (0x26) to the
    // new one (0x24), and the panel swaps the two after each update. The reset
    // restarts that swap, so 0x26 may hold the frame before last: pixels that
    // changed then were left as they were (ghosting of the pet's other pose).
    // Give it the frame the panel shows.
    EPD_SendCommand(0x26);
    writeBytes(shown_, lcd_spi_data.buffer_len);
    EPD_SetCursor(0, Height - 1);
    panel_asleep_ = false;
}

// The boot sequence again: full waveform, both RAMs set to the frame (the
// partial waveform compares with them), then back to partial mode.
void CustomLcdDisplay::EPD_FullRefresh() {
    EPD_Init();
    EPD_DisplayPartBaseImage();
    EPD_Init_Partial();
    panel_asleep_ = false;
}

CustomLcdDisplay::CustomLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, 
    int width, int height, int offset_x, int offset_y, 
    bool mirror_x, bool mirror_y, bool swap_xy, custom_lcd_spi_t _lcd_spi_data) : 
    LcdDisplay(panel_io, panel, width, height), 
    lcd_spi_data(_lcd_spi_data), 
    Width(width), Height(height) {

    ESP_LOGI(TAG, "Initialize SPI");
    spi_port_init();
    spi_gpio_init();

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority   = 2;
    // CaccaGotchi (battery): esp_lvgl_port counts LVGL's time with a
    // periodic esp_timer (lv_tick_inc), which woke the chip from light sleep
    // 20 times a second (every 50 ms) just to count. LVGL reads the system
    // clock instead (lv_tick_set_cb below, which makes lv_tick_inc's count
    // unused), so that timer can fire once a minute.
    port_cfg.timer_period_ms = 60 * 1000;
    lvgl_port_init(&port_cfg);
    // CaccaGotchi: the port's task sleeps until LVGL's next timer is due
    // (12 h when the screen-cleaning timer is the only one running) and is
    // not woken when a timer is created or resumed from another task (the
    // pet's tick timer, a redraw): LVGL tells us through this callback.
    lv_timer_handler_set_resume_cb([](void *) { lvgl_port_task_wake(LVGL_PORT_EVENT_USER, nullptr); }, nullptr);
    lvgl_port_lock(0);
    lv_tick_set_cb([]() -> uint32_t { return (uint32_t)(esp_timer_get_time() / 1000); });

    buffer = (uint8_t *) heap_caps_malloc(lcd_spi_data.buffer_len, MALLOC_CAP_SPIRAM);
    assert(buffer);
    display_ = lv_display_create(width, height); /* 以水平和垂直分辨率（像素）进行基本初始化 */
    lv_display_set_flush_cb(display_, lvgl_flush_cb);
    lv_display_set_user_data(display_, this);

    uint8_t *buffer_1 = NULL;
    buffer_1          = (uint8_t *) heap_caps_malloc(BUFF_SIZE, MALLOC_CAP_SPIRAM);
    assert(buffer_1);
    lv_display_set_buffers(display_, buffer_1, NULL, BUFF_SIZE, LV_DISPLAY_RENDER_MODE_FULL);

    ESP_LOGI(TAG, "EPD init");
    EPD_Init();
    EPD_Clear();
    EPD_Display();
    EPD_DisplayPartBaseImage();
    EPD_Init_Partial(); // 局部刷新初始化
    // CaccaGotchi: the panel shows white now
    shown_ = (uint8_t *) heap_caps_malloc(lcd_spi_data.buffer_len, MALLOC_CAP_SPIRAM);
    assert(shown_);
    memcpy(shown_, buffer, lcd_spi_data.buffer_len);
    last_full_us_ = esp_timer_get_time();  // the boot refresh was full
#if CONFIG_CACCAGOTCHI_EPD_IDLE_CLEAN_HOURS > 0
    clean_timer_ = lv_timer_create(CleanTimerCb, CONFIG_CACCAGOTCHI_EPD_IDLE_CLEAN_HOURS * 3600UL * 1000UL, this);
#endif
#if CONFIG_CACCAGOTCHI_EPD_SLEEP
    sleep_timer_ = lv_timer_create(SleepTimerCb, kPanelSleepMs, this);
    lv_timer_pause(sleep_timer_);
#endif

    lvgl_port_unlock();
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    // Note: SetupUI() should be called by Application::Initialize(), not in constructor
    // to ensure lvgl objects are created after the display is fully initialized.
}

CustomLcdDisplay::~CustomLcdDisplay() {
    
}

void CustomLcdDisplay::spi_gpio_init() {
#if CONFIG_CACCAGOTCHI_QEMU
    return;  // no panel GPIOs in the emulator
#endif
    int rst  = lcd_spi_data.rst;
    int cs   = lcd_spi_data.cs;
    int dc   = lcd_spi_data.dc;
    int busy = lcd_spi_data.busy;

    gpio_config_t gpio_conf = {};
    gpio_conf.intr_type     = GPIO_INTR_DISABLE;
    gpio_conf.mode          = GPIO_MODE_OUTPUT;
    gpio_conf.pin_bit_mask  = (0x1ULL << rst) | (0x1ULL << dc) | (0x1ULL << cs);
    gpio_conf.pull_down_en  = GPIO_PULLDOWN_DISABLE;
    gpio_conf.pull_up_en    = GPIO_PULLUP_ENABLE;
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));

    gpio_conf.mode         = GPIO_MODE_INPUT;
    gpio_conf.pin_bit_mask = (0x1ULL << busy);
    ESP_ERROR_CHECK_WITHOUT_ABORT(gpio_config(&gpio_conf));

    set_rst_1();
}

void CustomLcdDisplay::spi_port_init() {
#if CONFIG_CACCAGOTCHI_QEMU
    qemu_panel_.Init(Width, Height);
    return;
#endif
    int              mosi     = lcd_spi_data.mosi;
    int              scl      = lcd_spi_data.scl;
    int              spi_host = lcd_spi_data.spi_host;
    esp_err_t        ret;
    spi_bus_config_t buscfg = {};
    buscfg.miso_io_num      = -1;
    buscfg.mosi_io_num      = mosi;
    buscfg.sclk_io_num      = scl;
    buscfg.quadwp_io_num    = -1;
    buscfg.quadhd_io_num    = -1;
    buscfg.max_transfer_sz  = Width * Height;

    spi_device_interface_config_t devcfg = {};
    devcfg.spics_io_num                  = -1;
    devcfg.clock_speed_hz                = 40 * 1000 * 1000; // Clock out at 10 MHz
    devcfg.mode                          = 0;                // SPI mode 0
    devcfg.queue_size                    = 7;                // We want to be able to queue 7 transactions at a time

    ret = spi_bus_initialize((spi_host_device_t) spi_host, &buscfg, SPI_DMA_CH_AUTO);
    ESP_ERROR_CHECK(ret);
    ret = spi_bus_add_device((spi_host_device_t) spi_host, &devcfg, &spi);
    ESP_ERROR_CHECK(ret);
}

void CustomLcdDisplay::read_busy() {
#if CONFIG_CACCAGOTCHI_QEMU
    return;  // the emulated panel is never busy
#endif
    int busy = lcd_spi_data.busy;
#if CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE || CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
    caccagotchi_dev::EpdBusy(true);
#endif
    // CaccaGotchi: at CONFIG_FREERTOS_HZ=100, pdMS_TO_TICKS(5) is 0, so this
    // loop used to spin (vTaskDelay(0) only yields) for the whole refresh,
    // ~0.57 s each time: CPU time taken from audio and from idle/sleep. Sleep
    // at least one tick instead.
#if CONFIG_CACCAGOTCHI_DEV_EPD_SPIN_WAIT
    const TickType_t poll = pdMS_TO_TICKS(5);  // old behaviour, for A/B tests
#else
    const TickType_t poll = pdMS_TO_TICKS(5) > 0 ? pdMS_TO_TICKS(5) : 1;
#endif
    while (gpio_get_level((gpio_num_t) busy) == 1) {
        vTaskDelay(poll); // LOW: idle, HIGH: busy
    }
#if CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE || CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
    caccagotchi_dev::EpdBusy(false);
#endif
}

void CustomLcdDisplay::SPI_SendByte(uint8_t data) {
#if CONFIG_CACCAGOTCHI_QEMU
    qemu_panel_.Write(dc_level_, &data, 1);
    return;
#endif
    esp_err_t         ret;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = 8;
    t.tx_buffer = &data;
    ret         = spi_device_polling_transmit(spi, &t); // Transmit!
    assert(ret == ESP_OK);                              // Should have had no issues.
}

void CustomLcdDisplay::EPD_SendData(uint8_t data) {
    set_dc_1();
    set_cs_0();
    SPI_SendByte(data);
    set_cs_1();
}

void CustomLcdDisplay::EPD_SendCommand(uint8_t command) {
    set_dc_0();
    set_cs_0();
    SPI_SendByte(command);
    set_cs_1();
}

void CustomLcdDisplay::writeBytes(uint8_t *buffer, int len) {
    set_dc_1();
    set_cs_0();
#if CONFIG_CACCAGOTCHI_QEMU
    qemu_panel_.Write(true, buffer, len);
    set_cs_1();
    return;
#endif
    esp_err_t         ret;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = 8 * len;
    t.tx_buffer = buffer;
    ret         = spi_device_polling_transmit(spi, &t); // Transmit!
    assert(ret == ESP_OK);
    set_cs_1();
}

void CustomLcdDisplay::writeBytes(const uint8_t *buffer, int len) {
    set_dc_1();
    set_cs_0();
#if CONFIG_CACCAGOTCHI_QEMU
    qemu_panel_.Write(true, buffer, len);
    set_cs_1();
    return;
#endif
    esp_err_t         ret;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));
    t.length    = 8 * len;
    t.tx_buffer = buffer;
    ret         = spi_device_polling_transmit(spi, &t); // Transmit!
    assert(ret == ESP_OK);
    set_cs_1();
}

void CustomLcdDisplay::EPD_SetWindows(uint16_t Xstart, uint16_t Ystart, uint16_t Xend, uint16_t Yend) {
    EPD_SendCommand(0x44); // SET_RAM_X_ADDRESS_START_END_POSITION
    EPD_SendData((Xstart >> 3) & 0xFF);
    EPD_SendData((Xend >> 3) & 0xFF);

    EPD_SendCommand(0x45); // SET_RAM_Y_ADDRESS_START_END_POSITION
    EPD_SendData(Ystart & 0xFF);
    EPD_SendData((Ystart >> 8) & 0xFF);
    EPD_SendData(Yend & 0xFF);
    EPD_SendData((Yend >> 8) & 0xFF);
}

void CustomLcdDisplay::EPD_SetCursor(uint16_t Xstart, uint16_t Ystart) {
    EPD_SendCommand(0x4E); // SET_RAM_X_ADDRESS_COUNTER
    EPD_SendData(Xstart & 0xFF);

    EPD_SendCommand(0x4F); // SET_RAM_Y_ADDRESS_COUNTER
    EPD_SendData(Ystart & 0xFF);
    EPD_SendData((Ystart >> 8) & 0xFF);
}

void CustomLcdDisplay::EPD_SetLut(const uint8_t *lut) {
    EPD_SendCommand(0x32);
    writeBytes(lut, 153);
    read_busy();

    EPD_SendCommand(0x3f);
    EPD_SendData(lut[153]);

    EPD_SendCommand(0x03);
    EPD_SendData(lut[154]);

    EPD_SendCommand(0x04);
    EPD_SendData(lut[155]);
    EPD_SendData(lut[156]);
    EPD_SendData(lut[157]);

    EPD_SendCommand(0x2c);
    EPD_SendData(lut[158]);
}

void CustomLcdDisplay::EPD_TurnOnDisplay() {
    EPD_SendCommand(0x22);
    EPD_SendData(0xc7);
    EPD_SendCommand(0x20);
    read_busy();
}

void CustomLcdDisplay::EPD_TurnOnDisplayPart() {
    EPD_SendCommand(0x22);
    EPD_SendData(0xcf);
    EPD_SendCommand(0x20);
    read_busy();
}

// CaccaGotchi: EPD_Init and EPD_Init_Partial split into steps, so that waking
// the panel from deep sleep (EPD_Wake) can redo them; same commands, same order.
void CustomLcdDisplay::EPD_Reset() {
    set_rst_1();
    vTaskDelay(pdMS_TO_TICKS(50));
    set_rst_0();
    vTaskDelay(pdMS_TO_TICKS(20));
    set_rst_1();
    vTaskDelay(pdMS_TO_TICKS(50));

    read_busy();
}

void CustomLcdDisplay::EPD_Init() {
    EPD_Reset();
    EPD_SendCommand(0x12); // SWRESET
    read_busy();

    EPD_Config();
    EPD_SetLut(WF_Full_1IN54);
}

void CustomLcdDisplay::EPD_Config() {
    EPD_SendCommand(0x01); // Driver output control
    EPD_SendData(0xC7);
    EPD_SendData(0x00);
    EPD_SendData(0x01);

    EPD_SendCommand(0x11); // data entry mode
    EPD_SendData(0x01);

    EPD_SetWindows(0, Width - 1, Height - 1, 0);

    EPD_SendCommand(0x3C); // BorderWavefrom
    EPD_SendData(0x01);

    EPD_SendCommand(0x18);
    EPD_SendData(0x80);

    EPD_SendCommand(0x22); // Load Temperature and waveform setting.
    EPD_SendData(0XB1);
    EPD_SendCommand(0x20);

    EPD_SetCursor(0, Height - 1);
    read_busy();
}

void CustomLcdDisplay::EPD_Clear() {
    int buffer_len = lcd_spi_data.buffer_len;
    memset(buffer, 0xff, buffer_len);
}

void CustomLcdDisplay::EPD_Display() {
    int buffer_len = lcd_spi_data.buffer_len;
    EPD_SendCommand(0x24);
    assert(buffer);
    writeBytes(buffer, buffer_len);
    EPD_TurnOnDisplay();
}

void CustomLcdDisplay::EPD_DisplayPartBaseImage() {
    int buffer_len = lcd_spi_data.buffer_len;
    EPD_SendCommand(0x24);
    assert(buffer);
    writeBytes(buffer, buffer_len);
    EPD_SendCommand(0x26);
    writeBytes(buffer, buffer_len);
    EPD_TurnOnDisplay();
}

void CustomLcdDisplay::EPD_Init_Partial() {
    EPD_Reset();
    EPD_PartialSetup();
}

void CustomLcdDisplay::EPD_PartialSetup() {
    EPD_SetLut(WF_PARTIAL_1IN54_0);

    EPD_SendCommand(0x37);
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendData(0x40);
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendData(0x00);
    EPD_SendData(0x00);

    EPD_SendCommand(0x3C); // BorderWavefrom
    EPD_SendData(0x80);

    EPD_SendCommand(0x22);
    EPD_SendData(0xc0);
    EPD_SendCommand(0x20);
    read_busy();
}

void CustomLcdDisplay::EPD_DisplayPart() {
    EPD_SendCommand(0x24);
    assert(buffer);
    writeBytes(buffer, 5000);
    EPD_TurnOnDisplayPart();
}

void CustomLcdDisplay::EPD_DrawColorPixel(uint16_t x, uint16_t y, uint8_t color) {
    if (x >= Width || y >= Height) {
        ESP_LOGE("EPD", "Out of bounds pixel: (%d,%d)", x, y);
        return;
    }

    uint16_t index = y * 25 + (x >> 3);
    uint8_t  bit   = 7 - (x & 0x07);
    if (color == DRIVER_COLOR_WHITE) {
        buffer[index] |= (0x01 << bit);
    } else {
        buffer[index] &= ~(0x01 << bit);
    }
}
