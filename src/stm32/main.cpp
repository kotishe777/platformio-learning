/*
 * Module 4.6 hometask — ADC + DMA mini oscilloscope on STM32F411 BlackPill (framework stm32cube)
 * ADC1 channel 1 (PA1) converts non-stop; DMA2 Stream0 Ch0 moves samples into a circular buffer
 * Half/Full Transfer callbacks only mark which half is ready; the main loop does the math
 * Every 500 ms a report goes out on USART2 TX (PA2, 115200 8N1) through DMA1 Stream6 Ch4
 * Report: last sample, Vmin, Vmax, Vpp, Vavg in mV, samples per window, lost blocks, idle loops
 * Clock: internal HSI 16 MHz (no PLL) -> ADC clock 8 MHz, 144-cycle sampling -> ~51 kSa/s
 * Console: PA2 -> ESP32-S3 GPIO18 (USB bridge, src/esp32) or any 3.3 V USB-UART adapter
 */
#include "stm32f4xx_hal.h"

#include <cstdio>

struct Config {
  static constexpr uint32_t bufLen    = 1024;        // whole circular buffer, in samples
  static constexpr uint32_t halfLen   = bufLen / 2;  // one half = one block for the CPU
  static constexpr uint32_t adcMaxRaw = 4095;        // 12-bit ADC: codes 0..4095
  static constexpr uint32_t vrefMv    = 3300;        // ADC reference = 3.3 V supply
  static constexpr uint32_t uartBaud  = 115200;      // must match the ESP32 bridge
  static constexpr uint32_t reportMs  = 500;         // how often a report line is sent
  static constexpr size_t   txBufLen  = 192;         // room for one text line
};

// ---------- HAL handles: one "passport" per peripheral ----------
ADC_HandleTypeDef  hadc1;    // ADC1
DMA_HandleTypeDef  hdmaAdc;  // DMA2 Stream0: ADC1 -> adcBuf (P2M)
UART_HandleTypeDef huart2;   // USART2
DMA_HandleTypeDef  hdmaTx;   // DMA1 Stream6: txBuf -> USART2 (M2P)

// ---------- Buffers shared with DMA ----------
alignas(4) uint16_t adcBuf[Config::bufLen];  // DMA writes here; CPU reads only a finished half
char txBuf[Config::txBufLen];                // DMA reads here; CPU writes only when TX is idle

// ---------- Flags written in interrupts, read in the main loop ----------
volatile bool     halfReady[2] = {false, false};  // [0] first half full, [1] second half full
volatile uint32_t lostBlocks   = 0;               // halves overwritten before the CPU read them
volatile bool     txBusy       = false;           // true while DMA is still sending txBuf

// Statistics of one 500 ms window (used only by the main loop)
struct WindowStats {
  uint16_t minRaw    = Config::adcMaxRaw;  // start high, so the first sample becomes the min
  uint16_t maxRaw    = 0;                  // start low, so the first sample becomes the max
  uint16_t lastRaw   = 0;                  // newest sample = "current value"
  uint32_t sum       = 0;                  // sum of samples, for the average
  uint32_t count     = 0;                  // number of samples in this window
  uint32_t idleLoops = 0;                  // main loop turns: shows how free the CPU is
};

WindowStats stats;

// Raw ADC code -> millivolts (integer math, so printf needs no float support)
uint32_t toMilliVolts(uint32_t raw) {
  return raw * Config::vrefMv / Config::adcMaxRaw;
}

// Init failed: stop here (a debugger will show this line)
void fatalError() {
  __disable_irq();
  while (true) {
  }
}

// PA1 = analog input, PA2 = USART2 TX, PC13 = on-board LED (active low)
void initGpio() {
  __HAL_RCC_GPIOA_CLK_ENABLE();
  __HAL_RCC_GPIOC_CLK_ENABLE();

  GPIO_InitTypeDef gpio = {};
  gpio.Pin  = GPIO_PIN_1;
  gpio.Mode = GPIO_MODE_ANALOG;  // pin is connected straight to the ADC
  gpio.Pull = GPIO_NOPULL;
  HAL_GPIO_Init(GPIOA, &gpio);

  gpio           = GPIO_InitTypeDef{};
  gpio.Pin       = GPIO_PIN_2;
  gpio.Mode      = GPIO_MODE_AF_PP;  // pin is driven by USART2, not by our code
  gpio.Pull      = GPIO_NOPULL;
  gpio.Speed     = GPIO_SPEED_FREQ_HIGH;
  gpio.Alternate = GPIO_AF7_USART2;  // AF7 = USART2 on PA2
  HAL_GPIO_Init(GPIOA, &gpio);

  gpio       = GPIO_InitTypeDef{};
  gpio.Pin   = GPIO_PIN_13;
  gpio.Mode  = GPIO_MODE_OUTPUT_PP;
  gpio.Pull  = GPIO_NOPULL;
  gpio.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOC, &gpio);
  HAL_GPIO_WritePin(GPIOC, GPIO_PIN_13, GPIO_PIN_SET);  // LED off (active low)
}

// Lecture steps: clock -> Stream/Channel -> direction/size -> mode -> interrupt
void initAdcWithDma() {
  // Step 1: clocks. ADC1 is served by DMA2 (RM0383, "DMA request mapping")
  __HAL_RCC_ADC1_CLK_ENABLE();
  __HAL_RCC_DMA2_CLK_ENABLE();

  // Steps 2-4: DMA2 Stream0 Channel0 = ADC1, peripheral -> memory, circular
  hdmaAdc.Instance                 = DMA2_Stream0;
  hdmaAdc.Init.Channel             = DMA_CHANNEL_0;
  hdmaAdc.Init.Direction           = DMA_PERIPH_TO_MEMORY;     // P2M: ADC1->DR -> adcBuf
  hdmaAdc.Init.PeriphInc           = DMA_PINC_DISABLE;         // always the same ADC register
  hdmaAdc.Init.MemInc              = DMA_MINC_ENABLE;          // next sample -> next cell
  hdmaAdc.Init.PeriphDataAlignment = DMA_PDATAALIGN_HALFWORD;  // 12-bit result fits 16 bits
  hdmaAdc.Init.MemDataAlignment    = DMA_MDATAALIGN_HALFWORD;  // uint16_t buffer
  hdmaAdc.Init.Mode                = DMA_CIRCULAR;             // end of buffer -> start again
  hdmaAdc.Init.Priority            = DMA_PRIORITY_HIGH;        // samples must never wait
  hdmaAdc.Init.FIFOMode            = DMA_FIFOMODE_DISABLE;     // direct mode, the simplest
  if (HAL_DMA_Init(&hdmaAdc) != HAL_OK) {
    fatalError();
  }
  __HAL_LINKDMA(&hadc1, DMA_Handle, hdmaAdc);  // tell the ADC which DMA stream works for it

  // Step 5: this interrupt brings Half Transfer and Transfer Complete events
  HAL_NVIC_SetPriority(DMA2_Stream0_IRQn, 5, 0);
  HAL_NVIC_EnableIRQ(DMA2_Stream0_IRQn);

  // ADC1: one channel, converts non-stop, requests DMA after every conversion
  hadc1.Instance                   = ADC1;
  hadc1.Init.ClockPrescaler        = ADC_CLOCK_SYNC_PCLK_DIV2;  // 16 MHz / 2 = 8 MHz
  hadc1.Init.Resolution            = ADC_RESOLUTION_12B;
  hadc1.Init.ScanConvMode          = DISABLE;                   // only one channel
  hadc1.Init.ContinuousConvMode    = ENABLE;                    // next conversion starts at once
  hadc1.Init.DiscontinuousConvMode = DISABLE;
  hadc1.Init.ExternalTrigConvEdge  = ADC_EXTERNALTRIGCONVEDGE_NONE;
  hadc1.Init.ExternalTrigConv      = ADC_SOFTWARE_START;
  hadc1.Init.DataAlign             = ADC_DATAALIGN_RIGHT;
  hadc1.Init.NbrOfConversion       = 1;
  hadc1.Init.DMAContinuousRequests = ENABLE;                    // keep feeding DMA (circular)
  hadc1.Init.EOCSelection          = ADC_EOC_SINGLE_CONV;
  if (HAL_ADC_Init(&hadc1) != HAL_OK) {
    fatalError();
  }

  ADC_ChannelConfTypeDef channel = {};
  channel.Channel      = ADC_CHANNEL_1;             // PA1 = ADC1_IN1
  channel.Rank         = 1;
  channel.SamplingTime = ADC_SAMPLETIME_144CYCLES;  // (144 + 12) / 8 MHz = 19.5 us -> ~51 kSa/s
  if (HAL_ADC_ConfigChannel(&hadc1, &channel) != HAL_OK) {
    fatalError();
  }
}

// USART2 TX with DMA: memory -> peripheral, normal (one-shot) mode
void initUartWithDma() {
  // Step 1: clocks. USART2 is served by DMA1
  __HAL_RCC_USART2_CLK_ENABLE();
  __HAL_RCC_DMA1_CLK_ENABLE();

  // Steps 2-4: DMA1 Stream6 Channel4 = USART2_TX
  hdmaTx.Instance                 = DMA1_Stream6;
  hdmaTx.Init.Channel             = DMA_CHANNEL_4;
  hdmaTx.Init.Direction           = DMA_MEMORY_TO_PERIPH;   // M2P: txBuf -> USART2->DR
  hdmaTx.Init.PeriphInc           = DMA_PINC_DISABLE;       // always the same UART register
  hdmaTx.Init.MemInc              = DMA_MINC_ENABLE;        // next char of the text
  hdmaTx.Init.PeriphDataAlignment = DMA_PDATAALIGN_BYTE;
  hdmaTx.Init.MemDataAlignment    = DMA_MDATAALIGN_BYTE;
  hdmaTx.Init.Mode                = DMA_NORMAL;             // send one line and stop
  hdmaTx.Init.Priority            = DMA_PRIORITY_LOW;       // text can wait, ADC cannot
  hdmaTx.Init.FIFOMode            = DMA_FIFOMODE_DISABLE;
  if (HAL_DMA_Init(&hdmaTx) != HAL_OK) {
    fatalError();
  }
  __HAL_LINKDMA(&huart2, hdmatx, hdmaTx);

  huart2.Instance          = USART2;
  huart2.Init.BaudRate     = Config::uartBaud;
  huart2.Init.WordLength   = UART_WORDLENGTH_8B;
  huart2.Init.StopBits     = UART_STOPBITS_1;
  huart2.Init.Parity       = UART_PARITY_NONE;
  huart2.Init.Mode         = UART_MODE_TX;  // we only talk, we do not listen
  huart2.Init.HwFlowCtl    = UART_HWCONTROL_NONE;
  huart2.Init.OverSampling = UART_OVERSAMPLING_16;
  if (HAL_UART_Init(&huart2) != HAL_OK) {
    fatalError();
  }

  // Step 5: DMA finishes the copy, then USART2 reports "last bit has left the pin"
  HAL_NVIC_SetPriority(DMA1_Stream6_IRQn, 6, 0);
  HAL_NVIC_EnableIRQ(DMA1_Stream6_IRQn);
  HAL_NVIC_SetPriority(USART2_IRQn, 6, 0);
  HAL_NVIC_EnableIRQ(USART2_IRQn);
}

// Hand txBuf to DMA; the CPU is free while the bytes go out
void startTx(int len) {
  if (len <= 0) {
    return;
  }
  if (len >= static_cast<int>(sizeof(txBuf))) {
    len = sizeof(txBuf) - 1;  // snprintf cut the text: send what fits
  }
  txBusy = true;
  if (HAL_UART_Transmit_DMA(&huart2, reinterpret_cast<uint8_t*>(txBuf),
                            static_cast<uint16_t>(len)) != HAL_OK) {
    txBusy = false;
  }
}

void sendBanner() {
  const int len = snprintf(txBuf, sizeof(txBuf),
                           "\r\nSTM32F411 ADC+DMA scope on PA1: buffer %lu samples, report every %lu ms\r\n",
                           static_cast<unsigned long>(Config::bufLen),
                           static_cast<unsigned long>(Config::reportMs));
  startTx(len);
}

// Go through one finished half of the buffer and update the window statistics
void processBlock(const uint16_t* block, uint32_t len) {
  for (uint32_t i = 0; i < len; ++i) {
    const uint16_t sample = block[i];
    if (sample < stats.minRaw) {
      stats.minRaw = sample;
    }
    if (sample > stats.maxRaw) {
      stats.maxRaw = sample;
    }
    stats.sum += sample;
  }
  stats.count += len;
  stats.lastRaw = block[len - 1];
}

// If a half is marked ready, read it while DMA fills the other half
void processReadyHalves() {
  for (uint32_t half = 0; half < 2; ++half) {
    if (halfReady[half]) {
      halfReady[half] = false;
      processBlock(&adcBuf[half * Config::halfLen], Config::halfLen);
    }
  }
}

// Build one text line and send it with DMA; skip if the previous line is still going out
void sendReport() {
  if (txBusy || stats.count == 0) {
    return;  // the window keeps growing, the next try comes in 500 ms
  }

  const uint32_t vMin = toMilliVolts(stats.minRaw);
  const uint32_t vMax = toMilliVolts(stats.maxRaw);
  const uint32_t vAvg = toMilliVolts(stats.sum / stats.count);
  const uint32_t vNow = toMilliVolts(stats.lastRaw);

  const int len = snprintf(txBuf, sizeof(txBuf),
                           "raw=%4lu %4lumV | Vmin=%4lu Vmax=%4lu Vpp=%4lu Vavg=%4lu mV | n=%lu lost=%lu idle=%lu\r\n",
                           static_cast<unsigned long>(stats.lastRaw),
                           static_cast<unsigned long>(vNow),
                           static_cast<unsigned long>(vMin),
                           static_cast<unsigned long>(vMax),
                           static_cast<unsigned long>(vMax - vMin),
                           static_cast<unsigned long>(vAvg),
                           static_cast<unsigned long>(stats.count),
                           static_cast<unsigned long>(lostBlocks),
                           static_cast<unsigned long>(stats.idleLoops));
  startTx(len);

  stats = WindowStats{};                   // start a new 500 ms window
  HAL_GPIO_TogglePin(GPIOC, GPIO_PIN_13);  // LED blinks = reports are going out
}

int main() {
  HAL_Init();  // SysTick 1 ms, NVIC grouping; clock stays on HSI 16 MHz
  initGpio();
  initAdcWithDma();
  initUartWithDma();
  sendBanner();

  // Start the conveyor: from now on DMA fills adcBuf in a circle by itself
  if (HAL_ADC_Start_DMA(&hadc1, reinterpret_cast<uint32_t*>(adcBuf), Config::bufLen) != HAL_OK) {
    fatalError();
  }

  uint32_t lastReportMs = HAL_GetTick();
  while (true) {
    processReadyHalves();
    stats.idleLoops++;

    const uint32_t nowMs = HAL_GetTick();
    if (nowMs - lastReportMs >= Config::reportMs) {
      lastReportMs = nowMs;
      sendReport();
    }
  }
}

// Mark a half as ready; if it was still unread, DMA has already overwritten it
void markHalfReady(uint32_t half) {
  if (halfReady[half]) {
    lostBlocks++;
  }
  halfReady[half] = true;
}

// ---------- Interrupt handlers and HAL callbacks (C names, so the startup file finds them) ----------
extern "C" {

void SysTick_Handler(void) {
  HAL_IncTick();  // drives HAL_GetTick()
}

void DMA2_Stream0_IRQHandler(void) {
  HAL_DMA_IRQHandler(&hdmaAdc);  // HAL decides: Half Transfer or Transfer Complete
}

void DMA1_Stream6_IRQHandler(void) {
  HAL_DMA_IRQHandler(&hdmaTx);
}

void USART2_IRQHandler(void) {
  HAL_UART_IRQHandler(&huart2);
}

// HT: first half [0..511] is full, DMA is now writing the second half
void HAL_ADC_ConvHalfCpltCallback(ADC_HandleTypeDef*) {
  markHalfReady(0);
}

// TC: second half [512..1023] is full, DMA jumps back to the start
void HAL_ADC_ConvCpltCallback(ADC_HandleTypeDef*) {
  markHalfReady(1);
}

// The whole line has left the TX pin: txBuf may be reused
void HAL_UART_TxCpltCallback(UART_HandleTypeDef*) {
  txBusy = false;
}

// On a UART error do not stay "busy" forever
void HAL_UART_ErrorCallback(UART_HandleTypeDef*) {
  txBusy = false;
}

}  // extern "C"
