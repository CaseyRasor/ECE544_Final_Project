#include "web.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "cnn.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_littlefs.h"
#include "esp_timer.h"
#include "ui.h"

namespace {

constexpr size_t kMaxImageBytes = kImgW * kImgH * 3;   // RGB888
uint8_t* g_pixels = nullptr;                             // PSRAM
uint8_t* g_cnn_in = nullptr;                             // 128x128 RGB (48 KB), PSRAM
char g_chunk[4096];
bool g_fs_ready = false;
unsigned g_image_count = 0;

const char* kClassNames[4] = {"bird", "cat", "dog", "horse"};

esp_err_t send_json_error(httpd_req_t* req, const char* status, const char* message) {
  char body[192];
  snprintf(body, sizeof(body), "{\"ok\":false,\"error\":\"%s\"}", message);
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, body);
}

// ---------------- static files ----------------

const char* content_type(const char* path) {
  const char* ext = strrchr(path, '.');
  if (!ext) return "application/octet-stream";
  if (!strcmp(ext, ".html")) return "text/html";
  if (!strcmp(ext, ".js")) return "text/javascript";
  if (!strcmp(ext, ".css")) return "text/css";
  if (!strcmp(ext, ".svg")) return "image/svg+xml";
  if (!strcmp(ext, ".png")) return "image/png";
  if (!strcmp(ext, ".ico")) return "image/x-icon";
  return "application/octet-stream";
}

esp_err_t get_file(httpd_req_t* req) {
  if (!g_fs_ready) {
    httpd_resp_set_status(req, "503 Service Unavailable");
    return httpd_resp_sendstr(req, "Web page missing: build ../ESP32-image-uploader/web, then "
                                   "pio run -e esp32s3_cnn -t uploadfs");
  }
  char path[160];
  const char* uri = req->uri;
  const char* query = strchr(uri, '?');
  const size_t len = query ? size_t(query - uri) : strlen(uri);
  if (len == 1) snprintf(path, sizeof(path), "/littlefs/index.html");
  else if (len < 120 && !memmem(uri, len, "..", 2)) snprintf(path, sizeof(path), "/littlefs%.*s", int(len), uri);
  else return httpd_resp_send_404(req);

  FILE* f = fopen(path, "rb");
  if (!f) return httpd_resp_send_404(req);
  httpd_resp_set_type(req, content_type(path));
  if (strncmp(uri, "/assets/", 8) == 0)
    httpd_resp_set_hdr(req, "Cache-Control", "max-age=31536000, immutable");
  size_t n;
  while ((n = fread(g_chunk, 1, sizeof(g_chunk), f)) > 0) {
    if (httpd_resp_send_chunk(req, g_chunk, n) != ESP_OK) { fclose(f); return ESP_FAIL; }
  }
  fclose(f);
  return httpd_resp_send_chunk(req, nullptr, 0);
}

esp_err_t get_status(httpd_req_t* req) {
  // "fpgaReady" keeps the uploader's page happy; there is no FPGA here.
  char body[256];
  snprintf(body, sizeof(body),
           "{\"fpgaReady\":true,\"device\":\"esp32s3-cnn\",\"kernels\":\"%s\",\"weights\":\"%s\","
           "\"width\":%d,\"height\":%d,\"uploadDepths\":[16,24]}",
           cnn_kernels(), cnn_model_location(), kImgW, kImgH);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, body);
}

// ---------------- image upload ----------------

int query_int(httpd_req_t* req, const char* key, int fallback) {
  char query[128], value[16];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) return fallback;
  if (httpd_query_key_value(query, key, value, sizeof(value)) != ESP_OK) return fallback;
  char* end;
  const long v = strtol(value, &end, 10);
  return (*end == '\0') ? int(v) : fallback;
}

// The body is multipart/form-data with one part, "image": part headers, a
// blank line, the raw pixels, then the closing boundary.  Copy exactly
// `expected` pixel bytes after the part headers; drain the rest.
bool receive_pixels(httpd_req_t* req, size_t expected, size_t& got, const char*& error) {
  size_t remaining = req->content_len;
  char header[1024];
  size_t header_len = 0;
  bool in_data = false;
  got = 0;
  while (remaining > 0) {
    const int n = httpd_req_recv(req, g_chunk, remaining < sizeof(g_chunk) ? remaining : sizeof(g_chunk));
    if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
    if (n <= 0) { error = "Upload interrupted."; return false; }
    remaining -= n;
    const char* p = g_chunk;
    size_t left = n;
    if (!in_data) {
      // Collect the part headers until the blank line.
      const size_t take = left < sizeof(header) - 1 - header_len ? left : sizeof(header) - 1 - header_len;
      memcpy(header + header_len, p, take);
      header_len += take;
      header[header_len] = '\0';
      char* end = strstr(header, "\r\n\r\n");
      if (!end) {
        if (header_len >= sizeof(header) - 1) { error = "Malformed upload."; return false; }
        continue;
      }
      if (!strstr(header, "name=\"image\"")) { error = "Expected one file field named image."; return false; }
      const size_t used = size_t(end + 4 - header);         // header bytes incl. blank line
      const size_t from_this_chunk = used - (header_len - take);
      p += from_this_chunk;
      left -= from_this_chunk;
      in_data = true;
    }
    if (got < expected && left > 0) {
      const size_t copy = left < expected - got ? left : expected - got;
      memcpy(g_pixels + got, p, copy);
      got += copy;
    }
  }
  if (got != expected) { error = "Incomplete image. Expected exactly 320x320 raw pixels."; return false; }
  return true;
}

esp_err_t post_image(httpd_req_t* req) {
  const int depth = query_int(req, "depth", 0);
  const int animal = query_int(req, "animal", -1);
  if ((depth != 16 && depth != 24) || animal < 0 || animal > 3)
    return send_json_error(req, "400 Bad Request", "Expected depth=16 or 24 and animal=0..3.");
  if (!g_pixels || !g_cnn_in) return send_json_error(req, "503 Service Unavailable", "No image buffer (PSRAM).");

  const size_t expected = size_t(kImgW) * kImgH * depth / 8;
  const unsigned index = g_image_count++;
  printf("[img %u] receiving %u bytes over HTTP (expected %s)...\n", index, unsigned(expected),
         kClassNames[animal]);
  ui_image_start(index, animal);
  // Timing starts after the panels are drawn (the FPGA app also draws them
  // before it tells the ESP32 to send); the body is still arriving.
  const int64_t t_start = esp_timer_get_time();
  size_t got = 0;
  const char* error = nullptr;
  if (!receive_pixels(req, expected, got, error)) {
    printf("[img %u] %s (%u bytes)\n", index, error, unsigned(got));
    ui_error(error);
    return send_json_error(req, "400 Bad Request", error);
  }
  const int64_t t_rx = esp_timer_get_time();

  cnn_downscale(g_pixels, depth, g_cnn_in);
  const int64_t t_down = esp_timer_get_time();

  CnnResult r;
  if (!cnn_classify(g_cnn_in, r)) {
    ui_error("CNN failed");
    return send_json_error(req, "500 Internal Server Error", "CNN failed.");
  }
  const int64_t t_done = esp_timer_get_time();

  // Then the screen: the image, then the result (timed separately).
  ui_image(g_pixels, depth);
  const int64_t t_image = esp_timer_get_time();

  // Matched to the FPGA app: its "receive" starts with the whole image already
  // in the uploader ESP32's memory (the Wi-Fi upload is not counted) and ends
  // with the 128x128 CNN input loaded.  Here the image is in memory once the
  // Wi-Fi upload ends, so the equivalent is downscale + input LUT.  The Wi-Fi
  // time is printed separately and not part of "classified in".
  const double wifi_ms = (t_rx - t_start) / 1000.0, down_ms = (t_down - t_rx) / 1000.0;
  const double lut_ms = r.lut_us / 1000.0, cnn_ms = r.invoke_us / 1000.0;
  const double rx_ms = down_ms + lut_ms;
  const double total_ms = rx_ms + cnn_ms;
  const char* verdict = (r.cls == animal) ? "PASS" : "FAIL";
  printf("[img %u] Wi-Fi upload: %u bytes in %.1f ms (not counted, as on the FPGA system)\n",
         index, unsigned(got), wifi_ms);
  printf("[img %u] %s (expected %s) %s: classified in %.1f ms = receive %.2f (downscale %.2f "
         "+ input LUT %.2f) + CNN %.1f ms\n",
         index, cnn_class_name(r.cls), kClassNames[animal], verdict, total_ms, rx_ms, down_ms,
         lut_ms, cnn_ms);
  ui_result(r.cls, animal, total_ms, rx_ms, cnn_ms, r.scores);
  const int64_t t_shown = esp_timer_get_time();
  const double image_ms = (t_image - t_done) / 1000.0, result_ms = (t_shown - t_image) / 1000.0;
  printf("          scores %d %d %d %d, CNN %lu cycles at %d MHz (%s, %s)\n",
         r.scores[0], r.scores[1], r.scores[2], r.scores[3], (unsigned long)r.invoke_cycles,
         CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, cnn_kernels(), cnn_model_location());
  printf("          result on screen at %.1f ms after the upload (classified + LCD image %.1f + "
         "result drawing %.1f ms)\n",
         (t_shown - t_rx) / 1000.0, image_ms, result_ms);

  char body[512];
  snprintf(body, sizeof(body),
           "{\"ok\":true,\"spiBytes\":%u,\"spiDepth\":%d,\"crcVerified\":true,"
           "\"class\":\"%s\",\"expected\":\"%s\",\"pass\":%s,\"scores\":[%d,%d,%d,%d],"
           "\"receiveMs\":%.2f,\"wifiMs\":%.1f,\"downscaleMs\":%.2f,\"lutMs\":%.2f,\"cnnMs\":%.2f,"
           "\"cnnCycles\":%lu,\"totalMs\":%.1f,\"lcdImageMs\":%.1f,\"resultMs\":%.1f,"
           "\"kernels\":\"%s\",\"weights\":\"%s\"}",
           unsigned(got), depth, cnn_class_name(r.cls), kClassNames[animal],
           r.cls == animal ? "true" : "false", r.scores[0], r.scores[1], r.scores[2], r.scores[3],
           rx_ms, wifi_ms, down_ms, lut_ms, cnn_ms, (unsigned long)r.invoke_cycles, total_ms,
           image_ms, result_ms, cnn_kernels(), cnn_model_location());
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, body);
}

}  // namespace

void web_start() {
  esp_vfs_littlefs_conf_t fs = {};
  fs.base_path = "/littlefs";
  fs.partition_label = "spiffs";
  fs.format_if_mount_failed = false;
  g_fs_ready = esp_vfs_littlefs_register(&fs) == ESP_OK;
  if (!g_fs_ready) printf("LittleFS: web page not found (upload it with -t uploadfs)\n");

  g_pixels = static_cast<uint8_t*>(heap_caps_malloc(kMaxImageBytes, MALLOC_CAP_SPIRAM));
  g_cnn_in = static_cast<uint8_t*>(heap_caps_malloc(kCnnInputBytes, MALLOC_CAP_SPIRAM));

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.core_id = 1;                    // with the CNN; Wi-Fi/TCP stay on core 0
  cfg.stack_size = 12288;             // Invoke() and the downscale run in this task
  cfg.task_priority = 5;
  cfg.uri_match_fn = httpd_uri_match_wildcard;
  cfg.lru_purge_enable = true;
  cfg.recv_wait_timeout = 10;
  httpd_handle_t server = nullptr;
  const esp_err_t err = httpd_start(&server, &cfg);
  if (err != ESP_OK) {
    printf("HTTP server failed to start: %s (internal RAM free %u)\n", esp_err_to_name(err),
           unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
    return;
  }
  const httpd_uri_t status = {.uri = "/api/status", .method = HTTP_GET, .handler = get_status, .user_ctx = nullptr};
  const httpd_uri_t image = {.uri = "/api/image", .method = HTTP_POST, .handler = post_image, .user_ctx = nullptr};
  const httpd_uri_t files = {.uri = "/*", .method = HTTP_GET, .handler = get_file, .user_ctx = nullptr};
  httpd_register_uri_handler(server, &status);
  httpd_register_uri_handler(server, &image);
  httpd_register_uri_handler(server, &files);
}
