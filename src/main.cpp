/*
 * Module 4.4 hometask — SPI BME280 added to the I2C clock (DS1307 + SSD1306)
 * Board: ESP32-S3 DevKitC-1 N16R8, framework Arduino, no delay(): millis() timers only
 * I2C 100 kHz: GPIO8 = SDA, GPIO9 = SCL; OLED 0x3C on 3V3; DS1307 0x68 on a separate 5V supply
 * SPI (FSPI IO_MUX pins), Mode 0, 1 MHz: GPIO12 = SCK, GPIO11 = MOSI, GPIO13 = MISO, GPIO10 = CS
 * BME280 (GY-BME280, 3V3 only): SCL->SCK, SDA->MOSI, SDO->MISO, CSB->CS; chip ID 0xD0 = 0x60
 * Screen: date, time, T / RH / P from BME280 (updated every second), seconds progress bar
 * Every value on the screen is duplicated once a second with ESP_LOGx (CORE_DEBUG_LEVEL=3)
 * Clock: if the RTC is not set, compile time is written once; or type "2026-02-14 15:33:59" + Enter
 */
#include <Adafruit_BME280.h>
#include <Arduino.h>
#include <SPI.h>
#include <U8g2lib.h>
#include <Wire.h>

// All settings in one place
struct Config {
  static constexpr uint8_t  sdaPin       = 8;
  static constexpr uint8_t  sclPin       = 9;
  static constexpr uint8_t  spiSckPin    = 12;       // FSPI default pins on ESP32-S3
  static constexpr uint8_t  spiMosiPin   = 11;
  static constexpr uint8_t  spiMisoPin   = 13;
  static constexpr uint8_t  bmeCsPin     = 10;
  static constexpr uint32_t spiHz        = 1000000;  // 1 MHz: safe on a breadboard
  static constexpr uint32_t i2cHz        = 100000;   // DS1307 supports only 100 kHz
  static constexpr uint8_t  oledAddress  = 0x3C;     // 7-bit address
  static constexpr uint8_t  rtcAddress   = 0x68;     // 7-bit address
  static constexpr uint32_t rtcPollMs    = 200;      // read the RTC 5 times a second
  static constexpr uint32_t bmePollMs    = 1000;     // task: at least once a second
  static constexpr uint32_t serialWaitMs = 3000;     // give the monitor time to open
};

// BME280 registers and expected values (datasheet, section 5.4)
struct Bme280Reg {
  static constexpr uint8_t chipId     = 0xD0;
  static constexpr uint8_t bme280Id   = 0x60;
  static constexpr uint8_t bmp280Id   = 0x58;  // look-alike without humidity
  static constexpr uint8_t spiReadBit = 0x80;  // in SPI, bit 7 = 1 means "read"
};

static const char* TAG = "HW4.4";  // tag shown in every log line

// Date and time in normal decimal numbers (not BCD)
struct DateTime {
  uint16_t year;
  uint8_t  month;
  uint8_t  day;
  uint8_t  hour;
  uint8_t  minute;
  uint8_t  second;
};

// One BME280 measurement; NAN means "no data"
struct Weather {
  float temperatureC = NAN;
  float humidity     = NAN;
  float pressureHpa  = NAN;
};

// NotSet = the chip answers, but its oscillator is stopped or the date makes no sense
enum class RtcStatus : uint8_t { Ok, NoAnswer, NotSet };

// What answered on the BME280 chip select line
enum class BmeStatus : uint8_t { Ok, NotFound, Bmp280 };

// Full-buffer U8g2 driver: draw into RAM first, then send the whole picture at once
U8G2_SSD1306_128X64_NONAME_F_HW_I2C display(U8G2_R0, U8X8_PIN_NONE, Config::sclPin, Config::sdaPin);
Adafruit_BME280 bme(Config::bmeCsPin, &SPI);  // SPI constructor: only CS is given

bool      displayReady   = false;
BmeStatus bmeStatus      = BmeStatus::NotFound;
Weather   weather;
uint32_t  lastRtcPollMs  = 0;
uint32_t  lastBmePollMs  = 0;
bool      weatherChanged = true;  // new BME280 data -> redraw even if the second is the same
RtcStatus shownStatus    = RtcStatus::Ok;
int       shownSecond    = -1;    // -1 forces the first redraw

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

// True if a device answers ACK at this I2C address
bool isPresent(uint8_t address) {
  Wire.beginTransmission(address);
  return Wire.endTransmission() == 0;
}

// ---------- DS1307: direct register access over I2C ----------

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

// __DATE__ = "Dec  8 2026", __TIME__ = "21:59:07": the moment this file was compiled
DateTime compileTime() {
  static constexpr const char* months = "JanFebMarAprMayJunJulAugSepOctNovDec";
  char     name[4] = {};
  unsigned day = 0, year = 0, hour = 0, minute = 0, second = 0;
  sscanf(__DATE__, "%3s %u %u", name, &day, &year);
  sscanf(__TIME__, "%u:%u:%u", &hour, &minute, &second);

  const char*   found = strstr(months, name);
  const uint8_t month = found != nullptr ? (found - months) / 3 + 1 : 0;
  return {static_cast<uint16_t>(year), month,                       static_cast<uint8_t>(day),
          static_cast<uint8_t>(hour),  static_cast<uint8_t>(minute), static_cast<uint8_t>(second)};
}

// Writes the compile time only when the RTC is not set, so restarts do not reset the clock
void setClockFromCompileTimeIfNeeded() {
  DateTime now{};
  if (readTime(now) != RtcStatus::NotSet) {
    return;
  }
  const DateTime built = compileTime();
  if (!isValid(built)) {
    ESP_LOGE(TAG, "Cannot parse compile time: %s %s", __DATE__, __TIME__);
    return;
  }
  if (writeTime(built)) {
    ESP_LOGW(TAG, "RTC was not set: loaded compile time %s %s", __DATE__, __TIME__);
  } else {
    ESP_LOGE(TAG, "RTC write error");
  }
}

// ---------- BME280 over SPI ----------

// Raw SPI read of one register, exactly as in the lecture:
// CS LOW -> send address with the read bit -> send dummy 0x00 and catch the answer -> CS HIGH
uint8_t readBmeRegister(uint8_t reg) {
  SPI.beginTransaction(SPISettings(Config::spiHz, MSBFIRST, SPI_MODE0));
  digitalWrite(Config::bmeCsPin, LOW);
  SPI.transfer(reg | Bme280Reg::spiReadBit);  // the byte received here is ignored
  const uint8_t value = SPI.transfer(0x00);   // 8 more clocks: the sensor answers on MISO
  digitalWrite(Config::bmeCsPin, HIGH);
  SPI.endTransaction();
  return value;
}

// Checks the chip ID by hand, then lets the library load calibration and start measuring
void initBme() {
  pinMode(Config::bmeCsPin, OUTPUT);
  digitalWrite(Config::bmeCsPin, HIGH);  // HIGH = sensor ignores the bus
  SPI.begin(Config::spiSckPin, Config::spiMisoPin, Config::spiMosiPin, -1);

  const uint8_t id = readBmeRegister(Bme280Reg::chipId);
  ESP_LOGI(TAG, "SPI chip ID (reg 0x%02X) = 0x%02X", Bme280Reg::chipId, id);

  if (id == Bme280Reg::bmp280Id) {
    bmeStatus = BmeStatus::Bmp280;
    ESP_LOGW(TAG, "This is a BMP280: it has no humidity sensor");
  } else if (id == Bme280Reg::bme280Id && bme.begin()) {
    bmeStatus = BmeStatus::Ok;
    ESP_LOGI(TAG, "BME280 ready (SPI Mode 0, %lu Hz)", static_cast<unsigned long>(Config::spiHz));
  } else {
    bmeStatus = BmeStatus::NotFound;
    ESP_LOGE(TAG, "BME280 not found: check 3V3, GND, SCK, MOSI, MISO, CS");
  }
}

// Reads all three values; called once a second
void updateBme(uint32_t now) {
  if (now - lastBmePollMs < Config::bmePollMs) {
    return;
  }
  lastBmePollMs = now;
  if (bmeStatus != BmeStatus::Ok) {
    return;
  }
  weather.temperatureC = bme.readTemperature();
  weather.humidity     = bme.readHumidity();
  weather.pressureHpa  = bme.readPressure() / 100.0F;  // the library returns Pa
  weatherChanged = true;
}

// ---------- Initialization ----------

void initDisplay() {
  displayReady = isPresent(Config::oledAddress);
  if (displayReady) {
    display.setI2CAddress(Config::oledAddress << 1);  // U8g2 wants the shifted 8-bit form
    display.setBusClock(Config::i2cHz);
    display.begin();
  }
  ESP_LOGI(TAG, "OLED   0x%02X: %s", Config::oledAddress, displayReady ? "OK" : "NOT FOUND");
}

void initRtc() {
  const bool found = isPresent(Config::rtcAddress);
  ESP_LOGI(TAG, "DS1307 0x%02X: %s", Config::rtcAddress, found ? "OK" : "NOT FOUND");
}

// ---------- Display ----------

void drawCentered(const char* text, uint8_t y) {
  display.drawStr((display.getDisplayWidth() - display.getStrWidth(text)) / 2, y, text);
}

// Two lines under the clock: "T:25.0°C  RH:33%" and "P:993.5 hPa"
void drawWeather() {
  char text[32];
  display.setFont(u8g2_font_helvR08_tf);

  if (bmeStatus != BmeStatus::Ok) {
    drawCentered(bmeStatus == BmeStatus::Bmp280 ? "BMP280: no humidity" : "BME280 not found", 40);
    return;
  }
  if (isnan(weather.temperatureC)) {
    drawCentered("BME280: measuring...", 40);
    return;
  }
  // \xb0 is the degree sign in the _tf fonts
  snprintf(text, sizeof(text), "T:%.1f\xb0" "C  RH:%.0f%%", weather.temperatureC, weather.humidity);
  drawCentered(text, 40);
  snprintf(text, sizeof(text), "P:%.1f hPa", weather.pressureHpa);
  drawCentered(text, 51);
}

void drawClock(const DateTime& t) {
  static constexpr const char* dayNames[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  char text[24];

  // Date: EEE DD.MM.YYYY
  display.setFont(u8g2_font_helvR08_tf);
  snprintf(text, sizeof(text), "%s %02u.%02u.%04u", dayNames[dayOfWeek(t)], t.day, t.month, t.year);
  drawCentered(text, 8);

  // Time: HH:MM in a bold font, :SS in a regular one (smaller than in 4.3 to free two lines)
  char seconds[8];
  snprintf(text, sizeof(text), "%02u:%02u", t.hour, t.minute);
  snprintf(seconds, sizeof(seconds), ":%02u", t.second);
  display.setFont(u8g2_font_helvB18_tn);
  const int boldWidth = display.getStrWidth(text);
  display.setFont(u8g2_font_helvR10_tn);
  const int x = (display.getDisplayWidth() - boldWidth - display.getStrWidth(seconds)) / 2;
  display.drawStr(x + boldWidth, 29, seconds);
  display.setFont(u8g2_font_helvB18_tn);
  display.drawStr(x, 29, text);

  // Seconds progress bar: 0 px at :00, full at :59
  display.drawFrame(3, 56, 122, 7);
  display.drawBox(5, 58, t.second * 2, 3);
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
    drawCentered(status == RtcStatus::NoAnswer ? "DS1307 not found" : "Clock is not set", 12);
    drawCentered(status == RtcStatus::NoAnswer ? "check 5V, GND, SDA, SCL" : "use Serial Monitor", 26);
  }
  drawWeather();  // weather lines are shown even when the clock has a problem
  display.sendBuffer();
}

// ---------- Logging: the same values as on the screen ----------

void logScreen(RtcStatus status, const DateTime& t) {
  char clock[24];
  if (status == RtcStatus::Ok) {
    snprintf(clock, sizeof(clock), "%02u.%02u.%04u %02u:%02u:%02u", t.day, t.month, t.year, t.hour,
             t.minute, t.second);
  } else {
    snprintf(clock, sizeof(clock), "%s", status == RtcStatus::NoAnswer ? "RTC: no answer" : "RTC: not set");
  }

  if (bmeStatus == BmeStatus::Ok && !isnan(weather.temperatureC)) {
    ESP_LOGI(TAG, "%s | T: %.1f C  RH: %.0f %%  P: %.1f hPa", clock, weather.temperatureC,
             weather.humidity, weather.pressureHpa);
  } else {
    ESP_LOGW(TAG, "%s | BME280: no data", clock);
  }
}

// ---------- Periodic tasks ----------

// Redraw and log when the second, the RTC status or the weather data has changed
void updateClock(uint32_t now) {
  if (now - lastRtcPollMs < Config::rtcPollMs) {
    return;
  }
  lastRtcPollMs = now;

  DateTime t{};
  const RtcStatus status = readTime(t);
  const int second = status == RtcStatus::Ok ? t.second : 0;
  if (status == shownStatus && second == shownSecond && !weatherChanged) {
    return;
  }
  if (status == RtcStatus::NotSet && status != shownStatus) {
    Serial.println("Clock is not set. Type: YYYY-MM-DD HH:MM:SS and press Enter");
  }
  shownStatus    = status;
  shownSecond    = second;
  weatherChanged = false;
  updateDisplay(status, t);
  logScreen(status, t);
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
  Serial.setDebugOutput(true);  // send ESP_LOGx output to the USB serial port
  const uint32_t waitStart = millis();
  while (!Serial && millis() - waitStart < Config::serialWaitMs) {
    // wait for the monitor so the start-up report is not lost
  }
  Serial.println("\n=== Module 4.4: SPI BME280 + I2C clock ===");

  Wire.begin(Config::sdaPin, Config::sclPin, Config::i2cHz);
  initDisplay();
  initRtc();
  setClockFromCompileTimeIfNeeded();
  initBme();
}

void loop() {
  const uint32_t now = millis();
  handleSerial();
  updateBme(now);
  updateClock(now);
}