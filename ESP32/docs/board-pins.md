# FNK0114S hardware reference

The selected FREENOVE product variant is `FNK0114S`, the classic ESP32 4.0-inch display. It is not the `FNK0104S` ESP32-S3 variant.

| Function | GPIO |
|---|---:|
| TFT SCLK | 14 |
| TFT MOSI | 13 |
| TFT MISO | 12 |
| TFT CS | 15 |
| TFT DC / RS | 2 |
| TFT reset | not separately connected (`-1`) |
| TFT backlight | 27 (active HIGH) |
| XPT2046 touch CS | 33 |
| Touch bus | shared with TFT HSPI |
| SD SCLK / MISO / MOSI / CS | 18 / 19 / 23 / 5 (not used by this firmware) |

Panel: ST7796, 320 x 480 pixels. Firmware uses landscape rotation 1 (480 x 320).

FREENOVE's 4-inch example uses these touch calibration values as a starting point:

```cpp
uint16_t calData[5] = {286, 3534, 283, 3600, 6};
```

The current firmware maps touch coordinates into landscape orientation following FREENOVE's 4-inch LVGL sample. If touch actions do not line up with the controls, run the official calibration sketch for the 3.2/3.5/4.0-inch boards.
