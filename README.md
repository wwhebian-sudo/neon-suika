<!-- en-overview-added -->
> **English Overview** · *Full Chinese documentation is preserved below.*

# neon-suika

Neon Suika (watermelon merge) game firmware for **M5Stack CoreP4X (ESP32-P4)**.

- **Hardware / Platform**: M5Stack CoreP4X (ESP32-P4)
- **Author**: [Hebian (`wwhebian-sudo`)](https://github.com/wwhebian-sudo)

---

# NEON SUIKA · CoreP4X 合成大西瓜

CoreP4X 上的合成大西瓜：11 级水果、扫描线旋转椭圆造型、无滑动滚动物理（ω=v/r）、离屏双缓冲防闪烁、拖动投放、无 BGM；内置串口自检与截图命令（`test` / `overtest` / `step` / `drop` / `shot` / `px` / `finfo` / `raw`）。

## 硬件与编译
- M5Stack CoreP4X（ESP32-P4），Arduino 板卡包 `m5stack:esp32` ≥ 3.3.10-a

```bash
arduino-cli compile --fqbn m5stack:esp32:m5stack_corep4x suika
arduino-cli upload  --fqbn m5stack:esp32:m5stack_corep4x -p COM8 suika
```

## 许可
MIT，见 [LICENSE](LICENSE)。
