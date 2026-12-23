/* The web server: pages from the card, the API v3 had, and live events */
#pragma once
#include <ArduinoJson.h>
void web_begin();
bool web_has_listeners();
void web_event(const char *name, const JsonDocument &doc);  // from the main loop
