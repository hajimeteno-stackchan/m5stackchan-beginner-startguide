#pragma once
#include <Arduino.h>

// LTR-553ALS-WA 近接センサー (I2C 0x23, SCL=GPIO11, SDA=GPIO12)
// 近接値: 0-2047 (値が大きいほど近い)

void  proximityInit();
uint16_t proximityRead();   // 生の近接値 (0-2047)
bool  proximityIsNear();    // 手が近い = true (閾値超え)
