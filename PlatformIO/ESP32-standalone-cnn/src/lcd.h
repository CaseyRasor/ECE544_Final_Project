// ILI9488 320x480 SPI LCD, portrait, 18-bit colour (the only colour format the
// ILI9488 accepts over SPI: 3 bytes per pixel, top 6 bits of each used).
#pragma once
#include <cstddef>
#include <cstdint>

// Wiring (ESP32-S3 DevKitC-1 left header; MISO/SDO and touch not connected).
#define LCD_PIN_SCK   4
#define LCD_PIN_MOSI  5
#define LCD_PIN_CS    6
#define LCD_PIN_DC    7
#define LCD_PIN_RST   15
#define LCD_PIN_BL    16
// Write clock.  The ILI9488 datasheet allows less, but most modules run at
// 40 MHz; lower it if the picture shows noise.  (These pins go through the
// GPIO matrix, which also limits SPI to 40 MHz here.)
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
