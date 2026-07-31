#include <U8g2lib.h>
#include <Wire.h>

U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

void setup() {
  Wire.begin(D2, D1);
  u8g2.begin();
  u8g2.setContrast(40);  // low brightness

  u8g2.clearBuffer();
  u8g2.drawFrame(0, 0, 128, 64);  // 1px border around entire display
  u8g2.sendBuffer();
}

void loop() {
  // static image, nothing to do
}
