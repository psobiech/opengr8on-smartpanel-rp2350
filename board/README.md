# Board support (vendored)

Copied from Waveshare's RP2350-Touch-LCD-4 demo package (December 2025 download), then changed:

- `waveshare_rp2350_touch_lcd_4.h` — Pico SDK board definition (`boards/`; BSD-3-Clause, Raspberry Pi), unmodified
- `bsp/` — from `libraries/bsp/`: ST7701 LCD init + PIO RGB scanout (`bsp_st7701`, `pio_rgb`,
  `bsp_dma_channel_irq`), GT911 touch, I2C, QMI8658 IMU (temperature, tap). Waveshare demo code; no
  licence statement in the files.

Local changes are marked `opengr8on:`:

- code the firmware never calls is removed (QMI8658 sensor reads, wake on motion, magnetometer / AE
  config; `pio_rgb` framebuffer / double buffer / transfer / PSRAM modes; unused helpers)
- `bsp_i2c`: bounded transfers with checked results
- `bsp_gt911`: touch / leave level setting, x mapping off-by-one, "no new report" is not "finger
  lifted", controller track id per point, `[gt911]` config diagnostics
- `bsp_qmi8658`: temperature read error (NAN), tap detection, accelerometer / gyroscope config only
- `bsp_dma_channel_irq`: a callback beyond the 13-entry table is refused
- `pio_rgb`: line table scan-out only (the DMA sends every row from its own address, fed by a
  second, control DMA channel), scan-out stop / restart
- `bsp_st7701`: line table scan-out only (no framebuffer)

Not copied: the SD card / FatFS library (the vendor BSP CMake links it; nothing here uses it), LVGL,
CST820 touch, RTC, CAN, battery and buzzer helpers (the buzzer is driven directly in `src/main.c`).
