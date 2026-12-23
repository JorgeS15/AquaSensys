/* MQTT and Home Assistant discovery: the topics and ids v3 used */
#pragma once
void mqtt_begin();
bool mqtt_connected();
void mqtt_publish_state();          // from the main loop, once a second
void mqtt_publish_update();         // when the update state changes
