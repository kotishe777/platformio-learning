/*
 * Module 4.6 hometask — ESP32-S3 helper for the STM32 ADC+DMA scope (framework Arduino, Core 3.x)
 * Bridge: UART1 RX GPIO18 <- STM32 PA2 (115200 8N1), every byte is copied to USB Serial
 * Test signal: GPIO5 gives a 1 kHz square wave (LEDC PWM) for STM32 PA1 via a 1 kOhm resistor
 * Type a number 0..100 and press Enter in the monitor to change the PWM duty in percent
 * No delay(): loop() only polls UART and USB
 */
#include <Arduino.h>

struct Config {
  static constexpr uint32_t usbBaud        = 115200;
  static constexpr uint32_t linkBaud       = 115200;  // must match STM32 USART2
  static constexpr int8_t   linkRxPin      = 18;      // <- STM32 PA2 (TX)
  static constexpr int8_t   linkTxPin      = 17;      // not wired, the UART driver needs a pin anyway
  static constexpr uint8_t  pwmPin         = 5;       // -> 1 kOhm -> STM32 PA1
  static constexpr uint32_t pwmHz          = 1000;
  static constexpr uint8_t  pwmBits        = 10;      // 10-bit duty: 0..1024
  static constexpr uint32_t pwmFullOn      = 1024;    // 100 % = pin stays HIGH
  static constexpr uint32_t defaultDutyPct = 50;
  static constexpr uint32_t vccMv          = 3300;    // HIGH level of the ESP32 pin
  static constexpr uint32_t serialWaitMs   = 3000;
  static constexpr size_t   chunkLen       = 64;      // bytes copied per loop() turn
  static constexpr size_t   cmdLen         = 4;       // "100" + '\0'
};

HardwareSerial linkUart(1);  // UART1 = the line from STM32

char   cmdBuf[Config::cmdLen];
size_t cmdPos = 0;

// Set the test PWM duty and print what the STM32 should show
void setDutyPercent(uint32_t pct) {
  ledcWrite(Config::pwmPin, pct * Config::pwmFullOn / 100);
  Serial.printf("[ESP32] test PWM %lu Hz, duty %lu %% -> expect Vavg ~ %lu mV on PA1\r\n",
                static_cast<unsigned long>(Config::pwmHz),
                static_cast<unsigned long>(pct),
                static_cast<unsigned long>(pct * Config::vccMv / 100));
}

// Copy everything that came from STM32 to the USB monitor
void forwardStm32ToUsb() {
  uint8_t chunk[Config::chunkLen];
  const size_t n = linkUart.read(chunk, sizeof(chunk));  // returns at once, may be 0
  if (n > 0) {
    Serial.write(chunk, n);
  }
}

// Read digits from the monitor; Enter applies the new duty
void handleUsbInput() {
  while (Serial.available() > 0) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\r' || c == '\n') {
      if (cmdPos > 0) {
        cmdBuf[cmdPos] = '\0';
        const long pct = strtol(cmdBuf, nullptr, 10);
        if (pct >= 0 && pct <= 100) {
          setDutyPercent(static_cast<uint32_t>(pct));
        } else {
          Serial.println("[ESP32] duty must be 0..100");
        }
        cmdPos = 0;
      }
    } else if (isdigit(static_cast<unsigned char>(c)) && cmdPos < Config::cmdLen - 1) {
      cmdBuf[cmdPos++] = c;
    }
  }
}

void setup() {
  Serial.begin(Config::usbBaud);
  const uint32_t startMs = millis();
  while (!Serial && millis() - startMs < Config::serialWaitMs) {
    // wait for the USB monitor, but not forever
  }

  linkUart.begin(Config::linkBaud, SERIAL_8N1, Config::linkRxPin, Config::linkTxPin);
  ledcAttach(Config::pwmPin, Config::pwmHz, Config::pwmBits);

  Serial.println("[ESP32] bridge ready: STM32 PA2 -> GPIO18 -> USB, test signal on GPIO5");
  setDutyPercent(Config::defaultDutyPct);
}

void loop() {
  forwardStm32ToUsb();
  handleUsbInput();
}
