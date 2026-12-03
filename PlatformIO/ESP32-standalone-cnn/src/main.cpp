// ESP32-S3 N16R8 standalone animal classifier: the FPGA system's CNN in software.
//
// Boot: CNN self-test (5 reference images, scores checked against the
// TFLite/FPGA reference, timed with the weights in flash and in PSRAM), then
// Wi-Fi and the web server.  Each uploaded image is received over HTTP,
// area-filtered to 128x128 like the FPGA does, classified with TensorFlow Lite
// Micro, and timed; the result goes to the serial console and back to the page.
#include <cstdio>

#include "cnn.h"
#include "esp_chip_info.h"
#include "esp_heap_caps.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "network.h"
#include "sdkconfig.h"
#include "test_link.h"
#include "ui.h"
#include "web.h"

namespace {

// The self-test runs on core 1, where the web server and the test link run
// every later inference, so ESP-NN's dual-core worker lands on core 0.
TaskHandle_t g_main_task = nullptr;
bool g_cnn_ok = false;

void cnn_init_task(void*) {
  g_cnn_ok = cnn_init();
  xTaskNotifyGive(g_main_task);
  vTaskSuspend(nullptr);          // app_main deletes it (and frees its stack)
}

bool cnn_init_on_core1() {
  g_main_task = xTaskGetCurrentTaskHandle();
  TaskHandle_t task = nullptr;
  // Stack in PSRAM: internal RAM is kept for the tensor arena and Wi-Fi, and
  // the self-test never writes flash (which is what rules out such stacks).
  if (xTaskCreatePinnedToCoreWithCaps(cnn_init_task, "cnn_init", 16384, nullptr, 5, &task, 1,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
    return cnn_init();
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
  while (eTaskGetState(task) != eSuspended) vTaskDelay(1);
  vTaskDeleteWithCaps(task);
  return g_cnn_ok;
}

}  // namespace

extern "C" void app_main() {
  test_link_init();     // console through the USB-Serial-JTAG driver
  esp_chip_info_t chip;
  esp_chip_info(&chip);
  printf("\n=== ESP32-S3 standalone CNN (same model as the FPGA accelerator) ===\n");
  printf("CPU %d cores at %d MHz, PSRAM %u KB, kernels: %s\n", chip.cores,
         CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, unsigned(esp_psram_get_size() / 1024), cnn_kernels());

  ui_init();
  if (!cnn_init_on_core1()) printf("CNN self-test failed - classification disabled\n");
  printf("Free internal RAM before Wi-Fi: %u KB (largest block %u KB)\n",
         unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
         unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024));
  network_start();
  web_start();
  test_link_start();
  printf("Free memory with Wi-Fi and the web server running: internal %u KB (minimum %u KB), "
         "PSRAM %u KB\n",
         unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
         unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024),
         unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));
  char kernels[96];
  snprintf(kernels, sizeof(kernels), "%s, %s", cnn_kernels(), cnn_model_location());
  ui_waiting(network_url(), cnn_selftest_summary(), kernels);
}
