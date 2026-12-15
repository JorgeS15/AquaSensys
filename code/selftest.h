#ifndef SELFTEST_H
#define SELFTEST_H

#include <ESPAsyncWebServer.h>

// Self-test page, built into the firmware so it works with no SD card, no
// WiFi configured and nothing wired: firmware version, MAC, chip, network,
// SD card, the eight ADC channels and the flow input, refreshed every 2 s.
//   /selftest       the page (also what / shows when the SD card has no index.html)
//   /api/selftest   the same data as JSON
void setupSelfTestRoutes(AsyncWebServer& server);

// Sends the page; used by / when index.html is missing.
void sendSelfTestPage(AsyncWebServerRequest* request);

#endif // SELFTEST_H
