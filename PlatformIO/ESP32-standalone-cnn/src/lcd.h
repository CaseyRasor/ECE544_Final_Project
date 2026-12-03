// ILI9488 320x480 SPI LCD, portrait, 18-bit colour (the only colour format the
// ILI9488 accepts over SPI: 3 bytes per pixel, top 6 bits of each used).
#pragma once
#include <cstddef>
#include <cstdint>

// Wiring (2026-12-02).  The module's SD card shares the SPI bus, so its CS
// is held high.  The touch controller (CTP_INT GPIO2, CTP_SDA GPIO5, CTP_RST
// GPIO6, CTP_SCL GPIO7) is wired but not used; those pins are left alone.
#define LCD_PIN_SCK   11
#define LCD_PIN_MOSI  12
#define LCD_PIN_MISO  9     // SPI_MISO; the firmware only writes
#define LCD_PIN_CS    21
#define LCD_PIN_DC    13    // LCD_RS
#define LCD_PIN_RST   14
#define LCD_PIN_BL    10    // LCD_LED
#define SD_PIN_CS     1     // SD card: kept deselected
// Write clock.  The ILI9488 datasheet allows less, but most modules run at
// 40 MHz; lower it if the picture shows noise.  (SCK on 11 and MOSI on 12 are
// swapped relative to the S3's IO_MUX SPI pins, so they go through the GPIO
// matrix, which also limits SPI to 40 MHz here.)
#define LCD_SPI_HZ    40000000
// MADCTL: 0x48 = column order flipped (MX) + BGR panel.  If red and blue are
// swapped, toggle 0x08; if the picture is mirrored, toggle 0x40.
#define LCD_MADCTL    0x48

constexpr int kLcdW = 320, kLcdH = 480;

// 0xRRGGBB
constexpr uint32_t kBlack = 0x000000, kWhite = 0xFFFFFF, kCyan = 0x00FFFF, kYellow = 0xFFFF00,
                   kGreen = 0x00FF00, kRed = 0xFF0000, kGrey = 0x808080;

bool lcd_init();
bool lcd_ok();
void lcd_fill(int x, int y, int w, int h, uint32_t color);
// Text centred in a box (the box is filled with bg first), 8x16 font x scale.
void lcd_text_box(int x, int y, int w, int h, const char* text, uint32_t fg, uint32_t bg, int scale);
// A 320-wide image of `rows` rows: RGB565 (high byte first) or RGB888.
void lcd_image(int x, int y, const uint8_t* pixels, int depth, int width, int rows);
