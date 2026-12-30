#pragma once

// FREENOVE FNK0114S 4.0-inch display configuration.
// 320x480 ST7796 SPI panel, XPT2046 resistive touch controller.
#define ST7796_DRIVER

// Fonts used by the Love Link interface.
#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define TFT_WIDTH  320
#define TFT_HEIGHT 480

#define USE_HSPI_PORT
#define TFT_MISO 12
#define TFT_MOSI 13
#define TFT_SCLK 14
#define TFT_CS   15
#define TFT_DC    2
#define TFT_RST  -1
#define TFT_BL   27
#define TOUCH_CS 33

// Start conservatively. Increase SPI_FREQUENCY to 80000000 only after the
// panel is stable; 2.5 MHz is the touch-controller bus speed.
#define SPI_FREQUENCY       40000000
#define SPI_READ_FREQUENCY  20000000
#define SPI_TOUCH_FREQUENCY  2500000
