// src/main.cpp
#include <Arduino.h>
#include <SPI.h>
#include "driver/gpio.h"   // gpio_reset_pin
#include <Wire.h>

// ===== 固定布线（与你现有硬件保持一致）=====
constexpr int PIN_SCK  = 6;    // GPIO6  -> PT6315 CLK
constexpr int PIN_MOSI = 2;    // GPIO2  -> PT6315 DIN
constexpr int PIN_MISO = -1;   // 不用 MISO
constexpr int PIN_STB  = 1;    // GPIO1  -> PT6315 STB/CS
constexpr int PIN_TEST = 8;    // GPIO8  -> 观察用 LED/逻分
constexpr int PIN_PWM  = 7;    // GPIO7  -> 你原来的 PWM 引脚

// ===== SPI 时序 =====
constexpr uint32_t SPI_CLK_HZ = 100000; // 先用 100 kHz；确认稳定后再提速（你也可改成 9600 Hz）
static SPIClass vspi(FSPI);
static SPISettings spiSettings(SPI_CLK_HZ, LSBFIRST, SPI_MODE0);

// ===== PT6315 命令 =====
constexpr uint8_t CMD_MODE_7x21 = 0x03; // 显示模式: 7 digits, 21 segments
constexpr uint8_t CMD_DATA_INC  = 0x40; // 正常; 地址自增; 写显示数据
constexpr uint8_t CMD_ADDR_00   = 0xC0; // 起始地址 0
constexpr uint8_t CMD_ON_PWM_14 = 0x8F; // 显示开; 脉宽 14/16

// ===== 字库（每字符3字节，与你的 Python 表一致）=====
struct Glyph { char ch; uint8_t b0,b1,b2; };
static const Glyph GLYPHS[] PROGMEM = {
  {'A',0xF1,0x43,0x00},{'B',0x53,0x51,0x00},{'C',0x21,0x12,0x00},
  {'D',0x13,0x11,0x00},{'E',0xA1,0x52,0x00},{'F',0xE1,0x42,0x00},
  {'G',0x61,0x53,0x00},{'H',0xF0,0x43,0x00},{'I',0x03,0x50,0x00},
  {'J',0x10,0x13,0x00},{'K',0xA8,0x4A,0x00},{'L',0x20,0x12,0x00},
  {'M',0x3C,0x43,0x00},{'N',0x34,0x4B,0x00},{'O',0x31,0x13,0x00},
  {'P',0xF1,0x42,0x00},{'Q',0x31,0x1B,0x00},{'R',0xF1,0x4A,0x00},
  {'S',0xE1,0x51,0x00},{'T',0x03,0x40,0x00},{'U',0x30,0x13,0x00},
  {'V',0x28,0x46,0x00},{'W',0x30,0x4F,0x00},{'X',0x0C,0x4C,0x00},
  {'Y',0x0C,0x44,0x00},{'Z',0x09,0x54,0x00},
  {'1',0x18,0x01,0x00},{'2',0xD1,0x52,0x00},{'3',0xD1,0x51,0x00},
  {'4',0xF0,0x41,0x00},{'5',0xE1,0x51,0x00},{'6',0xE1,0x53,0x00},
  {'7',0x11,0x01,0x00},{'8',0xF1,0x53,0x00},{'9',0xF1,0x51,0x00},
  {'0',0x39,0x57,0x00},{'.',0x00,0x40,0x00},{'/',0x08,0x44,0x00},
  {'-',0xC0,0x40,0x00},{'+',0xC2,0x40,0x00},{'_',0x00,0x10,0x00},
  {'|',0x02,0x40,0x00},{' ',0x00,0x00,0x00},{',',0x00,0x04,0x00}
};
static inline void glyphFor(char c, uint8_t out[3]) {
  out[0]=0; out[1]=0; out[2]=0;               // 默认空格
  for (size_t i=0;i<sizeof(GLYPHS)/sizeof(GLYPHS[0]);++i){
    Glyph g; memcpy_P(&g, &GLYPHS[i], sizeof(Glyph));
    if (g.ch==c){ out[0]=g.b0; out[1]=g.b1; out[2]=g.b2; return; }
  }
}

// ===== LEDC(PWM)（与你原来 Python 的 p.freq 对齐）=====
static void setupPwm_50k_8bit() {            // 50 kHz, 8-bit 分辨率（更细腻）
  const int ch = 0;
  ledcSetup(ch, 50000, 8);
  ledcAttachPin(PIN_PWM, ch);
  ledcWrite(ch, 220); // 50%
}
// 可选：300 kHz, 2-bit（频率高但分辨率低）
// static void setupPwm_300k_2bit() {
//   const int ch = 0; ledcSetup(ch, 300000, 2);
//   ledcAttachPin(PIN_PWM, ch); ledcWrite(ch, 2);
// }

// ===== SPI 发送（STB 包裹一帧）=====
static inline void spiSendBytes(const uint8_t* buf, size_t len) {
  digitalWrite(PIN_STB, HIGH);
  delayMicroseconds(100);
  digitalWrite(PIN_STB, LOW);
  vspi.beginTransaction(spiSettings);
  vspi.writeBytes(buf, len);
  vspi.endTransaction();
  digitalWrite(PIN_STB, HIGH);
}
static inline void spiSendByte(uint8_t b){ spiSendBytes(&b,1); }

// ===== 刷新一整页（等价于你的 page_refresh）=====
static void pageRefresh(const char* text7) {
  // 1) 数据设置：写显示数据 + 地址自增
  spiSendByte(CMD_DATA_INC);

  // 2) 组帧：地址 0x00 + 7 位 * 3 字节（按 Python 的顺序：text[6]..text[0]）
  uint8_t frame[1 + 21];
  frame[0] = CMD_ADDR_00;

  char buf7[7] = {' ',' ',' ',' ',' ',' ',' '};
  size_t n = strlen(text7);
  for (size_t i=0;i<7 && i<n;++i) buf7[i] = text7[i];

  size_t w = 1;
  for (int i=6;i>=0;--i){           // 与 Python: [6]..[0] 一致
    uint8_t g[3]; glyphFor(buf7[i], g);
    frame[w++] = g[0]; frame[w++] = g[1]; frame[w++] = g[2];
  }
  spiSendBytes(frame, sizeof(frame));

  // 3) 显示模式 7x21
  spiSendByte(CMD_MODE_7x21);
  // 4) 显示开 & 脉宽 14/16
  spiSendByte(CMD_ON_PWM_14);
}

void setup() {
  Serial.begin(115200);
  delay(50);

  // 释放 JTAG 组（GPIO4/5/6/7），避免占用 GPIO6
  gpio_reset_pin((gpio_num_t)4);
  gpio_reset_pin((gpio_num_t)5);
  gpio_reset_pin((gpio_num_t)6);
  gpio_reset_pin((gpio_num_t)7);

  // 基本 GPIO
  pinMode(PIN_STB, OUTPUT);  digitalWrite(PIN_STB, HIGH);
  pinMode(PIN_TEST, OUTPUT); digitalWrite(PIN_TEST, LOW);

  // PWM（按需选择一种）
  setupPwm_50k_8bit();
  // setupPwm_300k_2bit(); // 可切换为更高频

  // 绑定你指定的 SPI 引脚
  vspi.end();
  vspi.begin(PIN_SCK, PIN_MISO, PIN_MOSI, PIN_STB);

  // （可选）初始化时只下发一次模式/亮度，然后循环里只写数据：
  // spiSendByte(CMD_MODE_7x21);
  // spiSendByte(CMD_ON_PWM_14);
}

void loop() {
  // 心跳指示
  digitalWrite(PIN_TEST, !digitalRead(PIN_TEST));

  pageRefresh("HELLO, ");
  delay(500);

  pageRefresh("  WORLD");
  delay(500);
}
