#pragma once
// Used when include/secrets.h does not exist.  Copy this file to secrets.h
// (Git-ignored) and put your own network there.
namespace secrets {
// Join this network for up to 15 s; an empty SSID skips straight to the AP.
// The ESP32-S3 supports 2.4 GHz WPA2/WPA3-Personal networks only.
constexpr char WIFI_SSID[] = "";
constexpr char WIFI_PASSWORD[] = "";
// http://animal-cnn.local on either network (not every phone resolves .local).
constexpr char HOSTNAME[] = "animal-cnn";
// Fallback access point (password: at least 8 characters).
constexpr char AP_SSID[] = "ESP32-Animal-CNN";
constexpr char AP_PASSWORD[] = "animal320";
}
