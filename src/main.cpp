#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <mbedtls/base64.h>
#include "avatar/avatar.h"
#include "motion/servo_motion.h"
#include "sensor/proximity.h"
#include "secrets.h"

SET_LOOP_TASK_STACK_SIZE(32 * 1024);

// ── 設定 ──────────────────────────────────────────────────────
static const int SAMPLE_RATE    = 16000;
static const int MAX_SECONDS    = 5;
static const int MAX_SAMPLES    = SAMPLE_RATE * MAX_SECONDS;
static const int SILENCE_THRESH = 300;
static const int SILENCE_FRAMES = 40;  // ×8ms = 320ms 無音で録音終了

static int16_t* s_mic_buf     = nullptr;
static int      s_mic_samples = 0;

// Vercel ゲートウェイ（STT+Claude+TTS をまとめて1回のHTTPS通信で処理）
#define GW_HOST "stackchan-gateway.vercel.app"
#define GW_PORT 443

// ── WiFi接続 ─────────────────────────────────────────────────
static void wifiConnect() {
    avatarShowStatus("WiFi connecting...");
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) delay(500);
    avatarShowStatus(WiFi.status() == WL_CONNECTED ? "touch to talk" : "WiFi FAILED");
}

// ── パイプライン：音声PCM→WAV を1回のHTTPS通信で完結 ──────────
// 速度の要：SSL ハンドシェイクを1回に削減（STT/Chat/TTS を個別呼出すると3回）
// 戻り値: true=成功（out_pcm/out_samples/out_rate に結果）, false=失敗
// 注意: 成功時 out_pcm は PSRAM 上のバッファ先頭+44byte (WAVヘッダ後)
//       呼び出し元で heap_caps_free(out_pcm - 44) ではなく
//       buf ポインタを保持するため out_pcm をそのまま free すること
static bool runPipeline(const int16_t* pcm, int samples,
                        int16_t** out_pcm, size_t* out_samples, int* out_rate) {
    // base64エンコード
    size_t raw = samples * 2;
    size_t b64_len = ((raw + 2) / 3) * 4 + 1;
    char* b64 = (char*)heap_caps_malloc(b64_len, MALLOC_CAP_SPIRAM);
    if (!b64) return false;
    size_t out_len = 0;
    mbedtls_base64_encode((unsigned char*)b64, b64_len, &out_len,
                          (const unsigned char*)pcm, raw);
    b64[out_len] = '\0';

    const char* prefix = "{\"audio\":\"";
    const char* suffix = "\"}";
    size_t body_len = strlen(prefix) + out_len + strlen(suffix);

    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(40);
    if (!client.connect(GW_HOST, GW_PORT)) {
        heap_caps_free(b64);
        avatarShowStatus("connect failed");
        return false;
    }

    client.printf("POST /api/pipeline HTTP/1.0\r\nHost: %s\r\n"
                  "Content-Type: application/json\r\nContent-Length: %u\r\n\r\n",
                  GW_HOST, body_len);
    client.print(prefix);
    for (size_t i = 0; i < out_len; i += 512) {
        client.write((uint8_t*)(b64 + i), min((size_t)512, out_len - i));
        delay(1);
    }
    client.print(suffix);
    heap_caps_free(b64);

    // ヘッダ読み取り（Content-Type で WAV か JSON エラーかを判定）
    bool isWav = false;
    uint32_t t0 = millis();
    while (millis() - t0 < 15000) {
        if (!client.available()) { delay(1); continue; }
        String line = client.readStringUntil('\n');
        line.trim();
        if (line.startsWith("Content-Type: audio/wav")) isWav = true;
        if (line.length() == 0) break;
    }

    // ボディ読み取り（最大400KB、最終データ受信から3秒でタイムアウト）
    const size_t BUF_MAX = 400 * 1024;
    uint8_t* buf = (uint8_t*)heap_caps_malloc(BUF_MAX, MALLOC_CAP_SPIRAM);
    if (!buf) { client.stop(); return false; }
    size_t buf_len = 0;
    uint32_t dl = millis() + 20000;
    while (millis() < dl && buf_len < BUF_MAX) {
        if (client.available()) {
            int n = client.read(buf + buf_len, min(client.available(), (int)(BUF_MAX - buf_len)));
            if (n > 0) { buf_len += n; dl = millis() + 3000; }
        } else if (!client.connected() && !client.available()) break;
        else delay(1);
    }
    client.stop();

    // RIFF ヘッダで WAV を確認（Content-Type より確実）
    if (buf_len > 44 && buf[0] == 'R' && buf[1] == 'I') {
        uint32_t sr = buf[24] | (buf[25]<<8) | (buf[26]<<16) | (buf[27]<<24);
        if (sr == 0) sr = 24000;
        *out_pcm     = (int16_t*)(buf + 44);
        *out_samples = (buf_len - 44) / 2;
        *out_rate    = (int)sr;
        return true;
    }

    // エラー JSON の "error" フィールドをステータスに表示
    buf[min(buf_len, BUF_MAX - 1)] = '\0';
    const char* errKey = "\"error\":\"";
    char* ep = strstr((char*)buf, errKey);
    if (ep) {
        ep += strlen(errKey);
        char* ee = strchr(ep, '"');
        if (ee) *ee = '\0';
        if (strcmp(ep, "no_speech") == 0) avatarShowStatus("no speech");
        else avatarShowStatus(ep);
    }
    heap_caps_free(buf);
    return false;
}

// ── セットアップ ─────────────────────────────────────────────
void setup() {
    auto cfg = M5.config();
    cfg.serial_baudrate = 115200;
    M5.begin(cfg);
    avatarInit();
    proximityInit();
    servoInit();
    s_mic_buf = (int16_t*)heap_caps_malloc(MAX_SAMPLES * 2, MALLOC_CAP_SPIRAM);
    auto mic_cfg = M5.Mic.config();
    mic_cfg.sample_rate = SAMPLE_RATE;
    mic_cfg.stereo      = false;
    M5.Mic.config(mic_cfg);
    wifiConnect();
}

// ── 音声パイプライン ─────────────────────────────────────────
static void runVoicePipeline() {
    s_mic_samples = 0;
    avatarSetExpression(EXPR_SURPRISED);
    avatarShowStatus("Listening...");
    M5.Mic.begin();
    delay(100);

    // 無音検出つき録音（音声開始後、320ms無音で停止）
    int  silence_count  = 0;
    bool speech_started = false;
    const int CHUNK = 128;
    while (s_mic_samples < MAX_SAMPLES) {
        if (!M5.Mic.record(&s_mic_buf[s_mic_samples], CHUNK, SAMPLE_RATE)) { delay(1); continue; }
        int32_t peak = 0;
        for (int i = s_mic_samples; i < s_mic_samples + CHUNK; i++)
            peak = max(peak, (int32_t)abs((int32_t)s_mic_buf[i]));
        s_mic_samples += CHUNK;
        if (peak > SILENCE_THRESH) { speech_started = true; silence_count = 0; }
        else if (speech_started && ++silence_count >= SILENCE_FRAMES) break;
        delay(1);
    }
    M5.Mic.end();

    if (s_mic_samples < SAMPLE_RATE / 5) {
        avatarSetExpression(EXPR_NORMAL);
        avatarShowStatus("touch to talk");
        return;
    }

    // 先頭の無音部分をトリム（STT 精度向上）
    int trim = 0;
    while (trim < s_mic_samples - 256) {
        int32_t peak = 0;
        for (int i = trim; i < trim + 256; i++)
            peak = max(peak, (int32_t)abs((int32_t)s_mic_buf[i]));
        if (peak > SILENCE_THRESH) break;
        trim += 256;
    }

    avatarSetExpression(EXPR_THINKING);
    avatarShowStatus("Processing...");

    int16_t* wav_pcm     = nullptr;
    size_t   wav_samples = 0;
    int      wav_rate    = 0;

    if (runPipeline(s_mic_buf + trim, s_mic_samples - trim,
                    &wav_pcm, &wav_samples, &wav_rate)) {
        avatarSetExpression(EXPR_HAPPY);
        avatarStartSpeaking();
        servoStartSpeaking();
        avatarShowStatus("");
        M5.Speaker.begin();
        M5.Speaker.setVolume(200);
        M5.Speaker.playRaw(wav_pcm, wav_samples, wav_rate, false, 1, 0);
        while (M5.Speaker.isPlaying()) {
            M5.update();
            avatarUpdate(true);
            servoUpdate();
            delay(33);
        }
        M5.Speaker.end();
        servoStopSpeaking();
        heap_caps_free(wav_pcm);
    } else {
        avatarSetExpression(EXPR_CONFUSED);
        delay(1500);
    }

    avatarSetExpression(EXPR_NORMAL);
    avatarShowStatus("touch to talk");
}

// ── メインループ ─────────────────────────────────────────────
static uint32_t s_prox_next = 0;
static bool     s_prox_near = false;

void loop() {
    M5.update();

    // 近接センサーを100msごとにチェック
    uint32_t now = millis();
    if (now >= s_prox_next) {
        s_prox_next = now + 100;
        bool near = proximityIsNear();
        if (near != s_prox_near) {
            s_prox_near = near;
            avatarSetExpression(near ? EXPR_SQUINT : EXPR_NORMAL);
        }
    }

    avatarUpdate(false);
    servoUpdate();

    if (M5.Touch.getCount() > 0) {
        s_prox_near = false;  // 会話中はリセット
        while (M5.Touch.getCount() > 0) { M5.update(); delay(10); }
        delay(100);
        runVoicePipeline();
        avatarSetExpression(EXPR_NORMAL);
    }
    delay(10);
}
