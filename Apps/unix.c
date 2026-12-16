#include "unix.h"

#include <stddef.h>

static uint8_t RTC_IsLeapYear(uint32_t year)
{
    if ((year % 400U) == 0U)
    {
        return 1U;
    }

    if ((year % 100U) == 0U)
    {
        return 0U;
    }

    return ((year % 4U) == 0U) ? 1U : 0U;
}

uint64_t RTC_GetUnixTimeMs(RTC_HandleTypeDef *hrtc)
{
    RTC_TimeTypeDef time = {0};
    RTC_DateTypeDef date = {0};
    static const uint16_t days_before_month[12] = {
        0U, 31U, 59U, 90U, 120U, 151U,
        181U, 212U, 243U, 273U, 304U, 334U
    };
    static const uint8_t month_lengths[12] = {
        31U, 28U, 31U, 30U, 31U, 30U,
        31U, 31U, 30U, 31U, 30U, 31U
    };
    uint32_t year;
    uint32_t y;
    uint32_t days = 0U;
    uint32_t max_day;
    uint64_t seconds;
    uint64_t milliseconds;

    if (hrtc == NULL)
    {
        return 0U;
    }

    /* HAL requires the date read immediately after the time read. */
    if (HAL_RTC_GetTime(hrtc, &time, RTC_FORMAT_BIN) != HAL_OK)
    {
        return 0U;
    }

    if (HAL_RTC_GetDate(hrtc, &date, RTC_FORMAT_BIN) != HAL_OK)
    {
        return 0U;
    }

    year = 2000U + (uint32_t)date.Year;

    if ((date.Month < 1U) || (date.Month > 12U) ||
        (time.Hours > 23U) || (time.Minutes > 59U) ||
        (time.Seconds > 59U) || (date.Year > 99U))
    {
        return 0U;
    }

    max_day = month_lengths[date.Month - 1U];

    if ((date.Month == 2U) && (RTC_IsLeapYear(year) != 0U))
    {
        max_day++;
    }

    if ((date.Date < 1U) || (date.Date > max_day))
    {
        return 0U;
    }

    for (y = 1970U; y < year; y++)
    {
        days += (RTC_IsLeapYear(y) != 0U) ? 366U : 365U;
    }

    days += days_before_month[date.Month - 1U];

    if ((date.Month > 2U) && (RTC_IsLeapYear(year) != 0U))
    {
        days++;
    }

    days += (uint32_t)date.Date - 1U;

    seconds = (uint64_t)days * 86400ULL;
    seconds += (uint64_t)time.Hours * 3600ULL;
    seconds += (uint64_t)time.Minutes * 60ULL;
    seconds += (uint64_t)time.Seconds;
    
    //RTC stores Iran local time (UTC+03:30). Convert to UTC.
    seconds -= 12600ULL;

    milliseconds = seconds * 1000ULL;

    /* STM32 RTC subsecond counter decreases from SecondFraction to zero. */
    if ((time.SecondFraction != 0U) && (time.SubSeconds <= time.SecondFraction))
    {
        milliseconds += ((uint64_t)(time.SecondFraction - time.SubSeconds) * 1000ULL) /
                        ((uint64_t)time.SecondFraction + 1ULL);
    }

    return milliseconds;
}
