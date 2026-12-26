#include <Arduino.h>

// UART Bridge: PC (COM5 / USB-CDC) <-> ESP-01S (GPIO4=RX, GPIO5=TX)
static const int BRIDGE_RX_PIN = 4;
static const int BRIDGE_TX_PIN = 5;
static const unsigned long BRIDGE_BAUD = 115200;

void setup() {
  Serial.setRxBufferSize(4096);
  Serial.begin(BRIDGE_BAUD);
  pinMode(BRIDGE_RX_PIN, INPUT_PULLUP);
  Serial1.setRxBufferSize(4096);
  Serial1.begin(BRIDGE_BAUD, SERIAL_8N1, BRIDGE_RX_PIN, BRIDGE_TX_PIN);
}

void loop() {
  uint8_t buf[512];
  int n = Serial.available();
  if (n > 0) {
    if (n > (int)sizeof(buf)) n = sizeof(buf);
    int r = Serial.readBytes(buf, n);
    if (r > 0) Serial1.write(buf, r);
  }
  n = Serial1.available();
  if (n > 0) {
    if (n > (int)sizeof(buf)) n = sizeof(buf);
    int r = Serial1.readBytes(buf, n);
    if (r > 0) Serial.write(buf, r);
  }
}
