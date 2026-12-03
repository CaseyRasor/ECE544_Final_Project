// ESP32-S3 N16R8 standalone animal classifier: the FPGA system's CNN in software.
//
// Boot: CNN self-test (5 reference images, scores checked against the
// TFLite/FPGA reference, timed with the weights in flash and in PSRAM), then
// Wi-Fi and the web server.  Each uploaded image is received over HTTP,
// downscaled to 64x64 like the FPGA app does, classified with TensorFlow Lite
// Micro, and timed; the result goes to the serial console and back to the page.
#include <cstdio>

#include "cnn.h"
#include "esp_chip_info.h"
#include "esp_psram.h"
#include "network.h"
#include "sdkconfig.h"
#include "ui.h"
#include "web.h"

extern "C" void app_main() {
  esp_chip_info_t chip;
  esp_chip_info(&chip);
  printf("\n=== ESP32-S3 standalone CNN (same model as the FPGA accelerator) ===\n");
  printf("CPU %d cores at %d MHz, PSRAM %u KB, kernels: %s\n", chip.cores,
         CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, unsigned(esp_psram_get_size() / 1024), cnn_kernels());

  ui_init();
  if (!cnn_init()) printf("CNN self-test failed - classification disabled\n");
  network_start();
  web_start();
  char kernels[64];
  snprintf(kernels, sizeof(kernels), "%s, weights in %s", cnn_kernels(), cnn_model_location());
  ui_waiting(network_url(), cnn_selftest_summary(), kernels);
}
