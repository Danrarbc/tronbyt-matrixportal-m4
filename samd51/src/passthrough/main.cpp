/*
 * USB <-> ESP32 UART bridge for flashing the AirLift ESP32 with esptool.
 *
 * On start it holds ESP32 GPIO0 low and pulses EN, so the ESP32 boots its ROM
 * serial bootloader, then copies bytes between USB (Serial) and the ESP32's
 * UART0 (Serial2) in both directions. Use esptool with
 * `--before no-reset --after no-reset` (esptool cannot toggle EN/GPIO0
 * through this bridge); see ../../README.md.
 *
 * Press the Matrix Portal's reset button to re-enter the bootloader for a
 * second attempt. Flash the main SAMD51 firmware afterwards to run the ESP32
 * application again (it boots the ESP32 with GPIO0 high).
 *
 * The onboard LED (pin 13) flickers on traffic.
 */

#include <Arduino.h>

static uint32_t currentBaud = 115200;
static uint32_t lastActivityMs = 0;

static void enterEspBootloader() {
  pinMode(SPIWIFI_SS, OUTPUT);
  digitalWrite(SPIWIFI_SS, HIGH);
  pinMode(ESP32_GPIO0, OUTPUT);
  pinMode(ESP32_RESETN, OUTPUT);
  digitalWrite(ESP32_GPIO0, LOW);  // strap: download mode
  digitalWrite(ESP32_RESETN, LOW);
  delay(100);
  digitalWrite(ESP32_RESETN, HIGH);
  delay(100);
  // Release GPIO0 so the ROM can use it; the strap is sampled at reset only.
  pinMode(ESP32_GPIO0, INPUT);
}

void setup() {
  pinMode(LED_BUILTIN, OUTPUT);
  Serial.begin(currentBaud);
  Serial2.begin(currentBaud);
  enterEspBootloader();
}

void loop() {
  // Follow the host's baud rate in case esptool is run with --baud.
  uint32_t baud = Serial.baud();
  if (baud != 0 && baud != currentBaud) {
    currentBaud = baud;
    Serial2.end();
    Serial2.begin(currentBaud);
  }

  uint8_t buf[256];
  int n = Serial.available();
  if (n > 0) {
    if (n > (int)sizeof(buf)) n = sizeof(buf);
    n = Serial.readBytes((char *)buf, n);
    Serial2.write(buf, n);
    lastActivityMs = millis();
  }
  n = Serial2.available();
  if (n > 0) {
    if (n > (int)sizeof(buf)) n = sizeof(buf);
    n = Serial2.readBytes((char *)buf, n);
    Serial.write(buf, n);
    lastActivityMs = millis();
  }
  digitalWrite(LED_BUILTIN, millis() - lastActivityMs < 50 ? HIGH : LOW);
}
