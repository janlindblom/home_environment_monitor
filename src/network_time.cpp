// Copyright (c) 2023 Jan Lindblom (janlindblom@fastmail.fm)
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include "network_time.h"

#include <U8g2lib.h>
#include <WiFi.h>
#include <stdio.h>
#include <stdlib.h>
#include <sunset.h>
#include <sys/time.h>
#include <time.h>
#include <timezonedb_lookup.h>

#include <string>

#include "common.h"
#include "configuration.h"
#include "configuration_types.h"
#include "wireless.h"

const char* weekdays[7] PROGMEM = {"Söndag", "Måndag", "Tisdag", "Onsdag", "Torsdag", "Fredag", "Lördag"};
const char* months[12] PROGMEM  = {"jan", "feb", "mar", "apr", "maj", "jun", "jul", "aug", "sep", "okt", "nov", "dec"};

// A real date is far above this while seconds-since-boot cannot reach it; until
// time() reports more, the clock has not been set by the network (same test
// arduino-pico's NTP::waitSet() uses).
static const time_t TIME_IS_SET_AFTER = 10000000;

// lwIP does not retry a lost NTP request until its (one hour) update delay, so
// restart the client this often while the clock is unset.
static const uint32_t NTP_RETRY_INTERVAL_MS = 60000;

// Give up on network time after this long, so that an unreachable NTP server
// (UDP blocked, captive portal) still leaves a working BLE monitor, only
// without a clock.
static const uint32_t NTP_GIVE_UP_AFTER_MS = 300000;

bool     _network_time_set       = false;
bool     _network_time_received  = false;
bool     _network_time_abandoned = false;
bool     _ntp_started            = false;
uint32_t _ntp_started_ms         = 0;
uint32_t _ntp_last_start_ms      = 0;

time_t _sunset_configured_time = 0;
SunSet _sun;

/**
 * Configure the local clock using NTP from the network.
 *
 * Non-blocking: SNTP sets the clock from the network stack on its own, so this
 * only starts the client, checks whether the clock has jumped to a real date
 * and then applies the timezone. Called repeatedly from the main loop until
 * the clock is set or we give up on it.
 *
 * \todo Show some of these Serial.print's on the OLED instead.
 */
void configure_network_time() {
  if (!network_connected() || network_time_ready()) {
    return;
  }

  uint32_t now_ms = millis();
  if (!_ntp_started) {
    Serial.println(F("Setting up NTP..."));
    _ntp_started       = true;
    _ntp_started_ms    = now_ms;
    _ntp_last_start_ms = now_ms;
    NTP.begin(NTP_SERVER1, NTP_SERVER2);
  }

  time_t now = time(nullptr);
  if (now >= TIME_IS_SET_AFTER) {
    Serial.println(F("NTP time response from network, processing."));
    const Config& configuration = get_config();
    const char*   tz            = lookup_posix_timezone_tz(configuration.timezone.c_str());
    if (tz == nullptr) {
      Serial.print(F("Unknown timezone '"));
      Serial.print(configuration.timezone.c_str());
      Serial.println(F("' in config.json, using UTC."));
      tz = "UTC0";
    }
    Serial.print(F("Setting up timezone: "));
    Serial.println(tz);
    setenv("TZ", tz, 1);
    tzset();

    Serial.print(F("Time set from network: "));
    Serial.print(asctime(localtime(&now)));
    configure_sunset();
    _network_time_set      = true;
    _network_time_received = true;
    return;
  }

  if ((now_ms - _ntp_started_ms) >= NTP_GIVE_UP_AFTER_MS) {
    Serial.println(F("No reply from the NTP servers, continuing without network time."));
    _network_time_abandoned = true;
    return;
  }

  if ((now_ms - _ntp_last_start_ms) >= NTP_RETRY_INTERVAL_MS) {
    Serial.println(F("No network time yet, restarting the NTP client..."));
    _ntp_last_start_ms = now_ms;
    NTP.begin(NTP_SERVER1, NTP_SERVER2);
  }
}

/**
 * Display the time on the OLED.
 */
void print_time() {
  if (_network_time_set) {
    U8G2&     u8g2 = get_display();
    time_t    now  = time(nullptr);
    struct tm local;
    localtime_r(&now, &local);

    // Fixed-size buffers with room to spare for "<weekday> <day> <month> <year>"
    // (the weekday strings are UTF-8, so 'å', 'ö' etc. take two bytes) and for
    // "HH:MM ". snprintf() truncates instead of running off the end.
    char    sunrise_string[12];
    char    sunset_string[12];
    char    time_string[8];
    char    date_string[32];
    uint8_t sunrise_str_offset = 0;

    configure_sunset();
    int sunrise = static_cast<int>(_sun.calcSunrise());
    int sunset  = static_cast<int>(_sun.calcSunset());

    u8g2.setFont(u8g2_font_helvR08_tf);
    snprintf(date_string, sizeof(date_string), "%s %d %s %4d", weekdays[local.tm_wday], local.tm_mday,
             months[local.tm_mon], (local.tm_year + 1900));
    u8g2.drawUTF8(0, u8g2.getMaxCharHeight(), date_string);
    u8g2.setFont(u8g2_font_helvB08_tf);
    snprintf(time_string, sizeof(time_string), "%02d:%02d", local.tm_hour, local.tm_min);
    u8g2.drawStr((u8g2.getDisplayWidth() - u8g2.getStrWidth(time_string)), u8g2.getMaxCharHeight(), time_string);

    u8g2.setFont(u8g2_font_open_iconic_weather_1x_t);
    // Sun icon
    u8g2.drawGlyph(0, u8g2.getDisplayHeight() - 1, 0x45);
    sunrise_str_offset += u8g2.getMaxCharWidth();

    u8g2.setFont(u8g2_font_helvR08_tf);
    snprintf(sunrise_string, sizeof(sunrise_string), "%02d:%02d ", (sunrise / 60) % 24, (sunrise % 60));
    u8g2.drawStr(sunrise_str_offset, u8g2.getDisplayHeight() - 1, sunrise_string);
    sunrise_str_offset += u8g2.getStrWidth(sunrise_string);
    u8g2.setFont(u8g2_font_open_iconic_weather_1x_t);
    // Moon icon
    u8g2.drawGlyph(sunrise_str_offset, u8g2.getDisplayHeight() - 1, 0x42);
    sunrise_str_offset += u8g2.getMaxCharWidth();

    u8g2.setFont(u8g2_font_helvR08_tf);
    snprintf(sunset_string, sizeof(sunset_string), "%02d:%02d", (sunset / 60) % 24, (sunset % 60));
    u8g2.drawStr(sunrise_str_offset, u8g2.getDisplayHeight() - 1, sunset_string);
  }
}

/**
 * Current offset from UTC in hours, with the configured zone's DST rules
 * applied. localtime_r() already knows the zone (set up by
 * configure_network_time()), so the difference between the local and the UTC
 * wall-clock readings of the same instant is the offset. Comparing the days of
 * year keeps month and year boundaries from wrapping the hour arithmetic.
 */
static double local_utc_offset_hours(time_t now) {
  struct tm local, gmt;
  localtime_r(&now, &local);
  gmtime_r(&now, &gmt);
  int day_diff = local.tm_yday - gmt.tm_yday;
  if (day_diff > 1) {
    day_diff = -1; // local calendar is still on last year
  } else if (day_diff < -1) {
    day_diff = 1; // UTC calendar is still on last year
  }
  return (day_diff * 86400L + (local.tm_hour - gmt.tm_hour) * 3600L + (local.tm_min - gmt.tm_min) * 60L) / 3600.0;
}

/**
 * Configure the SunSet library with current date and location.
 */
void configure_sunset() {
  const Config& configuration = get_config();
  time_t        now           = time(nullptr);
  struct tm     gmt;
  struct tm     last_configured;
  gmtime_r(&now, &gmt);
  gmtime_r(&_sunset_configured_time, &last_configured);
  // Re-run whenever the date has moved on (any of year, month or day differs),
  // not only when all three differ, which happens just once a year.
  if ((_sunset_configured_time < TIME_IS_SET_AFTER) ||
      ((last_configured.tm_year != gmt.tm_year) || (last_configured.tm_mon != gmt.tm_mon) ||
       (last_configured.tm_mday != gmt.tm_mday))) {
    Serial.print(F("SunSet Library setting current date:"));
    Serial.printf("%d, %d, %d\n", gmt.tm_year + 1900, gmt.tm_mon + 1, gmt.tm_mday);
    // Take the UTC offset from the configured zone rather than a second config
    // value, so DST changes are followed automatically.
    double tz_offset = local_utc_offset_hours(now);
    Serial.print(F("SunSet Library setting location:"));
    Serial.printf("%.4f, %.4f, UTC%+.1f\n", configuration.location.latitude, configuration.location.longitude,
                  tz_offset);
    _sun.setCurrentDate(gmt.tm_year + 1900, gmt.tm_mon + 1, gmt.tm_mday);
    _sun.setPosition(configuration.location.latitude, configuration.location.longitude, tz_offset);
    _sunset_configured_time = now;
  }
}

SunSet& sun() {
  return _sun;
}

bool network_time_set() {
  return _network_time_set;
}

bool network_time_received() {
  return _network_time_received;
}

bool network_time_ready() {
  return _network_time_set || _network_time_abandoned;
}
