#pragma once
// Wi-Fi: join secrets::WIFI_SSID, or start the secrets::AP_SSID access point,
// then announce secrets::HOSTNAME over mDNS.  Prints the address to open.
void network_start();
// "http://<address>" to show on the screen (after network_start).
const char* network_url();
