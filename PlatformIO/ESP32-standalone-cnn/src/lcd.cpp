#include "lcd.h"

#include <cstring>
#include <initializer_list>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "font8x16.h"

namespace {

// Pixel data goes out in DMA chunks of kChunkRows full-width rows; two buffers
// so the next chunk is converted while the previous one is being sent.
constexpr int kChunkRows = 4;          // 2 x 3.8 KB of internal DMA RAM
constexpr size_t kChunkBytes = size_t(kLcdW) * kChunkRows * 3;

spi_device_handle_t g_dev = nullptr;
uint8_t* g_buf[2] = {nullptr, nullptr};
int g_next = 0;          // buffer to fill next
int g_in_flight = 0;     // queued pixel transactions
spi_transaction_t g_trans[2];
bool g_ok = false;

void wait_all() {
  while (g_in_flight > 0) {
    spi_transaction_t* done;
    spi_device_get_trans_result(g_dev, &done, portMAX_DELAY);
    --g_in_flight;
  }
}

// Command byte (DC low) followed by its parameters (DC high), polled.
void command(uint8_t cmd, const uint8_t* data = nullptr, size_t len = 0) {
  wait_all();
  spi_transaction_t t = {};
  gpio_set_level(gpio_num_t(LCD_PIN_DC), 0);
  t.length = 8;
  t.tx_buffer = &cmd;
  spi_device_polling_transmit(g_dev, &t);
  if (len) {
    gpio_set_level(gpio_num_t(LCD_PIN_DC), 1);
    t = {};
    t.length = len * 8;
    t.tx_buffer = data;
    spi_device_polling_transmit(g_dev, &t);
  }
}

void command_list(uint8_t cmd, std::initializer_list<uint8_t> data) {
  uint8_t buf[16];
  size_t n = 0;
  for (uint8_t b : data) buf[n++] = b;
  command(cmd, buf, n);
}

// Set the drawing window and start RAMWR; pixel data follows with DC high.
void window(int x, int y, int w, int h) {
  const uint16_t x1 = x + w - 1, y1 = y + h - 1;
  const uint8_t ca[4] = {uint8_t(x >> 8), uint8_t(x), uint8_t(x1 >> 8), uint8_t(x1)};
  const uint8_t pa[4] = {uint8_t(y >> 8), uint8_t(y), uint8_t(y1 >> 8), uint8_t(y1)};
  command(0x2A, ca, 4);
  command(0x2B, pa, 4);
  command(0x2C);
  gpio_set_level(gpio_num_t(LCD_PIN_DC), 1);
}

// The buffer to fill next (waits until its previous transfer is done).
uint8_t* next_buffer() {
  if (g_in_flight == 2) {
    spi_transaction_t* done;
    spi_device_get_trans_result(g_dev, &done, portMAX_DELAY);
    --g_in_flight;
  }
  return g_buf[g_next];
}

// Queue `bytes` of the buffer returned by next_buffer() (DMA).
void send_buffer(size_t bytes) {
  spi_transaction_t& t = g_trans[g_next];
  t = {};
  t.length = bytes * 8;
  t.tx_buffer = g_buf[g_next];
  spi_device_queue_trans(g_dev, &t, portMAX_DELAY);
  ++g_in_flight;
  g_next ^= 1;
}

inline void put(uint8_t*& p, uint32_t c) {
  *p++ = uint8_t(c >> 16);
  *p++ = uint8_t(c >> 8);
  *p++ = uint8_t(c);
}

}  // namespace

bool lcd_init() {
  gpio_config_t io = {};
  io.pin_bit_mask = (1ULL << LCD_PIN_DC) | (1ULL << LCD_PIN_RST) | (1ULL << LCD_PIN_BL) |
                    (1ULL << SD_PIN_CS);
  io.mode = GPIO_MODE_OUTPUT;
  gpio_config(&io);
  gpio_set_level(gpio_num_t(SD_PIN_CS), 1);   // SD card off the shared bus
  gpio_set_level(gpio_num_t(LCD_PIN_BL), 0);

  spi_bus_config_t bus = {};
  bus.mosi_io_num = LCD_PIN_MOSI;
  bus.miso_io_num = LCD_PIN_MISO;
  bus.sclk_io_num = LCD_PIN_SCK;
  bus.quadwp_io_num = -1;
  bus.quadhd_io_num = -1;
  bus.max_transfer_sz = kChunkBytes;
  if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return false;
  spi_device_interface_config_t dev = {};
  dev.clock_speed_hz = LCD_SPI_HZ;
  dev.mode = 0;
  dev.spics_io_num = LCD_PIN_CS;
  dev.queue_size = 2;
  if (spi_bus_add_device(SPI2_HOST, &dev, &g_dev) != ESP_OK) return false;
  for (auto& b : g_buf) {
    b = static_cast<uint8_t*>(heap_caps_malloc(kChunkBytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL));
    if (!b) return false;
  }

  gpio_set_level(gpio_num_t(LCD_PIN_RST), 0);
  vTaskDelay(pdMS_TO_TICKS(10));
  gpio_set_level(gpio_num_t(LCD_PIN_RST), 1);
  vTaskDelay(pdMS_TO_TICKS(120));

  // ILI9488 power-up sequence (gamma and power values as used by common
  // ILI9488 SPI modules).
  command_list(0xE0, {0x00, 0x03, 0x09, 0x08, 0x16, 0x0A, 0x3F, 0x78, 0x4C, 0x09, 0x0A, 0x08,
                      0x16, 0x1A, 0x0F});                       // positive gamma
  command_list(0xE1, {0x00, 0x16, 0x19, 0x03, 0x0F, 0x05, 0x32, 0x45, 0x46, 0x04, 0x0E, 0x0D,
                      0x35, 0x37, 0x0F});                       // negative gamma
  command_list(0xC0, {0x17, 0x15});                             // power control 1
  command_list(0xC1, {0x41});                                   // power control 2
  command_list(0xC5, {0x00, 0x12, 0x80});                       // VCOM
  command_list(0x36, {LCD_MADCTL});                             // memory access control
  command_list(0x3A, {0x66});                                   // 18-bit pixels (SPI)
  command_list(0xB0, {0x00});                                   // interface mode
  command_list(0xB1, {0xA0});                                   // frame rate 60 Hz
  command_list(0xB4, {0x02});                                   // 2-dot inversion
  command_list(0xB6, {0x02, 0x02, 0x3B});                       // display function
  command_list(0xB7, {0xC6});                                   // entry mode
  command_list(0xF7, {0xA9, 0x51, 0x2C, 0x82});                 // adjust control 3
  command(0x11);                                                // sleep out
  vTaskDelay(pdMS_TO_TICKS(120));
  command(0x29);                                                // display on
  vTaskDelay(pdMS_TO_TICKS(25));

  g_ok = true;
  lcd_fill(0, 0, kLcdW, kLcdH, kBlack);
  gpio_set_level(gpio_num_t(LCD_PIN_BL), 1);
  return true;
}

bool lcd_ok() { return g_ok; }

void lcd_fill(int x, int y, int w, int h, uint32_t color) {
  if (!g_ok || w <= 0 || h <= 0) return;
  window(x, y, w, h);
  size_t left = size_t(w) * h;
  const size_t per_chunk = kChunkBytes / 3;
  while (left) {
    const size_t n = left < per_chunk ? left : per_chunk;
    uint8_t* p = next_buffer();
    for (size_t i = 0; i < n; ++i) put(p, color);
    send_buffer(n * 3);
    left -= n;
  }
  wait_all();
}

void lcd_text_box(int x, int y, int w, int h, const char* text, uint32_t fg, uint32_t bg, int scale) {
  if (!g_ok || w <= 0 || h <= 0) return;
  if (scale < 1) scale = 1;
  const int len = int(strlen(text));
  const int tw = 8 * scale * len, th = 16 * scale;
  const int tx = (w - tw) / 2, ty = (h - th) / 2;        // text origin inside the box
  window(x, y, w, h);
  const int rows_per_chunk = int(kChunkBytes / (size_t(w) * 3));
  for (int r0 = 0; r0 < h; r0 += rows_per_chunk) {
    const int rows = (h - r0 < rows_per_chunk) ? h - r0 : rows_per_chunk;
    uint8_t* p = next_buffer();
    for (int r = r0; r < r0 + rows; ++r) {
      const int gy = (r - ty) / scale;                    // glyph row, if inside the text
      const bool in_text_row = r >= ty && gy < 16;
      for (int c = 0; c < w; ++c) {
        uint32_t color = bg;
        if (in_text_row && c >= tx && c < tx + tw) {
          const int gx = (c - tx) / scale;
          const uint8_t ch = uint8_t(text[gx / 8]);
          if (font8x16[ch * 16 + gy] & (0x80 >> (gx % 8))) color = fg;
        }
        put(p, color);
      }
    }
    send_buffer(size_t(rows) * w * 3);
  }
  wait_all();
}

void lcd_image(int x, int y, const uint8_t* pixels, int depth, int width, int rows) {
  if (!g_ok || rows <= 0) return;
  window(x, y, width, rows);
  const int rows_per_chunk = int(kChunkBytes / (size_t(width) * 3));
  const size_t src_row = size_t(width) * (depth == 24 ? 3 : 2);
  for (int r0 = 0; r0 < rows; r0 += rows_per_chunk) {
    const int n = (rows - r0 < rows_per_chunk) ? rows - r0 : rows_per_chunk;
    uint8_t* p = next_buffer();
    const uint8_t* s = pixels + size_t(r0) * src_row;
    if (depth == 24) {
      memcpy(p, s, size_t(n) * src_row);                    // R, G, B already
    } else {
      for (int i = 0; i < n * width; ++i, s += 2) {
        const uint32_t px = (uint32_t(s[0]) << 8) | s[1];
        const uint32_t r5 = px >> 11, g6 = (px >> 5) & 0x3F, b5 = px & 0x1F;
        *p++ = uint8_t((r5 << 3) | (r5 >> 2));
        *p++ = uint8_t((g6 << 2) | (g6 >> 4));
        *p++ = uint8_t((b5 << 3) | (b5 >> 2));
      }
    }
    send_buffer(size_t(n) * width * 3);
  }
  wait_all();
}
