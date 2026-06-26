#include "servo_motion.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "avatar/avatar.h"
#include <Wire.h>

// M5STACKCHAN サーボ制御
// UIFlow2.0 stackchan.py から確認した正確な設定:
//   UART: TX=GPIO6, RX=GPIO7, 1Mbps
//   電源: M5ioe1 (AW9523互換) I2C=0x6F, SCL=GPIO11, SDA=GPIO12, SERVO_POWER_PIN=1
//   サーボID: 1=X(Yaw), 2=Y(Pitch)
//   ゼロ位置: X=450, Y=125

#define SERVO_UART     UART_NUM_1
#define SERVO_TX       GPIO_NUM_6
#define SERVO_RX       GPIO_NUM_7
#define SERVO_BAUD     1000000

#define M5IOE1_ADDR    0x6F
#define I2C_SCL        11
#define I2C_SDA        12
#define SERVO_POWER_PIN_BIT  0x01  // G1 = bit0

// M5ioe1 レジスタ (m5ioe1.py 実装より確認)
// 注意: MODE ビットは 1=OUTPUT, 0=INPUT (標準と逆)
// 必ず 16bit read-modify-write が必要
#define M5IOE1_REG_MODE_L   0x03  // GPIO direction (1=output, 0=input)
#define M5IOE1_REG_OUT_L    0x05  // GPIO output value
#define M5IOE1_REG_DRV_L    0x13  // Drive strength

#define SERVO_ID_YAW   1
#define SERVO_ID_PITCH 2
#define SERVO_CENTER_YAW    450
#define SERVO_CENTER_PITCH  650  // 約30度上向き（高い値=上、500=正面、900=真上）
#define SERVO_TIME     500

static float s_yaw_cur   = SERVO_CENTER_YAW;
static float s_pitch_cur = SERVO_CENTER_PITCH;
static float s_yaw_tgt   = SERVO_CENTER_YAW;
static float s_pitch_tgt = SERVO_CENTER_PITCH;

static bool     s_speaking   = false;
static uint32_t s_next_beat  = 0;
static uint32_t s_next_idle  = 0;
static uint32_t s_last_write = 0;

static float clamp_f(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

// M5ioe1: 16bit little-endian 読み込み
static uint16_t m5ioe1Read16(uint8_t reg) {
    Wire.beginTransmission(M5IOE1_ADDR);
    Wire.write(reg);
    Wire.endTransmission(false);
    Wire.requestFrom((uint8_t)M5IOE1_ADDR, (uint8_t)2);
    if (Wire.available() < 2) return 0xFFFF;
    uint8_t lo = Wire.read();
    uint8_t hi = Wire.read();
    return (uint16_t)lo | ((uint16_t)hi << 8);
}

// M5ioe1: 16bit little-endian 書き込み
static bool m5ioe1Write16(uint8_t reg, uint16_t val) {
    Wire.beginTransmission(M5IOE1_ADDR);
    Wire.write(reg);
    Wire.write(val & 0xFF);
    Wire.write((val >> 8) & 0xFF);
    return Wire.endTransmission() == 0;
}

// サーボ電源制御: M5ioe1のG1(bit0)をOUTPUT制御
static void servoPowerOn() {
    Wire.begin(I2C_SDA, I2C_SCL, 100000);
    delay(100);

    // DRV レジスタ: bit0をクリア（read-modify-write）
    uint16_t drv = m5ioe1Read16(M5IOE1_REG_DRV_L);
    drv &= ~0x0001;
    m5ioe1Write16(M5IOE1_REG_DRV_L, drv);

    // MODE レジスタ: bit0を1にセット（1=OUTPUT）
    uint16_t mode = m5ioe1Read16(M5IOE1_REG_MODE_L);
    mode |= 0x0001;
    m5ioe1Write16(M5IOE1_REG_MODE_L, mode);

    // まず電源OFF（AW9523はESP32リセット後も状態保持するため確実にOFFから）
    avatarShowStatus("PWR:off...");
    uint16_t out = m5ioe1Read16(M5IOE1_REG_OUT_L);
    out &= ~0x0001;  // G1 = LOW (電源OFF)
    m5ioe1Write16(M5IOE1_REG_OUT_L, out);
    delay(3000);  // サーボ完全放電待ち

    // 電源ON
    out |= 0x0001;  // G1 = HIGH (電源ON)
    bool ok = m5ioe1Write16(M5IOE1_REG_OUT_L, out);

    char buf[24];
    snprintf(buf, sizeof(buf), "PWR:on %d", (int)ok);
    avatarShowStatus(buf);
    delay(1500);  // サーボ起動安定待ち
}

// SCSプロトコル汎用Write
static void scsWrite(uint8_t id, uint8_t addr, const uint8_t* data, uint8_t nLen) {
    uart_flush_input(SERVO_UART);  // 残留ACKバイトをクリア

    uint8_t msgLen = nLen + 3;
    uint8_t fun    = 0x03;
    uint8_t chk    = id + msgLen + fun + addr;
    for (int i = 0; i < nLen; i++) chk += data[i];
    chk = ~chk;

    uint8_t header[6] = { 0xFF, 0xFF, id, msgLen, fun, addr };
    uart_write_bytes(SERVO_UART, (const char*)header, 6);
    uart_write_bytes(SERVO_UART, (const char*)data,   nLen);
    uart_write_bytes(SERVO_UART, (const char*)&chk,   1);
    uart_wait_tx_done(SERVO_UART, pdMS_TO_TICKS(20));
}

// SCSCL_GOAL_POSITION_L (0x2A): Position(2) + Time(2) + Speed(2) big-endian
static void scsWritePos(uint8_t id, uint16_t pos, uint16_t time_ms) {
    pos = constrain(pos, 0, 1023);
    uint8_t data[6] = {
        (uint8_t)(pos     >> 8), (uint8_t)(pos     & 0xFF),
        (uint8_t)(time_ms >> 8), (uint8_t)(time_ms & 0xFF),
        0x00, 0x00,
    };
    scsWrite(id, 0x2A, data, 6);
}

// SCSCL_TORQUE_ENABLE (0x28) = 1
static void scsTorqueEnable(uint8_t id) {
    uint8_t data[1] = { 0x01 };
    scsWrite(id, 0x28, data, 1);
}

void servoInit() {
    // 1. サーボ電源ON（AW9523経由）
    avatarShowStatus("SVO:power...");
    servoPowerOn();

    // 2. UART初期化
    uart_config_t cfg = {
        .baud_rate           = SERVO_BAUD,
        .data_bits           = UART_DATA_8_BITS,
        .parity              = UART_PARITY_DISABLE,
        .stop_bits           = UART_STOP_BITS_1,
        .flow_ctrl           = UART_HW_FLOWCTRL_DISABLE,
        .rx_flow_ctrl_thresh = 0,
        .source_clk          = UART_SCLK_APB,
    };
    uart_driver_delete(SERVO_UART);
    esp_err_t r1 = uart_driver_install(SERVO_UART, 256, 256, 0, NULL, 0);
    esp_err_t r2 = uart_param_config(SERVO_UART, &cfg);
    esp_err_t r3 = uart_set_pin(SERVO_UART, SERVO_TX, SERVO_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);

    char buf[40];
    snprintf(buf, sizeof(buf), "SVO:%d,%d,%d", (int)r1, (int)r2, (int)r3);
    avatarShowStatus(buf);
    delay(1000);

    // 3. トルクON（個別に：ブロードキャストでPitchに誤位置を送らないため）
    avatarShowStatus("SVO:torque");
    scsTorqueEnable(SERVO_ID_YAW);
    delay(100);
    scsTorqueEnable(SERVO_ID_PITCH);
    delay(500);

    // 4. 個別センター移動（ブロードキャスト禁止：Pitchが450等の無効位置に行くのを防ぐ）
    avatarShowStatus("YAW:center");
    scsWritePos(SERVO_ID_YAW, SERVO_CENTER_YAW, SERVO_TIME);
    delay(1200);
    avatarShowStatus("PCH:center");
    scsWritePos(SERVO_ID_PITCH, SERVO_CENTER_PITCH, SERVO_TIME);
    delay(1200);

    // 5. Yawテスト（ID=1のみ、Pitchは動かさない）
    avatarShowStatus("YAW:right");
    scsWritePos(SERVO_ID_YAW, SERVO_CENTER_YAW + 150, SERVO_TIME);
    delay(1200);

    avatarShowStatus("YAW:left");
    scsWritePos(SERVO_ID_YAW, SERVO_CENTER_YAW - 150, SERVO_TIME);
    delay(1200);

    avatarShowStatus("YAW:done");
    scsWritePos(SERVO_ID_YAW, SERVO_CENTER_YAW, SERVO_TIME);
    delay(1200);

    // 6. Pitch初期位置へ移動
    scsTorqueEnable(SERVO_ID_PITCH);
    delay(100);
    scsWritePos(SERVO_ID_PITCH, SERVO_CENTER_PITCH, SERVO_TIME);
    delay(1200);

    avatarShowStatus("");
    s_next_idle = millis() + 3000;
}

void servoGoHome() {
    s_yaw_tgt   = SERVO_CENTER_YAW;
    s_pitch_tgt = SERVO_CENTER_PITCH;
    scsWritePos(SERVO_ID_YAW,   SERVO_CENTER_YAW,   SERVO_TIME);
    scsWritePos(SERVO_ID_PITCH, SERVO_CENTER_PITCH, SERVO_TIME);
}

void servoStartSpeaking() {
    s_speaking  = true;
    s_next_beat = millis() + 300;
    scsWritePos(SERVO_ID_PITCH, SERVO_CENTER_PITCH + 30, 300);
}

void servoStopSpeaking() {
    s_speaking  = false;
    servoGoHome();
    s_next_idle = millis() + random(3000, 6000);
}

void servoUpdate() {
    uint32_t now = millis();
    if (now - s_last_write < 50) return;
    s_last_write = now;

    if (s_speaking) {
        if (now >= s_next_beat) {
            int r = random(3);
            if (r == 0) {
                s_pitch_tgt = SERVO_CENTER_PITCH + random(20, 50);
                s_yaw_tgt   = SERVO_CENTER_YAW;
                s_next_beat = now + random(700, 1200);
            } else if (r == 1) {
                int dir = (random(2) == 0) ? 1 : -1;
                s_yaw_tgt   = SERVO_CENTER_YAW + dir * random(60, 130);
                s_pitch_tgt = SERVO_CENTER_PITCH;
                s_next_beat = now + random(700, 1100);
            } else {
                s_yaw_tgt   = SERVO_CENTER_YAW;
                s_pitch_tgt = SERVO_CENTER_PITCH;
                s_next_beat = now + random(500, 900);
            }
        }
    } else {
        if (now >= s_next_idle) {
            int r = random(4);
            if (r == 0) {
                s_yaw_tgt   = SERVO_CENTER_YAW + random(-160, 160);
                s_pitch_tgt = SERVO_CENTER_PITCH + random(-30, 50);
            } else if (r == 1) {
                s_yaw_tgt   = SERVO_CENTER_YAW + random(-60, 60);
                s_pitch_tgt = SERVO_CENTER_PITCH + random(-15, 15);
            } else if (r == 2) {
                s_yaw_tgt   = SERVO_CENTER_YAW + ((random(2) == 0) ? 140 : -140);
                s_pitch_tgt = SERVO_CENTER_PITCH;
            } else {
                s_yaw_tgt   = SERVO_CENTER_YAW;
                s_pitch_tgt = SERVO_CENTER_PITCH;
            }
            s_next_idle = now + random(3000, 7000);
        }
    }

    s_yaw_cur   += (s_yaw_tgt   - s_yaw_cur)   * 0.4f;
    s_pitch_cur += (s_pitch_tgt - s_pitch_cur) * 0.4f;

    uint16_t yaw_pos   = (uint16_t)clamp_f(s_yaw_cur,   100, 800);
    uint16_t pitch_pos = (uint16_t)clamp_f(s_pitch_cur, 500, 920);
    scsWritePos(SERVO_ID_YAW,   yaw_pos,   200);
    scsWritePos(SERVO_ID_PITCH, pitch_pos, 200);
}
