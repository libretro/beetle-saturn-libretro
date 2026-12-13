#include <string.h>

#include "calendar_rtc.h"

/* INT64_MAX without a C99 long long constant */
#define CALENDAR_RTC_INT64_MAX ((int64_t)(((uint64_t)1 << 63) - 1))
#define CALENDAR_RTC_INT64_MIN (-CALENDAR_RTC_INT64_MAX - 1)
/* The years SMPC_SetRTC writes as four BCD digits: 1900-01-01 00:00:00
 * to 9999-12-31 23:59:59, as UTC seconds. */
#define CALENDAR_RTC_LOCAL_MIN (-(int64_t)22089888 * 100)
#define CALENDAR_RTC_LOCAL_MAX ((int64_t)253402300 * 1000 + 799)

/* Days from 1900-01-01 to 0000-03-01, as civil_from_days counts them */
#define CALENDAR_RTC_DAYS_1900 693901L

bool calendar_rtc_start_tm(const struct retro_calendar_time_interface *iface,
      struct tm *out)
{
   struct retro_calendar_time start;
   int64_t local;
   uint64_t u;
   long days, z, era, doe, yoe, doy, mp, year, mon;

   if (!iface || iface->interface_version < 1 || !iface->get_start_time
         || !iface->get_start_time(&start))
      return false;

   if (start.utc_offset > 0
         ? start.sec > CALENDAR_RTC_INT64_MAX - start.utc_offset
         : start.sec < CALENDAR_RTC_INT64_MIN - start.utc_offset)
      return false;
   local = start.sec + start.utc_offset;
   if (local < CALENDAR_RTC_LOCAL_MIN || local > CALENDAR_RTC_LOCAL_MAX)
      return false;

   /* Integer civil-from-days on unsigned values from 1900, so no time_t,
    * no CRT range limit and no negative division. */
   u    = (uint64_t)(local - CALENDAR_RTC_LOCAL_MIN);
   days = (long)(u / 86400);
   z    = days + CALENDAR_RTC_DAYS_1900;
   era  = z / 146097;
   doe  = z - era * 146097;
   yoe  = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
   doy  = doe - (365 * yoe + yoe / 4 - yoe / 100);
   mp   = (5 * doy + 2) / 153;
   mon  = mp < 10 ? mp + 2 : mp - 10;
   year = era * 400 + yoe + (mon < 2);

   memset(out, 0, sizeof(*out));
   out->tm_sec  = (int)(u % 60);
   out->tm_min  = (int)(u / 60 % 60);
   out->tm_hour = (int)(u / 3600 % 24);
   out->tm_mday = (int)(doy - (153 * mp + 2) / 5 + 1);
   out->tm_mon  = (int)mon;
   out->tm_year = (int)(year - 1900);
   /* 1900-01-01 was a Monday */
   out->tm_wday = (int)((days + 1) % 7);
   /* Day of the year: March-based doy shifted to January */
   out->tm_yday = (int)(mon < 2 ? doy - 306
         : doy + 59 + (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)));
   return true;
}
