#pragma once
#include <Arduino.h>

// M5Stack Official StackChan のサーボは Feetech SCS0009（シリアルサーボ）
// UART1 GPIO6(TX)/GPIO7(RX) @ 1Mbps で制御
// サーボID: 1=Yaw(左右), 2=Pitch(上下)
// ポジション: 0-1023（中央=512）

void servoInit();
void servoUpdate();
void servoStartSpeaking();
void servoStopSpeaking();
void servoGoHome();
