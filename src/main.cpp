/*
 * Module 4.3 hometask — I2C clock: DS1307 RTC + SSD1306 OLED 128x64 + optional DS18B20
 * Board: ESP32-S3 DevKitC-1 N16R8, framework Arduino, one I2C bus at 100 kHz (DS1307 maximum)
 * I2C: GPIO8 = SDA, GPIO9 = SCL; OLED 0x3C on 3V3; HW-111 (DS1307, 0x68) on a separate 5V supply
 * HW-111 pulls SDA/SCL to 5V via 3.3k: 2x10k in parallel from each line to GND give about 3.1V
 * DS18B20: DQ = GPIO4, 2x10k in parallel to 3V3; without the sensor the clock still works
 * Screen: date "Sat 14.02.2026", bold HH:MM + regular :SS, temperature, seconds progress bar
 * Set the clock: type "2026-02-14 15:33:59" in the Serial Monitor and press Enter
 */
#include <Arduino.h>
#include <DallasTemperature.h>
#include <OneWire.h>
#include <U8g2lib.h>
#include <Wire.h>

// All settings in one place
struct Config {
  static constexpr uint8_t  sdaPin         = 8;
  static constexpr uint8_t  sclPin         = 9;
  static constexpr uint8_t  oneWirePin     = 4;
  static constexpr uint32_t i2cHz          = 100000;  // DS1307 supports only 100 kHz
  static constexpr uint8_t  oledAddress    = 0x3C;    // 7-bit address
  static constexpr uint8_t  rtcAddress     = 0x68;    // 7-bit address
  static constexpr uint32_t rtcPollMs      = 200;     // read the RTC 5 times a second
  static constexpr uint32_t temperatureMs  = 10000;   // measure every 10 s: less self-heating
  static constexpr uint32_t serialWaitMs   = 3000;    // give the monitor time to open
};

// Date and time in normal decimal numbers (not BCD)
struct DateTime {
  uint16_t year;
  uint8_t  month;
  uint8_t  day;
  uint8_t  hour;
  uint8_t  minute;
  uint8_t  second;
};

// NotSet = the chip answers, but its oscillator is stopped or the date makes no sense
enum class RtcStatus : uint8_t { Ok, NoAnswer, NotSet };

// Full-buffer U8g2 driver: draw into RAM first, then send the whole picture at once
U8G2_SSD1306_128X64_NONAME_F_HW_I2C display(U8G2_R0, U8X8_PIN_NONE, Config::sclPin, Config::sdaPin);
OneWire           oneWire(Config::oneWirePin);
DallasTemperature temperatureSensor(&oneWire);

bool      displayReady      = false;
float     temperatureC      = DEVICE_DISCONNECTED_C;  // -127 means "no sensor"
uint32_t  lastRtcPollMs     = 0;
uint32_t  lastTemperatureMs = 0;
RtcStatus shownStatus       = RtcStatus::Ok;
int       shownSecond       = -1;  // -1 forces the first redraw

// ---------- Helpers ----------

// BCD keeps each decimal digit in 4 bits: 0x47 means 47, not 71
uint8_t bcdToDecimal(uint8_t bcd) {
  return (bcd >> 4) * 10 + (bcd & 0x0F);
}

uint8_t decimalToBcd(uint8_t value) {
  return ((value / 10) << 4) | (value % 10);
}

uint8_t daysInMonth(uint16_t year, uint8_t month) {
  static constexpr uint8_t days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  const bool leap = year % 4 == 0;  // enough for 2000..2099, the DS1307 range
  return month == 2 && leap ? 29 : days[month - 1];
}

bool isValid(const DateTime& t) {
  return t.year >= 2000 && t.year <= 2099 && t.month >= 1 && t.month <= 12 && t.day >= 1 &&
         t.day <= daysInMonth(t.year, t.month) && t.hour < 24 && t.minute < 60 && t.second < 60;
}

// Sakamoto's algorithm: 0 = Sunday ... 6 = Saturday
uint8_t dayOfWeek(const DateTime& t) {
  static constexpr uint8_t shift[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
  const uint16_t year = t.month < 3 ? t.year - 1 : t.year;
  return (year + year / 4 - year / 100 + year / 400 + shift[t.month - 1] + t.day) % 7;
}

// True if a device answers ACK at this address
bool isPresent(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

// ---------- DS1307: direct register access ----------

// Write-Then-Read: send register address 0x00, repeated START, then burst-read 7 registers
RtcStatus readTime(DateTime& t) {
  static constexpr uint8_t registerCount = 7;

  Wire.beginTransmission(Config::rtcAddress);
  Wire.write(static_cast<uint8_t>(0x00));
  if (Wire.endTransmission(false) != 0) {
    return RtcStatus::NoAnswer;
  }
  if (Wire.requestFrom(Config::rtcAddress, registerCount) != registerCount) {
    return RtcStatus::NoAnswer;
  }

  uint8_t raw[registerCount];
  for (uint8_t& value : raw) {
    value = Wire.read();  // auto-increment: 0x00, 0x01, ... 0x06
  }

  const bool clockHalted = raw[0] & 0x80;  // CH bit: 1 = oscillator stopped
  const bool mode12h     = raw[2] & 0x40;  // this program always writes 24-hour mode

  t.second = bcdToDecimal(raw[0] & 0x7F);
  t.minute = bcdToDecimal(raw[1] & 0x7F);
  t.hour   = bcdToDecimal(raw[2] & 0x3F);
  // raw[3] is the day of week; it is calculated from the date instead
  t.day    = bcdToDecimal(raw[4] & 0x3F);
  t.month  = bcdToDecimal(raw[5] & 0x1F);
  t.year   = 2000 + bcdToDecimal(raw[6]);

  return clockHalted || mode12h || !isValid(t) ? RtcStatus::NotSet : RtcStatus::Ok;
}

// Writes all 7 registers; CH = 0 in the seconds register starts the oscillator
bool writeTime(const DateTime& t) {
  Wire.beginTransmission(Config::rtcAddress);
  Wire.write(static_cast<uint8_t>(0x00));
  Wire.write(decimalToBcd(t.second));
  Wire.write(decimalToBcd(t.minute));
  Wire.write(decimalToBcd(t.hour));
  Wire.write(static_cast<uint8_t>(dayOfWeek(t) + 1));  // the register stores 1..7
  Wire.write(decimalToBcd(t.day));
  Wire.write(decimalToBcd(t.month));
  Wire.write(decimalToBcd(t.year - 2000));
  return Wire.endTransmission() == 0;
}

// ---------- Initialization ----------

void initDisplay() {
  displayReady = isPresent(Config::oledAddress);
  if (displayReady) {
    display.setI2CAddress(Config::oledAddress << 1);  // U8g2 wants the shifted 8-bit form
    display.setBusClock(Config::i2cHz);
    display.begin();
  }
  Serial.printf("OLED   0x%02X: %s\n", Config::oledAddress, displayReady ? "OK" : "NOT FOUND");
}

void initRtc() {
  Serial.printf("DS1307 0x%02X: %s\n", Config::rtcAddress,
                isPresent(Config::rtcAddress) ? "OK" : "NOT FOUND");
}

void initTemperature() {
  temperatureSensor.begin();
  temperatureSensor.setWaitForConversion(false);  // do not block for 750 ms
  temperatureSensor.requestTemperatures();
  lastTemperatureMs = millis();
  Serial.printf("DS18B20 sensors: %u\n", temperatureSensor.getDeviceCount());
}

// ---------- Display ----------

void drawCentered(const char* text, uint8_t y) {
  display.drawStr((display.getDisplayWidth() - display.getStrWidth(text)) / 2, y, text);
}

void drawClock(const DateTime& t) {
  static constexpr const char* dayNames[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  char text[24];

  // Date: EEE DD.MM.YYYY
  display.setFont(u8g2_font_helvR08_tf);
  snprintf(text, sizeof(text), "%s %02u.%02u.%04u", dayNames[dayOfWeek(t)], t.day, t.month, t.year);
  drawCentered(text, 9);

  // Time: HH:MM in a bold font, :SS in a regular one
  char seconds[8];
  snprintf(text, sizeof(text), "%02u:%02u", t.hour, t.minute);
  snprintf(seconds, sizeof(seconds), ":%02u", t.second);
  display.setFont(u8g2_font_helvB24_tn);
  const int boldWidth = display.getStrWidth(text);
  display.setFont(u8g2_font_helvR14_tn);
  const int x = (display.getDisplayWidth() - boldWidth - display.getStrWidth(seconds)) / 2;
  display.drawStr(x + boldWidth, 39, seconds);
  display.setFont(u8g2_font_helvB24_tn);
  display.drawStr(x, 39, text);

  // Temperature under the time, only when the sensor answers (\xb0 is the degree sign)
  if (temperatureC != DEVICE_DISCONNECTED_C) {
    display.setFont(u8g2_font_helvR08_tf);
    snprintf(text, sizeof(text), "%.1f \xb0" "C", temperatureC);
    drawCentered(text, 52);
  }

  // Seconds progress bar: 0 px at :00, full at :59
  display.drawFrame(3, 57, 122, 7);
  display.drawBox(5, 59, t.second * 2, 3);
}

void updateDisplay(RtcStatus status, const DateTime& t) {
  if (!displayReady) {
    return;
  }
  display.clearBuffer();
  if (status == RtcStatus::Ok) {
    drawClock(t);
  } else {
    display.setFont(u8g2_font_helvR08_tf);
    drawCentered(status == RtcStatus::NoAnswer ? "DS1307 not found" : "Clock is not set", 28);
    drawCentered(status == RtcStatus::NoAnswer ? "check 5V, GND, SDA, SCL" : "use Serial Monitor", 44);
  }
  display.sendBuffer();
}

// ---------- Periodic tasks ----------

// Read the previous result, then start the next conversion
void updateTemperature(uint32_t now) {
  if (now - lastTemperatureMs < Config::temperatureMs) {
    return;
  }
  lastTemperatureMs = now;
  temperatureC = temperatureSensor.getTempCByIndex(0);
  temperatureSensor.requestTemperatures();
}

void logTime(RtcStatus status, const DateTime& t) {
  if (status == RtcStatus::NoAnswer) {
    Serial.println("DS1307 does not answer (NACK)");
  } else if (status == RtcStatus::NotSet) {
    Serial.println("Clock is not set. Type: YYYY-MM-DD HH:MM:SS and press Enter");
  } else {
    Serial.printf("%02u.%02u.%04u %02u:%02u:%02u", t.day, t.month, t.year, t.hour, t.minute, t.second);
    if (temperatureC != DEVICE_DISCONNECTED_C) {
      Serial.printf("  %.1f C", temperatureC);
    }
    Serial.println();
  }
}

// Redraw only when the second or the RTC status has changed
void updateClock(uint32_t now) {
  if (now - lastRtcPollMs < Config::rtcPollMs) {
    return;
  }
  lastRtcPollMs = now;

  DateTime t{};
  const RtcStatus status = readTime(t);
  const int second = status == RtcStatus::Ok ? t.second : 0;
  if (status == shownStatus && second == shownSecond) {
    return;
  }
  shownStatus = status;
  shownSecond = second;
  updateDisplay(status, t);
  logTime(status, t);
}

void setTimeFromText(const char* text) {
  unsigned year, month, day, hour, minute, second;
  DateTime t{};
  if (sscanf(text, "%4u-%2u-%2u %2u:%2u:%2u", &year, &month, &day, &hour, &minute, &second) == 6) {
    t = {static_cast<uint16_t>(year),  static_cast<uint8_t>(month),  static_cast<uint8_t>(day),
         static_cast<uint8_t>(hour),   static_cast<uint8_t>(minute), static_cast<uint8_t>(second)};
  }
  if (!isValid(t)) {
    Serial.println("Wrong format. Example: 2026-02-14 15:33:59");
    return;
  }
  Serial.println(writeTime(t) ? "Time saved to DS1307" : "DS1307 write error");
}

// Collects characters until Enter; echoes them because the monitor does not
void handleSerial() {
  static char   line[24];
  static size_t length = 0;

  while (Serial.available() > 0) {
    const char symbol = Serial.read();
    if (symbol == '\r' || symbol == '\n') {
      if (length > 0) {
        line[length] = '\0';
        length = 0;
        Serial.println();
        setTimeFromText(line);
      }
    } else if ((symbol == '\b' || symbol == 0x7F) && length > 0) {
      --length;
      Serial.print("\b \b");
    } else if (symbol >= ' ' && symbol <= '~' && length < sizeof(line) - 1) {
      line[length++] = symbol;
      Serial.print(symbol);
    }
  }
}

void setup() {
  Serial.begin(115200);
  const uint32_t waitStart = millis();
  while (!Serial && millis() - waitStart < Config::serialWaitMs) {
    // wait for the monitor so the start-up report is not lost
  }
  Serial.println("\n=== Module 4.3: I2C clock ===");

  Wire.begin(Config::sdaPin, Config::sclPin, Config::i2cHz);
  initDisplay();
  initRtc();
  initTemperature();
}

void loop() {
  const uint32_t now = millis();
  handleSerial();
  updateTemperature(now);
  updateClock(now);
}
