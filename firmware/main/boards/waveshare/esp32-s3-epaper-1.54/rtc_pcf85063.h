// CaccaGotchi: the board's clock chip (PCF85063 on the codec's I2C bus). It holds
// what the system clock holds, which on XiaoZhi is local time.
#ifndef CACCAGOTCHI_RTC_PCF85063_H
#define CACCAGOTCHI_RTC_PCF85063_H

#include <driver/i2c_master.h>

// Sets the system clock from the chip. False (clock untouched) when the chip
// does not answer or lost its power since it was last set.
bool RtcLoad(i2c_master_bus_handle_t bus);
// Writes the system clock to the chip. After RtcLoad; any task.
void RtcStore();

#endif
