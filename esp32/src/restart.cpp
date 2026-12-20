#include "restart.h"

#include <Arduino.h>

#include "link_slave.h"
#include "tbl_link.h"

void plannedRestart(const char *why) {
  Serial.printf("[boot] restarting: %s\n", why);
  Serial.flush();
  gLinkStatus.wifiState = TL_WIFI_RESTARTING;
  delay(700);
  ESP.restart();
  for (;;) {}
}
