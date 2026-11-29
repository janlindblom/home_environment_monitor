// Copyright (c) 2023 Jan Lindblom (janlindblom@fastmail.fm)
//
// This software is released under the MIT License.
// https://opensource.org/licenses/MIT

#include "wireless.h"

#include <Arduino.h>
#include <BTstackLib.h>
#include <SPI.h>
#include <U8g2lib.h>
#include <WiFi.h>
#include <stdio.h>
#include <string.h>

#include <string>

#include "climate.h"
#include "common.h"
#include "configuration.h"
#include "forecast.h"
#include "network_time.h"
#include "ruuvi.h"

const uint16_t signal_strength[5] PROGMEM = {57890, 57889, 57888, 57888, 57887};

bool _wifi_ap_configured    = false;
bool _network_connected     = false;
bool _network_setup_running = false;

bool _bluetooth_scanning    = false;
bool _bluetooth_configured  = false;
bool _ble_advertisements    = false;
bool _bluetooth_configuring = false;

uint32_t comms_timer = 0;

namespace {

// Keep BLE active first so sensor advertisements arrive before WiFi is used.
// Later, WiFi is only brought up for a short NTP window.
constexpr uint32_t INITIAL_BLE_WINDOW_MS     = 30000UL;
constexpr uint32_t BLE_SCAN_TOGGLE_MS        = 10000UL;
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS   = 30000UL;
constexpr uint32_t WIFI_SYNC_WINDOW_MS       = 10000UL;
constexpr uint32_t WIFI_SYNC_TIMEOUT_MS      = 30000UL;
constexpr uint32_t WIFI_RESYNC_INTERVAL_MS   = 6UL * 60UL * 60UL * 1000UL;
constexpr uint32_t WIFI_RETRY_INTERVAL_MS    = 15UL * 60UL * 1000UL;

enum class WirelessPhase { BLUETOOTH, WIFI_CONNECTING, WIFI_SYNCING };

WirelessPhase _wireless_phase          = WirelessPhase::BLUETOOTH;
bool          _wireless_initialized    = false;
uint32_t      _next_wifi_attempt_at    = 0;
uint32_t      _wireless_phase_started  = 0;
uint32_t      _wifi_attempt_started_at = 0;
uint8_t       _next_wifi_candidate     = 0;

bool start_next_wifi_candidate() {
  Config configuration = get_config();

  while (_next_wifi_candidate < 2) {
    const uint8_t candidate = _next_wifi_candidate++;
    const network_section_entry_t& network =
        candidate == 0 ? configuration.networks.primary
                       : configuration.networks.secondary;
    if (network.ssid.empty()) {
      continue;
    }

    Serial.print(F("Connecting to WiFi network: "));
    Serial.println(network.ssid.c_str());
    const char* password =
        (network.password.empty() ? nullptr : network.password.c_str());
    WiFi.beginNoBlock(network.ssid.c_str(), password);
    _wifi_attempt_started_at = millis();
    _network_setup_running   = true;
    _network_connected       = WiFi.connected();
    return true;
  }

  _network_setup_running = false;
  return false;
}

void begin_bluetooth_phase(uint32_t next_wifi_delay_ms) {
  _wireless_phase       = WirelessPhase::BLUETOOTH;
  _network_connected    = false;
  _next_wifi_attempt_at = millis() + next_wifi_delay_ms;
  ble_start_scanning();
}

void begin_wifi_sync_phase() {
  _wireless_phase        = WirelessPhase::WIFI_SYNCING;
  _network_connected     = true;
  _network_setup_running = false;
  Serial.println(F("WiFi connected; starting NTP sync window."));
  begin_network_time_sync();
  _wireless_phase_started = millis();
}

void finish_wifi_phase(bool time_sync_window_completed) {
  disconnect_network();
  Serial.println(F("WiFi window ended; resuming BLE sensor scanning."));
  const uint32_t delay_ms = (time_sync_window_completed
                                 ? WIFI_RESYNC_INTERVAL_MS
                                 : WIFI_RETRY_INTERVAL_MS);
  begin_bluetooth_phase(delay_ms);
}

void begin_wifi_phase() {
  if (_bluetooth_scanning) {
    ble_stop_scanning();
  }

  _wireless_phase         = WirelessPhase::WIFI_CONNECTING;
  _wireless_phase_started = millis();
  _next_wifi_candidate    = 0;
  Serial.println(F("BLE paused; attempting WiFi for NTP."));
  connect_network();

  if (network_connected()) {
    begin_wifi_sync_phase();
  } else if (!_network_setup_running) {
    Serial.println(F("No WiFi networks are configured."));
    finish_wifi_phase(false);
  }
}

}  // namespace

/**
 * Controls WiFi/BLE radio use as a cooperative state machine. BLE is started
 * first, then paused while WiFi obtains NTP time, and restarted afterward.
 */
void control_wireless() {
  if (!configured()) {
    return;
  }

  if (!_bluetooth_configured) {
    configure_bluetooth();
  }
  if (!_bluetooth_configured) {
    return;
  }

  if (!_wireless_initialized) {
    _wireless_initialized = true;
    Serial.println(F("Starting with BLE sensor scanning."));
    begin_bluetooth_phase(INITIAL_BLE_WINDOW_MS);
    return;
  }

  const uint32_t now = millis();
  switch (_wireless_phase) {
    case WirelessPhase::BLUETOOTH:
      if (static_cast<int32_t>(now - _next_wifi_attempt_at) >= 0) {
        begin_wifi_phase();
      }
      break;

    case WirelessPhase::WIFI_CONNECTING:
      _network_connected = WiFi.connected();
      if (_network_connected) {
        begin_wifi_sync_phase();
      } else if (!_network_setup_running ||
                 (now - _wifi_attempt_started_at >=
                  WIFI_CONNECT_TIMEOUT_MS)) {
        Serial.println(F("WiFi connection attempt timed out."));
        disconnect_network();
        if (!start_next_wifi_candidate()) {
          Serial.println(F("All configured WiFi networks failed."));
          finish_wifi_phase(false);
        }
      }
      break;

    case WirelessPhase::WIFI_SYNCING:
      _network_connected = WiFi.connected();
      if (!_network_connected) {
        Serial.println(F("WiFi disconnected during NTP window."));
        disconnect_network();
        if (start_next_wifi_candidate()) {
          _wireless_phase = WirelessPhase::WIFI_CONNECTING;
        } else {
          finish_wifi_phase(false);
        }
        break;
      }

      configure_network_time();
      if ((network_time_set() &&
           (now - _wireless_phase_started >= WIFI_SYNC_WINDOW_MS)) ||
          (now - _wireless_phase_started >= WIFI_SYNC_TIMEOUT_MS)) {
        finish_wifi_phase(network_time_set());
      }
      break;
  }
}

//// WiFi section

/**
 * Starts a non-blocking connection attempt to the configured WiFi networks.
 */
void connect_network() {
  if (!configured() || _network_setup_running || WiFi.connected()) {
    return;
  }

  Config configuration = get_config();
  _wifi_ap_configured = !configuration.networks.primary.ssid.empty() ||
                        !configuration.networks.secondary.ssid.empty();
  _network_connected  = false;
  _next_wifi_candidate = 0;
  WiFi.setHostname("envmon");
  if (_wifi_ap_configured) {
    start_next_wifi_candidate();
  }
}

/**
 * Disconnects from WiFi without powering down the CYW43 radio; powering it off
 * also disables Bluetooth on Pico W.
 */
void disconnect_network() {
  WiFi.disconnect();
  _network_connected     = false;
  _network_setup_running = false;
}

/**
 * Rate the current WiFi signal from UNUSABLE to AMAZING.
 *
 * \param rssi the RSSI value for the connection
 */
uint8_t wifi_signal_rating(int rssi) {
  if (rssi >= -30) {
    return WiFiSignal::AMAZING;
  } else if (rssi >= -67) {
    return WiFiSignal::GREAT;
  } else if (rssi >= -70) {
    return WiFiSignal::GOOD;
  } else if (rssi >= -80) {
    return WiFiSignal::BAD;
  }
  return WiFiSignal::UNUSABLE;
}

/**
 * Show the current WiFi status on the OLED.
 */
void print_wifi_status() {
  U8G2 u8g2 = get_display();
  if (_network_connected) {
    u8g2.setFont(u8g2_font_siji_t_6x10);
    uint16_t signal_icon = signal_strength[wifi_signal_rating(WiFi.RSSI())];
    u8g2.drawGlyph(u8g2.getDisplayWidth() - u8g2.getMaxCharWidth() - 1,
                   u8g2.getDisplayHeight() - 1, signal_icon);
  }
  uint8_t icon_width = u8g2.getMaxCharWidth();
  if (!_bluetooth_configured && !_bluetooth_scanning &&
      !_bluetooth_configuring) {
    u8g2.setFont(u8g2_font_open_iconic_www_1x_t);
    u8g2.drawGlyph(
        u8g2.getDisplayWidth() - u8g2.getMaxCharWidth() - icon_width - 1,
        u8g2.getDisplayHeight() - 1, 72);
  }
}

bool wifi_ap_configured() {
  return _wifi_ap_configured;
}

bool network_connected() {
  _network_connected = WiFi.connected();
  return _network_connected;
}

bool network_disconnected() {
  return !network_connected();
}

bool network_setup_running() {
  return _network_setup_running;
}

//// Bluetooth section

/**
 * Configure the Bluetooth connection.
 */
void configure_bluetooth() {
  if (_bluetooth_configuring || _bluetooth_configured) {
    return;
  }

  Serial.println(F("Configuring Bluetooth..."));
  _bluetooth_configuring = true;
  BTstack.setBLEAdvertisementCallback(advertisementCallback);
  BTstack.setup();
  _bluetooth_configured  = true;
  _bluetooth_configuring = false;
  Serial.println(F("Bluetooth configured."));
}

/**
 * Show Bluetooth status on the OLED.
 */
void print_bluetooth_status() {
  if (_bluetooth_scanning && !_network_connected) {
    U8G2 u8g2 = get_display();
    u8g2.setFont(u8g2_font_siji_t_6x10);
    u8g2.drawGlyph(u8g2.getDisplayWidth() - u8g2.getMaxCharWidth() - 1,
                   u8g2.getDisplayHeight() - 1, 57355);
  }
}

/**
 * Control the Bluetooth scanning state.
 */
void control_bluetooth_scanning() {
  if ((_wireless_phase != WirelessPhase::BLUETOOTH) ||
      !_bluetooth_configured) {
    return;
  }

  // Scan for ten seconds, then pause for ten seconds to save power.
  if ((millis() - comms_timer) >= BLE_SCAN_TOGGLE_MS) {
    if (_bluetooth_scanning) {
      ble_stop_scanning();
    } else {
      ble_start_scanning();
    }
  }
}

/**
 * Start scanning for BLE devices.
 */
void ble_start_scanning() {
  comms_timer         = millis();
  _bluetooth_scanning = true;
  BTstack.bleStartScanning();
}

/**
 * Stop scanning for BLE devices.
 */
void ble_stop_scanning() {
  comms_timer = millis();
  BTstack.bleStopScanning();
  _bluetooth_scanning = false;
}

/**
 * Callback function for BLE Advertisements. Called when a devices is
 * discovered during BLE device scan.
 */
void advertisementCallback(BLEAdvertisement* adv) {
  // A Bluetooth address is 17 printable characters plus the trailing NUL.
  // Copy it into a fixed-size buffer; the old VLA was one byte too short.
  char adv_addr[18];
  snprintf(adv_addr, sizeof(adv_addr), "%s",
           adv->getBdAddr()->getAddressString());
  if (adv->isIBeacon()) {
    Serial.print("iBeacon found ");
    Serial.print(adv->getBdAddr()->getAddressString());
    Serial.print(", RSSI ");
    Serial.print(adv->getRssi());
    Serial.print(", UUID ");
    Serial.print(adv->getIBeaconUUID()->getUuidString());
    Serial.print(", MajorID ");
    Serial.print(adv->getIBeaconMajorID());
    Serial.print(", MinorID ");
    Serial.print(adv->getIBecaonMinorID());
    Serial.print(", Measured Power ");
    Serial.println(adv->getiBeaconMeasuredPower());
  } else {
    if (!configured() || !ruuvi_devices_configured()) {
      return;
    }

    for (size_t i = 0; i < get_config().ruuvi.devices.size(); i++) {
      if (!strcmp(adv_addr,
                  get_config().ruuvi.devices[i].addr.getAddressString())) {
        uint8_t data[LE_ADVERTISING_DATA_SIZE];
        memcpy(data, adv->getAdvData(), LE_ADVERTISING_DATA_SIZE);
        if ((data[0] != 0x11) && ((data[3] == 0x1B) && (data[4] == 0xFF) &&
                                  (data[5] == 0x99) && (data[6] == 0x04))) {
          time_t       now   = time(nullptr);
          ruuvi_data_t rdata = make_ruuvi_data(data);
          store_ruuvi_reading(i, rdata);
          if (network_time_set() &&
              ((ruuvi_reading_times()[i] == 0) ||
               difftime(now, ruuvi_reading_times()[i]) >= 360.0f)) {
            Serial.println(
                F("Six minutes since last logged reading, saving..."));
            store_ruuvi_reading_time(i, now);
            Serial.print(F("Logging Ruuvi device: "));
            Serial.println(get_config().ruuvi.devices[i].name.c_str());
            Serial.print(F("Current pressure trend: "));
            Serial.println(pressure_trend());
            Serial.print(F("Zambretti trend: "));
            Serial.println(current_trend(pressure_trend()).baro_trend);
            Serial.print(F("Zambretti indication: "));
            Serial.println(current_trend(pressure_trend()).indication);
            if (average_pressure() > 0) {
              zambretti_forecast f = get_forecast();
              Serial.print(F("Forecast: "));
              Serial.print(f.forecast);
              Serial.print(F(": "));
              Serial.println(f.description);
            }
          }
        }
      }
    }
  }
}

bool bluetooth_configured() {
  return _bluetooth_configured;
}

bool bluetooth_configuring() {
  return _bluetooth_configuring;
}

bool bluetooth_scanning() {
  return _bluetooth_scanning;
}
