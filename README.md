# HU-061 BambuMQTT — Màn hình theo dõi máy in Bambu Lab

Port từ [Longg249/bambu_MQTT](https://github.com/Longg249/bambu_MQTT) sang bộ kit đồng hồ **HU-061 (ESP-01S / ESP8266EX + OLED 0.96" SSD1306)** để hiển thị trực tiếp trạng thái in Bambu Lab qua **LAN** hoặc **Bambu Cloud** (TLS cổng `8883`).

## Tính năng
- **Hiển thị OLED 128×64 (2 màu vàng/xanh)**:
  - Header vàng: Logo Bambu Lab, trạng thái (`PRINTING` / `PAUSE` / `DONE` / `IDLE`), phần trăm `%` và thanh tiến trình.
  - Thân xanh: **`LAYER`** (`hiện_tại / tổng`), **`LEFT`** (thời gian còn lại `Xh Ym`), nhiệt độ đầu in (`N:`) / bàn nhiệt (`B:`), cột sóng Wi-Fi 4 vạch.
- **Kết nối kép LAN & Cloud**:
  - **LAN**: `<IP_máy_in>:8883`, user `bblp`, Access Code 8 ký tự.
  - **Cloud**: `us.mqtt.bambulab.com:8883` (Global) hoặc `cn.mqtt.bambulab.com:8883` (China), hỗ trợ token dài tới 511 ký tự.
- **Cấu hình không dây & Tự động khôi phục**:
  - Lần đầu (hoặc khi mất kết nối Wi-Fi/MQTT quá 15 giây) tự phát Wi-Fi **`HU061-Bambu`** (`192.168.4.1`).
  - Xem log trực tiếp tại `/debug` và nạp firmware OTA qua Wi-Fi tại `/update`.

## Minh họa vỏ in 3D & lắp ráp

Bộ vỏ gồm **thân vỏ**, **nắp sau** và **đế nghiêng `18°` để bàn** (in phẳng không cần support):

![Minh họa lắp ráp HU-061](assets/hu061_assembled.png)

![Các chi tiết in 3D](assets/hu061_case_preview.png)

- File in: [`case/hu061_case.stl`](case/hu061_case.stl) · [`case/hu061_case_plate.3mf`](case/hu061_case_plate.3mf)

## Sơ đồ chân HU-061 (ESP-01S)
| Chân ESP-01S | Chức năng trên HU-061 |
| :--- | :--- |
| `GPIO 0` (`IO0`) | OLED `SDA` *(kéo xuống `GND` khi nạp firmware)* |
| `GPIO 2` (`IO2`) | OLED `SCL` |
| `GPIO 3` (`RX`) | Nút `KEY1` *(nếu bản mạch nối về `GPIO3`)* |
| `3V3` / `EN` | `3.3V` |
| `GND` | `GND` |

## Nạp firmware
- Source: [`firmware/hu061_bambu_mqtt/hu061_bambu_mqtt.ino`](firmware/hu061_bambu_mqtt/hu061_bambu_mqtt.ino)
- Binary dựng sẵn (1MB Flash, `dout`): [`firmware/hu061_bambu_mqtt/hu061_bambu_mqtt.ino.bin`](firmware/hu061_bambu_mqtt/hu061_bambu_mqtt.ino.bin)

```bash
esptool --chip esp8266 --port COMx --baud 115200 write-flash --flash-mode dout --flash-size 1MB 0x0 firmware/hu061_bambu_mqtt/hu061_bambu_mqtt.ino.bin
```

*(Nếu chưa có mạch nạp USB-TTL, có thể dùng ESP32-S3 DevKit chạy [`tools/uart_bridge/uart_bridge.ino`](tools/uart_bridge/uart_bridge.ino) qua `GPIO 4/5` và thêm `--no-stub`.)*

## Lấy Bambu Cloud Token nhanh
Chạy script độc lập (Node.js) trên máy tính hoặc Termux Android để lấy `Host`, `User (u_...)` và `Token` dán vào `192.168.4.1`:

```bash
node tools/get_bambu_token.js
```
