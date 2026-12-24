/* LVGL config for the CaccaGotchi simulator. Mirrors what the firmware uses:
 * RGB565 rendering that the e-paper driver thresholds to black and white. */
#ifndef LV_CONF_H
#define LV_CONF_H

#define LV_COLOR_DEPTH 16
#define LV_USE_STDLIB_MALLOC LV_STDLIB_BUILTIN
#define LV_MEM_SIZE (192 * 1024U)
#define LV_USE_OS LV_OS_NONE
#define LV_DEF_REFR_PERIOD 50
#define LV_USE_LOG 0
#define LV_USE_ASSERT_NULL 1
#define LV_USE_ASSERT_MALLOC 1

#define LV_FONT_MONTSERRAT_14 1
#define LV_FONT_UNSCII_8 1
#define LV_FONT_UNSCII_16 1
#define LV_FONT_DEFAULT &lv_font_unscii_8

#define LV_BUILD_EXAMPLES 0
#define LV_BUILD_DEMOS 0
#define LV_USE_THEME_DEFAULT 1
#define LV_USE_QRCODE 1

#endif
