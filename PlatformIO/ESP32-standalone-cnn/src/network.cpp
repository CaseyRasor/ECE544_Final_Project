#include "network.h"

#include <cstdio>
#include <cstring>

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "mdns.h"
#include "nvs_flash.h"

#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "secrets.example.h"
#endif

namespace {

constexpr EventBits_t kConnected = BIT0, kFailed = BIT1;
constexpr int kRetries = 5;
EventGroupHandle_t g_events;
int g_retries = 0;
esp_ip4_addr_t g_ip;
char g_url[64] = "(no network)";

void on_event(void*, esp_event_base_t base, int32_t id, void* data) {
  if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
    esp_wifi_connect();
  } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
    if (++g_retries <= kRetries) esp_wifi_connect();
    else xEventGroupSetBits(g_events, kFailed);
  } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
    g_ip = static_cast<ip_event_got_ip_t*>(data)->ip_info.ip;
    g_retries = 0;
    xEventGroupSetBits(g_events, kConnected);
  }
}

bool join_network() {
  if (strlen(secrets::WIFI_SSID) == 0) return false;
  wifi_config_t cfg = {};
  strncpy(reinterpret_cast<char*>(cfg.sta.ssid), secrets::WIFI_SSID, sizeof(cfg.sta.ssid));
  strncpy(reinterpret_cast<char*>(cfg.sta.password), secrets::WIFI_PASSWORD, sizeof(cfg.sta.password));
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
  ESP_ERROR_CHECK(esp_wifi_start());
  printf("Wi-Fi: joining %s...\n", secrets::WIFI_SSID);
  const EventBits_t bits = xEventGroupWaitBits(g_events, kConnected | kFailed, pdFALSE, pdFALSE,
                                               pdMS_TO_TICKS(15000));
  if (bits & kConnected) {
    printf("Wi-Fi: open http://" IPSTR " or http://%s.local\n", IP2STR(&g_ip), secrets::HOSTNAME);
    snprintf(g_url, sizeof(g_url), IPSTR "  %s.local", IP2STR(&g_ip), secrets::HOSTNAME);
    return true;
  }
  printf("Wi-Fi: could not join %s\n", secrets::WIFI_SSID);
  esp_wifi_stop();
  return false;
}

void start_access_point() {
  wifi_config_t cfg = {};
  strncpy(reinterpret_cast<char*>(cfg.ap.ssid), secrets::AP_SSID, sizeof(cfg.ap.ssid));
  strncpy(reinterpret_cast<char*>(cfg.ap.password), secrets::AP_PASSWORD, sizeof(cfg.ap.password));
  cfg.ap.ssid_len = strlen(secrets::AP_SSID);
  cfg.ap.channel = 6;
  cfg.ap.max_connection = 4;
  cfg.ap.authmode = WIFI_AUTH_WPA2_PSK;
  ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &cfg));
  ESP_ERROR_CHECK(esp_wifi_start());
  printf("Wi-Fi: join %s (password %s), then open http://192.168.4.1 or http://%s.local\n",
         secrets::AP_SSID, secrets::AP_PASSWORD, secrets::HOSTNAME);
  snprintf(g_url, sizeof(g_url), "%s  192.168.4.1", secrets::AP_SSID);
}

}  // namespace

const char* network_url() { return g_url; }

void network_start() {
  esp_err_t err = nvs_flash_init();
  if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
    ESP_ERROR_CHECK(nvs_flash_erase());
    err = nvs_flash_init();
  }
  ESP_ERROR_CHECK(err);
  ESP_ERROR_CHECK(esp_netif_init());
  ESP_ERROR_CHECK(esp_event_loop_create_default());
  esp_netif_t* sta = esp_netif_create_default_wifi_sta();
  esp_netif_create_default_wifi_ap();
  esp_netif_set_hostname(sta, secrets::HOSTNAME);

  g_events = xEventGroupCreate();
  wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&init));
  ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, nullptr));
  ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, nullptr));
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  // Full speed while measuring: no modem sleep between packets.
  if (!join_network()) start_access_point();
  esp_wifi_set_ps(WIFI_PS_NONE);

  if (mdns_init() == ESP_OK) {
    mdns_hostname_set(secrets::HOSTNAME);
    mdns_service_add(nullptr, "_http", "_tcp", 80, nullptr, 0);
  }
}
