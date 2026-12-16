#ifndef TABAN_UNIX_H
#define TABAN_UNIX_H

#include <stdint.h>
#include "main.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Read the STM32 RTC calendar as a UTC Unix timestamp in milliseconds.
 *
 * The RTC must already be initialized and set to the correct UTC date/time.
 * Returns 0 if the RTC handle or date/time is invalid or a HAL read fails.
 * For consistency, do not modify the RTC from another task while reading.
 */
uint64_t RTC_GetUnixTimeMs(RTC_HandleTypeDef *hrtc);

#ifdef __cplusplus
}
#endif

#endif /* TABAN_UNIX_H */
