#include "proximity.h"
#include <M5Unified.h>

#define LTR553_ADDR          0x23
#define REG_ALS_CONTR        0x80
#define REG_PS_CONTR         0x81
#define REG_PS_LED           0x82
#define REG_PS_N_PULSES      0x83
#define REG_PS_MEAS_RATE     0x84
#define REG_ALS_MEAS_RATE    0x85
#define REG_PS_DATA_LOW      0x8D

#define PROXIMITY_THRESHOLD  500  // これ以上で「手が近い」と判定

static bool s_ok = false;

static bool writeReg(uint8_t reg, uint8_t val) {
    return M5.In_I2C.writeRegister8(LTR553_ADDR, reg, val, 400000);
}

void proximityInit() {
    uint8_t v;
    // PS アクティブモード
    s_ok  = writeReg(REG_PS_CONTR,    0x03);
    // LED: 60kHz, 100%デューティ, 100mA
    s_ok &= writeReg(REG_PS_LED,      0x6B);
    // パルス数: 1
    s_ok &= writeReg(REG_PS_N_PULSES, 0x01);
    // PS 測定レート: 100ms
    s_ok &= writeReg(REG_PS_MEAS_RATE,0x02);
    // ALS アクティブモード, ゲイン1x
    s_ok &= writeReg(REG_ALS_CONTR,   0x01);
    // ALS 測定レート: 積分100ms, 測定500ms
    s_ok &= writeReg(REG_ALS_MEAS_RATE, 0x03);
    delay(50);
}

uint16_t proximityRead() {
    if (!s_ok) return 0;
    uint8_t buf[2] = {0, 0};
    M5.In_I2C.readRegister(LTR553_ADDR, REG_PS_DATA_LOW, buf, 2, 400000);
    return (uint16_t)((buf[1] & 0x07) << 8) | buf[0];
}

bool proximityIsNear() {
    return proximityRead() >= PROXIMITY_THRESHOLD;
}
