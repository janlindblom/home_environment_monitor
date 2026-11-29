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

// One icon per WiFiSignal rating, indexed by the enum. There is no dedicated
// glyph for UNUSABLE, so it shares the weakest-bars icon with BAD.
const uint16_t signal_strength[6] PROGMEM = {57890, 57889, 57888, 57888, 57887, 57887};

bool _wifi_ap_configured    = false;
bool _network_connected     = false;
bool _network_setup_running = false;

bool _bluetooth_scanning    = false;
bool _bluetooth_configured  = false;
bool _ble_advertisements    = false;
bool _bluetooth_configuring = false;

uint32_t comms_timer = 0;

WiFiMulti multi;

/**
 * Controls the wireless hardware state according to the current state of the
 * system.
 */
void control_wireless() {
  // network_time_ready() is true once the clock is set or once waiting for NTP
  // was given up, so an unreachable NTP server cannot keep the device stuck in
  // the WiFi phase forever.
  if (!_network_connected && !network_time_ready()) {
    Serial.println(F("No network connection, trying to connect."));
    connect_network();
  } else if (_network_connected && !network_time_ready()) {
    configure_network_time();
  } else if (network_time_ready() && _network_connected && !_bluetooth_configured) {
    Serial.println(F("Disabling WiFi to configure Bluetooth..."));
    disconnect_network();
  } else if (!_network_connected && network_time_ready() && !_bluetooth_configured) {
    Serial.println(F("Time is set and network disconnected, setting up Bluetooth..."));
    configure_bluetooth();
  }
}

//// WiFi section

/**
 * Connects to WiFi.
 */
void connect_network() {
  if (!configured() || _network_setup_running || WiFi.connected()) {
    return;
  }

  _network_setup_running = true;
  const Config& configuration = get_config();

  WiFi.setHostname("envmon");

  if (!_wifi_ap_configured) {
    if (configuration.networks.secondary.ssid.length() > 0) {
      Serial.print("Adding network: ");
      Serial.println(configuration.networks.secondary.ssid.c_str());
      if (multi.addAP(configuration.networks.secondary.ssid.c_str(),
                      configuration.networks.secondary.password.c_str())) {
        _wifi_ap_configured = true;
      } else {
        _wifi_ap_configured = false;
      }
    }
    if (configuration.networks.primary.ssid.length() > 0) {
      Serial.print("Adding network: ");
      Serial.println(configuration.networks.primary.ssid.c_str());
      if (multi.addAP(configuration.networks.primary.ssid.c_str(),
                      configuration.networks.primary.password.c_str())) {
        _wifi_ap_configured = true;
      } else {
        _wifi_ap_configured = false;
      }
    }
  }

  _network_connected     = (multi.run() == WL_CONNECTED);
  _network_setup_running = false;
}

/**
 * Disconnects from WiFi.
 */
void disconnect_network() {
  if (!_network_setup_running && _network_connected) {
    if (WiFi.disconnect(true) == WL_DISCONNECTED) {
      _network_connected = false;
    }
  }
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
  U8G2& u8g2 = get_display();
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
  return (_network_connected && WiFi.connected());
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
    U8G2& u8g2 = get_display();
    u8g2.setFont(u8g2_font_siji_t_6x10);
    u8g2.drawGlyph(u8g2.getDisplayWidth() - u8g2.getMaxCharWidth() - 1,
                   u8g2.getDisplayHeight() - 1, 57355);
  }
}

/**
 * Control the Bluetooth scanning state.
 */
void control_bluetooth_scanning() {
  if (!_network_connected && _bluetooth_configured) {
    // Scan for 10 seconds then sleep for 10 seconds
    if ((millis() - comms_timer) >= 10000) {
      if (_bluetooth_scanning) {
        ble_stop_scanning();
      } else {
        ble_start_scanning();
      }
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
  // BD_ADDR::getAddressString() hands back a pointer into a shared static buffer
  // (BTstack's bd_addr_to_str), so the sender address has to be copied before it
  // is compared with the configured addresses further down. A BD_ADDR string is
  // always 17 characters ("XX:XX:XX:XX:XX:XX"), so a fixed buffer is enough.
  char adv_addr[18];
  snprintf(adv_addr, sizeof(adv_addr), "%s", adv->getBdAddr()->getAddressString());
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

    // One lookup instead of a full Config copy per loop iteration and per use.
    const Config& configuration = get_config();
    for (size_t i = 0; i < configuration.ruuvi.devices.size(); i++) {
      // BD_ADDR's getters in BTstackLib are not const, so compare via a copy.
      BD_ADDR device_addr = configuration.ruuvi.devices[i].addr;
      if (!strcmp(adv_addr, device_addr.getAddressString())) {
        uint8_t data[LE_ADVERTISING_DATA_SIZE];
        memcpy(data, adv->getAdvData(), LE_ADVERTISING_DATA_SIZE);
        if ((data[0] != 0x11) && ((data[3] == 0x1B) && (data[4] == 0xFF) &&
                                  (data[5] == 0x99) && (data[6] == 0x04))) {
          time_t       now   = time(nullptr);
          ruuvi_data_t rdata = make_ruuvi_data(data);
          // Remember when the sensor was last heard from (used to leave silent
          // sensors out of the averages), but only log and run the forecast at
          // most every six minutes per sensor.
          bool log_reading = (ruuvi_reading_times()[i] == 0) || (difftime(now, ruuvi_reading_times()[i]) >= 360.0f);
          store_ruuvi_reading(i, rdata);
          store_ruuvi_reading_time(i, now);
          if (log_reading) {
            Serial.println(F("Saving reading..."));
            Serial.print(F("Logging Ruuvi device: "));
            Serial.println(configuration.ruuvi.devices[i].name.c_str());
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
