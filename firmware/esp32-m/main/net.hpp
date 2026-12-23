/* Wi-Fi: the configured network, or an access point of its own without one */
#pragma once
#include <string>

struct NetState {
    bool ap = false;
    bool connected = false;
    std::string ssid, ip, mac, ap_ssid;
    int rssi = 0;
    int ap_clients = 0;
};

void net_begin();
bool net_connected();
uint32_t net_connected_for_ms();        // 0 = not connected
NetState net_state();
