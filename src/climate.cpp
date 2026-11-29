// Copyright (c) 2023 Jan Lindblom (janlindblom@fastmail.fm)
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include "climate.h"

#include <Arduino.h>
#include <U8g2lib.h>
#include <stdio.h>
#include <time.h>

#include <vector>

#include "common.h"
#include "configuration.h"
#include "configuration_types.h"
#include "forecast.h"
#include "ruuvi.h"
#include "ruuvi_types.h"

// Pressure history behind the forecast trend: one sample every
// PRESSURE_SAMPLE_INTERVAL seconds, PRESSURE_SAMPLES deep, i.e. the last three
// hours. The Zambretti trend thresholds describe a three hour change, so no
// trend is reported until the buffer has filled.
static const size_t PRESSURE_SAMPLES         = 18;
static const double PRESSURE_SAMPLE_INTERVAL = 600.0;
static float        pressure_readings[PRESSURE_SAMPLES];
static size_t       pressure_reading_count = 0;
static time_t       last_pressure          = 0;
uint32_t            _average_pressure      = 0;
float               _average_temperature   = 0;

// A sensor only counts towards the averages while it keeps reporting; one that
// has never been heard from, or has gone quiet, would otherwise be averaged in
// as 0 °C / 0 % / 0 Pa and drag the displayed values down.
static const double SENSOR_SILENT_AFTER_SECONDS = 900.0; // 15 minutes

static bool sensor_is_live(size_t i, time_t now) {
  // RAWv2 pressures are 50000 Pa and up, so 0 means "no reading yet".
  return ruuvi_readings()[i].pressure > 0 && difftime(now, ruuvi_reading_times()[i]) < SENSOR_SILENT_AFTER_SECONDS;
}

/**
 * Append a pressure sample (mbar), dropping the oldest one to make room.
 */
static void log_pressure_reading(float new_last_element) {
  for (size_t i = 0; i < PRESSURE_SAMPLES - 1; i++) {
    pressure_readings[i] = pressure_readings[i + 1];
  }
  pressure_readings[PRESSURE_SAMPLES - 1] = new_last_element;
  if (pressure_reading_count < PRESSURE_SAMPLES) {
    pressure_reading_count++;
  }
}

void process_pressure() {
  if (!configured()) {
    return;
  }
  const Config& configuration = get_config();
  time_t        now           = time(nullptr);
  double        timediff      = difftime(now, last_pressure);

  if (timediff >= PRESSURE_SAMPLE_INTERVAL) {
    const std::vector<uint8_t>&      outdoor_sensors    = ruuvi_outdoor_sensor();
    const std::vector<ruuvi_data_t>& readings           = ruuvi_readings();
    uint8_t                          number_of_readings = 0;
    uint32_t                         pressure_sum       = 0;
    // Temperatures are signed; accumulating them in an unsigned integer turns
    // every sub-zero reading into 0 (the conversion is undefined behaviour).
    float temperature_sum = 0.0f;
    for (uint8_t i = 0; i < configuration.ruuvi.count; i++) {
      if (outdoor_sensors[i] && sensor_is_live(i, now)) {
        pressure_sum += readings[i].pressure;
        temperature_sum += readings[i].temperature;
        number_of_readings++;
      }
    }
    _average_pressure =
        pressure_sum / (number_of_readings >= 1 ? number_of_readings : 1);
    _average_temperature = temperature_sum / (number_of_readings >= 1 ? number_of_readings : 1);
    if (_average_pressure > 0) {
      float mb  = pa_to_mb(_average_pressure);
      float slp = pressure_to_slp(mb, configuration.location.elevation, _average_temperature);

      log_pressure_reading(mb);

      Serial.print(F("Newest pressure data: "));
      Serial.println(mb);
      if (pressure_reading_count >= PRESSURE_SAMPLES) {
        Serial.print(F("Oldest pressure data: "));
        Serial.println(pressure_readings[0]);
      }
      Serial.print(F("SLP: "));
      Serial.println(slp);
      last_pressure = time(nullptr);
    }
  }
}

int32_t average_pressure() {
  return _average_pressure;
}

float average_temperature() {
  return _average_temperature;
}

/**
 * Pressure change (mbar) over the last three hours, or 0.0 (steady) while
 * there is not enough history yet.
 */
float pressure_trend() {
  if (pressure_reading_count < PRESSURE_SAMPLES) {
    return 0.0;
  }
  return pressure_readings[PRESSURE_SAMPLES - 1] - pressure_readings[0];
}

void log_current_temperature(float temperature, bool location_outdoor = false) {
  // EEPROM.update(0 + (location_outdoor * sizeof(float)), temperature);
}

void print_climate() {
  U8G2& u8g2 = get_display();

  const Config&                    configuration   = get_config();
  const std::vector<uint8_t>&      outdoor_sensors = ruuvi_outdoor_sensor();
  const std::vector<ruuvi_data_t>& readings        = ruuvi_readings();

  uint8_t yoffset = 1;
  u8g2.setFont(u8g2_font_helvR08_tf);
  yoffset += u8g2.getMaxCharHeight();
  time_t  now                    = time(nullptr);
  float   temperature_readings[] = {0.0, 0.0};
  float   humidity_readings[]    = {0.0, 0.0};
  uint8_t number_of_readings[]   = {0, 0};

  for (uint8_t i = 0; i < configuration.ruuvi.devices.size(); i++) {
    if (!sensor_is_live(i, now)) {
      continue;
    }
    if (outdoor_sensors[i]) {
      temperature_readings[1] += readings[i].temperature;
      humidity_readings[1] += readings[i].humidity;
      number_of_readings[1]++;
    } else {
      temperature_readings[0] += readings[i].temperature;
      humidity_readings[0] += readings[i].humidity;
      number_of_readings[0]++;
    }
  }

  for (uint8_t i = 0; i < 2; i++) {
    u8g2.setFont(font_segments_12x17);
    yoffset += u8g2.getMaxCharHeight() + 2;
    // "-12.3°C" is 8 characters + NUL with '°' taking two bytes in UTF-8, so
    // leave room for sign and two-digit values; snprintf() truncates rather than
    // overflowing.
    char    temperature_string[12];
    char    humidity_string[8];
    uint8_t xoffset = 0;
    if (number_of_readings[i] > 0) {
      float average_temperature = temperature_readings[i] / number_of_readings[i];
      float average_humidity    = humidity_readings[i] / number_of_readings[i];
      snprintf(temperature_string, sizeof(temperature_string), "%2.1f°C", average_temperature);
      snprintf(humidity_string, sizeof(humidity_string), "%3d%c", int(average_humidity), '%');
    } else {
      // No live sensor in this group. The 7-segment font has '-' but no letters.
      snprintf(temperature_string, sizeof(temperature_string), "--.-°C");
      snprintf(humidity_string, sizeof(humidity_string), "--%%");
    }

    u8g2.setFont((i == 0 ? u8g2_font_open_iconic_embedded_2x_t
                         : u8g2_font_open_iconic_thing_2x_t));
    u8g2.drawGlyph(xoffset, yoffset, (i == 0 ? 68 : 76));
    xoffset += u8g2.getMaxCharWidth() + 2;
    u8g2.setFont(font_segments_12x17);
    u8g2.drawUTF8(xoffset, yoffset, temperature_string);

    u8g2.setFont(font_segments_12x17);
    xoffset = u8g2.getUTF8Width(humidity_string);
    u8g2.drawUTF8(u8g2.getDisplayWidth() - xoffset - 1, yoffset,
                  humidity_string);
  }
}
