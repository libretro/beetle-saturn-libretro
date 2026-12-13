/* calendar_rtc_start_tm (calendar_rtc.c): the frontend's start time comes
 * back as the local fields of sec + utc_offset read as UTC, never through
 * localtime() or gmtime(); a missing, old or failing interface, or a local
 * time outside 1900 to 9999, gives false. Every day of 1900 to 9999 is
 * checked against a calendar counted forward one day at a time. Prints
 * one line per failed check. C89.
 *
 *    calendar_rtc_test
 */
#include <stdio.h>

#include "calendar_rtc.h"

/* 2001-02-03 04:05:06 UTC, a Saturday */
#define T1 ((int64_t)981173106L)
/* 2026-12-31 23:30:00 UTC, a Thursday */
#define T2 ((int64_t)1798759800L)
/* 3000-12-31 23:59:59 UTC, a Wednesday */
#define Y3000 ((int64_t)32535215 * 1000 + 999)
/* 1900-01-01 00:00:00 UTC, a Monday */
#define Y1900 (-(int64_t)22089888 * 100)
/* 9999-12-31 23:59:59 UTC, a Friday */
#define Y9999 ((int64_t)253402300 * 1000 + 799)

static struct retro_calendar_time fake_start;
static bool     fake_ok;
static unsigned fake_calls;
static unsigned checks;
static unsigned fails;

static bool RETRO_CALLCONV fake_get_start_time(struct retro_calendar_time *t)
{
   fake_calls++;
   if (!fake_ok)
      return false;
   *t = fake_start;
   return true;
}

static void check(const char *test, const char *what, long got, long want)
{
   checks++;
   if (got != want)
   {
      fails++;
      printf("%s: %s is %ld, want %ld\n", test, what, got, want);
   }
}

static struct retro_calendar_time_interface iface_v1(void)
{
   struct retro_calendar_time_interface iface;
   iface.interface_version = 1;
   iface.get_start_time    = fake_get_start_time;
   iface.get_current_time  = NULL;
   iface.get_zone          = NULL;
   return iface;
}

static bool run(const struct retro_calendar_time_interface *iface,
      bool start_ok, int64_t sec, int32_t utc_offset, struct tm *out)
{
   fake_start.sec        = sec;
   fake_start.nsec       = 0;
   fake_start.utc_offset = utc_offset;
   fake_ok               = start_ok;
   fake_calls            = 0;
   return calendar_rtc_start_tm(iface, out);
}

static void expect_tm(const char *test, int64_t sec, int32_t utc_offset,
      int year, int mon, int mday, int hour, int minute, int second,
      int wday)
{
   struct retro_calendar_time_interface iface = iface_v1();
   struct tm tm;
   bool ok = run(&iface, true, sec, utc_offset, &tm);

   check(test, "result", ok, 1);
   check(test, "get_start_time calls", fake_calls, 1);
   if (!ok)
      return;
   check(test, "tm_year", tm.tm_year, year);
   check(test, "tm_mon", tm.tm_mon, mon);
   check(test, "tm_mday", tm.tm_mday, mday);
   check(test, "tm_hour", tm.tm_hour, hour);
   check(test, "tm_min", tm.tm_min, minute);
   check(test, "tm_sec", tm.tm_sec, second);
   check(test, "tm_wday", tm.tm_wday, wday);
}

static void expect_false(const char *test,
      const struct retro_calendar_time_interface *iface, bool start_ok,
      int64_t sec, int32_t utc_offset, unsigned calls)
{
   struct tm tm;
   bool ok = run(iface, start_ok, sec, utc_offset, &tm);

   check(test, "result", ok, 0);
   check(test, "get_start_time calls", fake_calls, calls);
}

/* Every day from 1900-01-01 to 9999-12-31 at 12:34:56 against a
 * calendar counted forward; reports the first mismatch only. */
static void walk_days(void)
{
   static const int mdays[12] = { 31, 28, 31, 30, 31, 30,
                                  31, 31, 30, 31, 30, 31 };
   struct retro_calendar_time_interface iface = iface_v1();
   struct tm tm;
   int64_t sec = Y1900 + 12 * 3600 + 34 * 60 + 56;
   int year = 1900, mon = 0, mday = 1, wday = 1, yday = 0;

   for (;;)
   {
      int leap = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
      bool ok  = run(&iface, true, sec, 0, &tm);

      checks++;
      if (!ok || tm.tm_year != year - 1900 || tm.tm_mon != mon
            || tm.tm_mday != mday || tm.tm_wday != wday
            || tm.tm_yday != yday || tm.tm_hour != 12 || tm.tm_min != 34
            || tm.tm_sec != 56)
      {
         fails++;
         printf("walk: %04d-%02d-%02d wrong (ok %d, got %d-%d-%d wday %d"
               " yday %d)\n", year, mon + 1, mday, ok,
               tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_wday,
               tm.tm_yday);
         return;
      }
      if (year == 9999 && mon == 11 && mday == 31)
         break;
      sec  += 86400;
      wday  = (wday + 1) % 7;
      yday++;
      if (++mday > mdays[mon] + (mon == 1 && leap))
      {
         mday = 1;
         if (++mon == 12)
         {
            mon  = 0;
            yday = 0;
            year++;
         }
      }
   }
}

int main(void)
{
   struct retro_calendar_time_interface iface = iface_v1();

   expect_tm("pos",  T1,  19800, 101, 1, 3,  9, 35, 6, 6);
   expect_tm("neg",  T1, -36000, 101, 1, 2, 18,  5, 6, 5);
   expect_tm("year", T2,   3600, 127, 0, 1,  0, 30, 0, 5);
   expect_tm("epoch", 3600, -3600, 70, 0, 1,  0,  0, 0, 4);

   expect_tm("y3000", Y3000, 0, 1100, 11, 31, 23, 59, 59, 3);
   expect_tm("y3000off", Y3000 - 3600, 3600, 1100, 11, 31, 23, 59, 59, 3);
   expect_tm("pre1970", -1, 0, 69, 11, 31, 23, 59, 59, 3);
   expect_tm("pre1970off", 0, -1, 69, 11, 31, 23, 59, 59, 3);
   expect_tm("y1900", Y1900, 0, 0, 0, 1, 0, 0, 0, 1);
   expect_tm("y1900off", Y1900 + 3600, -3600, 0, 0, 1, 0, 0, 0, 1);
   expect_tm("y9999", Y9999, 0, 8099, 11, 31, 23, 59, 59, 5);

   walk_days();

   expect_false("huge", &iface, true, ((int64_t)1 << 62), 0, 1);
   expect_false("overflow", &iface, true,
         (int64_t)(((uint64_t)1 << 63) - 1), 3600, 1);
   expect_false("overflow_neg", &iface, true,
         -(int64_t)(((uint64_t)1 << 63) - 1) - 1, -3600, 1);
   expect_false("startfail", &iface, false, T1, 0, 1);
   expect_false("y1899", &iface, true, Y1900 - 1, 0, 1);
   expect_false("y1899off", &iface, true, Y1900, -1, 1);
   expect_false("y10000", &iface, true, Y9999 + 1, 0, 1);
   expect_false("y10000off", &iface, true, Y9999 + 1 - 3600, 3600, 1);

   iface.interface_version = 0;
   expect_false("v0", &iface, true, T1, 0, 0);

   iface = iface_v1();
   iface.get_start_time = NULL;
   expect_false("nullfn", &iface, true, T1, 0, 0);

   expect_false("nulliface", NULL, true, T1, 0, 0);

   if (fails)
   {
      printf("calendar_rtc_test: %u of %u checks failed\n", fails, checks);
      return 1;
   }
   printf("calendar_rtc_test: %u checks passed\n", checks);
   return 0;
}
