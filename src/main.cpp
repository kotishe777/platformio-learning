/*
 * Module 4.7 hometask — register-level blink with a button on STM32F411 BlackPill (framework cmsis)
 * LED: PC13 (on-board blue LED, active low) toggles every half period -> regular blink
 * Button: PA0 (on-board KEY to GND, internal pull-up); each press selects the next blink period
 * Periods: 1000 -> 500 -> 250 -> 100 -> 2000 ms -> back to 1000
 * Only CMSIS register access (RCC, GPIO, SysTick): no HAL, no Arduino, no delay()
 * PA13/PA14 (SWD) are never reconfigured, so ST-Link can always flash and debug the board
 */
#include "stm32f4xx.h"

// GPIO mode codes for the MODER register (2 bits per pin)
enum class PinMode : uint32_t { Input = 0, Output = 1, Alternate = 2, Analog = 3 };

// Pull-up / pull-down codes for the PUPDR register (2 bits per pin)
enum class Pull : uint32_t { None = 0, Up = 1, Down = 2 };

struct Config {
  static constexpr uint32_t ledPin     = 13;    // PC13
  static constexpr uint32_t buttonPin  = 0;     // PA0
  static constexpr uint32_t tickHz     = 1000;  // SysTick interrupt every 1 ms
  static constexpr uint32_t debounceMs = 30;    // ignore contact bounce shorter than this
};

// Blink periods (full cycle: LED on + LED off); the button walks through this list
constexpr uint32_t kPeriodsMs[] = {1000, 500, 250, 100, 2000};
constexpr uint32_t kPeriodCount = sizeof(kPeriodsMs) / sizeof(kPeriodsMs[0]);

// ---------- Global state (globals are easy to watch in the SWD debugger) ----------
volatile uint32_t msTicks       = 0;              // milliseconds since start, +1 in SysTick_Handler
volatile uint32_t periodIndex   = 0;              // which entry of kPeriodsMs is active
volatile uint32_t blinkPeriodMs = kPeriodsMs[0];  // volatile: the debugger may change it live

// SysTick interrupt: its only job is to count milliseconds
extern "C" void SysTick_Handler(void) {
  msTicks++;
}

// Turn on the clock ("power switch") of ports A and C; without it GPIO registers ignore writes
void enableGpioClocks() {
  RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN | RCC_AHB1ENR_GPIOCEN;
  (void)RCC->AHB1ENR;  // read back once: gives the clock time to start before the first GPIO write
}

// Write a 2-bit mode into MODER without touching the other 15 pins of the port
void setPinMode(GPIO_TypeDef* port, uint32_t pin, PinMode mode) {
  const uint32_t shift = pin * 2;                       // pin N owns bits 2N and 2N+1
  port->MODER &= ~(3U << shift);                        // 3U = 0b11: clear both bits of this pin
  port->MODER |= static_cast<uint32_t>(mode) << shift;  // put the new 2-bit code in place
}

// Same idea for pull-up / pull-down (PUPDR, also 2 bits per pin)
void setPull(GPIO_TypeDef* port, uint32_t pin, Pull pull) {
  const uint32_t shift = pin * 2;
  port->PUPDR &= ~(3U << shift);
  port->PUPDR |= static_cast<uint32_t>(pull) << shift;
}

// BSRR: lower 16 bits = "set pin HIGH", upper 16 bits = "reset pin LOW"; one write, nothing else changes
void ledOn() {
  GPIOC->BSRR = 1U << (Config::ledPin + 16);  // PC13 LOW -> current flows -> LED on (active low)
}

void ledOff() {
  GPIOC->BSRR = 1U << Config::ledPin;  // PC13 HIGH -> LED off
}

// ODR holds what we drive on the pins; XOR (^) flips only bit 13
void ledToggle() {
  GPIOC->ODR ^= 1U << Config::ledPin;
}

// IDR holds what is really on the pins; the button pulls PA0 to GND, so LOW means pressed
bool buttonIsDown() {
  return (GPIOA->IDR & (1U << Config::buttonPin)) == 0;
}

// SysTick = 24-bit down-counter inside the Cortex-M4 core: reload every 1 ms and raise an interrupt
void initSysTick() {
  SysTick->LOAD = SystemCoreClock / Config::tickHz - 1;  // 16 000 000 / 1000 - 1 = 15 999
  SysTick->VAL  = 0;                                     // start counting from the top
  SysTick->CTRL = SysTick_CTRL_CLKSOURCE_Msk             // count the CPU clock (HSI 16 MHz)
                | SysTick_CTRL_TICKINT_Msk               // interrupt when the counter reaches 0
                | SysTick_CTRL_ENABLE_Msk;               // start
}

// Gives one "true" per press: the level must stay the same for debounceMs first
class DebouncedButton {
 public:
  bool pressed(uint32_t nowMs) {
    const bool raw = buttonIsDown();
    if (raw != raw_) {  // level changed: restart the quiet-time timer
      raw_       = raw;
      changedMs_ = nowMs;
    }
    if (nowMs - changedMs_ >= Config::debounceMs && raw_ != stable_) {
      stable_ = raw_;
      return stable_;  // true on press, false on release
    }
    return false;
  }

 private:
  bool     raw_       = false;
  bool     stable_    = false;
  uint32_t changedMs_ = 0;
};

// Next period from the list; after the last one go back to the first
void selectNextPeriod() {
  periodIndex   = (periodIndex + 1) % kPeriodCount;
  blinkPeriodMs = kPeriodsMs[periodIndex];
}

int main() {
  enableGpioClocks();

  setPinMode(GPIOC, Config::ledPin, PinMode::Output);  // push-pull, low speed = reset defaults
  ledOff();

  setPinMode(GPIOA, Config::buttonPin, PinMode::Input);
  setPull(GPIOA, Config::buttonPin, Pull::Up);  // internal ~40 kOhm to 3.3 V

  initSysTick();

  DebouncedButton button;
  uint32_t lastToggleMs = msTicks;

  while (true) {
    const uint32_t nowMs = msTicks;

    if (button.pressed(nowMs)) {
      selectNextPeriod();  // good place for a breakpoint
      ledOn();             // restart the blink so the new period is visible at once
      lastToggleMs = nowMs;
    }

    if (nowMs - lastToggleMs >= blinkPeriodMs / 2) {  // half period on, half period off
      ledToggle();
      lastToggleMs = nowMs;
    }
  }
}
