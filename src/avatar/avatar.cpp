#include "avatar.h"
#include "cat_img.h"
#include <M5Unified.h>
#include <math.h>

// ── オフスクリーンスプライト ──────────────────────────────────
static LGFX_Sprite s_cv(&M5.Display);
static uint16_t*   s_catBuf = nullptr;

// ── 表示サイズ・スケール ──────────────────────────────────────
static const int   DW = 320, DH = 240;
static const float S  = 0.566f;
static const float OX = (DW - CAT_W) * 0.5f;
static const float OY = 0.0f;

// ── カラー ───────────────────────────────────────────────────
static const uint32_t C_BG   = 0xFFFFFF;
static const uint32_t C_INK  = 0x1A1A1A;
static const uint32_t C_LID  = 0xFCFCFC;
static const uint32_t C_FACE = 0x699ED5;

// ── 表情・発話状態 ────────────────────────────────────────────
static AvatarExpression s_expr    = EXPR_NORMAL;
static bool             s_talking = false;
static float            s_talkEnv = 0.0f;

// ── まばたき ─────────────────────────────────────────────────
static float    s_blinkK     = 0.0f;
static uint32_t s_blinkNext  = 0;
static uint32_t s_blinkUntil = 0;

// ── アイドルモーション ────────────────────────────────────────
static uint32_t s_startMs   = 0;
static uint32_t s_lastFrame = 0;

// ── 発話モーションビート（speaking.h参考）────────────────────
// 話しながら「こくこく」うなずき・揺れ・跳ねを行う
static float    s_beatBx    = 0.0f;  // ビートによるX追加オフセット
static float    s_beatBy    = 0.0f;  // ビートによるY追加オフセット
static float    s_beatRot   = 0.0f;  // ビートによる傾き（度）
static float    s_curBx     = 0.0f;  // EMA平滑化後の現在値
static float    s_curBy     = 0.0f;
static float    s_curRot    = 0.0f;
static uint32_t s_beatStart = 0;
static uint32_t s_beatDur   = 0;
static uint32_t s_nextBeat  = 0;
static int      s_beatType  = 0;     // 0=none 1=nod 2=wobble 3=tilt 4=jump

// ── アイドル首かしげ（idle_expression.h参考）─────────────────
static uint32_t s_nextIdleAct = 0;
static float    s_idleTiltTarget = 0.0f;  // 目標傾き
static float    s_curIdleTilt   = 0.0f;

// ── ステータス ────────────────────────────────────────────────
static char         s_status[64] = "";
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void redraw(float t, float bx, float by, float rot);

// ── 座標変換 ─────────────────────────────────────────────────
static inline int SX(float ix, float bx) { return (int)(OX + ix * S + bx); }
static inline int SY(float iy, float by) { return (int)(OY + iy * S + by); }

// ── ベジェ太線 ───────────────────────────────────────────────
static void drawBezier(int x0, int y0, int cx, int cy, int x1, int y1,
                        int thickness, uint32_t color) {
    int px = x0, py = y0, half = thickness / 2;
    for (int i = 1; i <= 16; i++) {
        float t = (float)i / 16, u = 1.0f - t;
        int nx = (int)(u*u*x0 + 2*u*t*cx + t*t*x1);
        int ny = (int)(u*u*y0 + 2*u*t*cy + t*t*y1);
        float dx = nx - px, dy = ny - py;
        if (fabsf(dy) >= fabsf(dx))
            for (int o = -half; o <= half; o++) s_cv.drawLine(px+o, py, nx+o, ny, color);
        else
            for (int o = -half; o <= half; o++) s_cv.drawLine(px, py+o, nx, ny+o, color);
        px = nx; py = ny;
    }
}

// ════════════════════════════════════════════════════════════════
//  パブリック API
// ════════════════════════════════════════════════════════════════

void avatarInit() {
    M5.Display.setRotation(1);
    M5.Display.setBrightness(140);
    M5.Display.fillScreen(C_BG);
    s_cv.setColorDepth(16);
    s_cv.setPsram(true);
    s_cv.createSprite(DW, DH);
    s_catBuf = (uint16_t*)heap_caps_malloc(CAT_W * CAT_H * 2, MALLOC_CAP_SPIRAM);
    if (s_catBuf) memcpy_P(s_catBuf, cat_img, CAT_W * CAT_H * 2);
    s_startMs    = millis();
    s_blinkNext  = millis() + 3000;
    s_nextBeat   = millis() + 1000;
    s_nextIdleAct = millis() + (uint32_t)random(3000, 7000);
    redraw(0, 0, 0, 0);
}

// ── 発話開始（main.cpp から再生直前に呼ぶ）─────────────────────
void avatarStartSpeaking() {
    // 話し始めに「ぴょん」ジャンプ
    s_beatType  = 4;  // jump
    s_beatStart = millis();
    s_beatDur   = 350;
    s_nextBeat  = millis() + 600;
    s_talkEnv   = 0.0f;
}

void avatarSetExpression(AvatarExpression expr) {
    if (s_expr == expr) return;
    s_expr   = expr;
    s_blinkK = 0.0f;
    float t  = (millis() - s_startMs) * 0.001f;
    redraw(t, 0, 0, 0);
}

void avatarShowStatus(const char* text) {
    portENTER_CRITICAL(&s_mux);
    strncpy(s_status, text ? text : "", sizeof(s_status) - 1);
    portEXIT_CRITICAL(&s_mux);
    float t = (millis() - s_startMs) * 0.001f;
    redraw(t, s_curBx, s_curBy, s_curRot);
}

void avatarUpdate(bool isTalking) {
    uint32_t now = millis();
    if (now - s_lastFrame < 33) return;
    s_lastFrame = now;

    s_talking = isTalking;
    float t = (now - s_startMs) * 0.001f;

    // ── 口パクエンベロープ ──────────────────────────────────
    if (isTalking) {
        float target = 0.3f + (random(100) / 100.0f) * 0.7f;
        s_talkEnv += (target - s_talkEnv) * 0.35f;
    } else {
        s_talkEnv *= 0.65f;
    }

    // ── まばたき ────────────────────────────────────────────
    bool doBlink = (s_expr == EXPR_NORMAL || s_expr == EXPR_SAD || s_expr == EXPR_BANZAI || s_expr == EXPR_SQUINT);
    if (doBlink) {
        if (now < s_blinkUntil) {
            float phase = (float)(s_blinkUntil - now) / 150.0f;
            s_blinkK = sinf(phase * M_PI);
        } else if (now >= s_blinkNext) {
            s_blinkUntil = now + 150;
            s_blinkNext  = now + 1900 + (uint32_t)random(3600);
            s_blinkK = 0.0f;
        } else {
            s_blinkK = 0.0f;
        }
    } else {
        s_blinkK = 0.0f;
    }

    // ── 発話モーションビート ─────────────────────────────────
    // speaking.h 参考：口パクに合わせてうなずき・揺れを周期的に発生
    if (isTalking) {
        // ビートの実行
        if (s_beatType != 0) {
            float phase = fminf(1.0f, (float)(now - s_beatStart) / (float)s_beatDur);
            float env   = sinf(phase * M_PI);  // 0→1→0 の包絡線

            switch (s_beatType) {
                case 1:  // うなずき（縦に「こくっ」）
                    s_beatBx = 0;
                    s_beatBy = env * 10.0f;
                    s_beatRot = 0;
                    break;
                case 2:  // 横揺れ（首振り）
                    s_beatBx = sinf(phase * 2 * M_PI) * 7.0f;
                    s_beatBy = env * 2.0f;
                    s_beatRot = sinf(phase * 2 * M_PI) * 1.5f;
                    break;
                case 3:  // 大うなずき（元気よく）
                    s_beatBx = 0;
                    s_beatBy = env * 16.0f;
                    s_beatRot = env * 2.0f;
                    break;
                case 4:  // 話し始めジャンプ（上に「ぴょん」）
                    s_beatBx = 0;
                    s_beatBy = -env * 14.0f;
                    s_beatRot = sinf(phase * M_PI) * 1.2f;
                    break;
            }
            if (phase >= 1.0f) {
                s_beatType = 0;
                s_beatBx = 0; s_beatBy = 0; s_beatRot = 0;
            }
        }

        // 次のビートをスケジュール
        if (s_beatType == 0 && now >= s_nextBeat) {
            int r = random(100);
            if (r < 50) {
                s_beatType = 1; s_beatDur = 450;  // うなずき
            } else if (r < 80) {
                s_beatType = 2; s_beatDur = 600;  // 横揺れ
            } else {
                s_beatType = 3; s_beatDur = 550;  // 大うなずき
            }
            s_beatStart = now;
            s_nextBeat  = now + 700 + (uint32_t)random(700);  // 700〜1400ms間隔
        }

    } else {
        // 発話終了：ビートをリセット
        s_beatBx *= 0.85f;
        s_beatBy *= 0.85f;
        s_beatRot *= 0.85f;
        if (s_beatType != 0 && now - s_beatStart > s_beatDur) s_beatType = 0;
    }

    // EMAで滑らかに追従
    s_curBx  += (s_beatBx  - s_curBx)  * 0.22f;
    s_curBy  += (s_beatBy  - s_curBy)  * 0.22f;
    s_curRot += (s_beatRot - s_curRot) * 0.18f;

    // ── アイドル首かしげ（idle_expression.h 参考）────────────
    // 会話していない時に2〜6秒ごとにランダムな傾きを付ける
    if (!isTalking) {
        if (now >= s_nextIdleAct) {
            int r = random(100);
            if (r < 35) {
                s_idleTiltTarget = (random(2) ? 1 : -1) * (float)random(8, 18) * 0.1f;  // 首かしげ
            } else if (r < 60) {
                s_idleTiltTarget = 0.0f;  // 正面に戻る
            }
            // 残り40%は何もしない（キープ）
            s_nextIdleAct = now + (uint32_t)random(2000, 6000);
        }
        s_curIdleTilt += (s_idleTiltTarget - s_curIdleTilt) * 0.03f;
    } else {
        // 発話中は正面
        s_curIdleTilt *= 0.9f;
    }

    // ── アイドル揺れ（breath.h 参考）────────────────────────
    float bx = sinf(t * 0.9f) * 2.4f * S + s_curBx;
    float by = sinf(t * 1.7f) * 3.4f * S + s_curBy;

    // 発話中は口パク量に連動したジッター追加
    if (isTalking && s_talkEnv > 0.1f) {
        bx += sinf(t * 9.0f) * s_talkEnv * 1.8f;
        by += sinf(t * 5.3f) * s_talkEnv * 2.2f;
    }

    // 首かしげは rot に加算
    float rot = s_curIdleTilt + s_curRot;

    redraw(t, bx, by, rot);
}

// ════════════════════════════════════════════════════════════════
//  描画本体
// ════════════════════════════════════════════════════════════════

static void redraw(float t, float bx, float by, float rot) {
    // ── 背景 ──────────────────────────────────────────────────
    s_cv.fillSprite(C_BG);

    // ── ベース画像（傾き付きで描画）──────────────────────────
    const uint16_t* imgSrc = s_catBuf ? s_catBuf : cat_img;
    if (fabsf(rot) > 0.05f) {
        // 傾きあり：pushImageRotateZoom で回転
        float cx = OX + CAT_W * 0.5f + bx;
        float cy = OY + CAT_H * 0.5f + by;
        s_cv.pushImageRotateZoom(cx, cy, CAT_W * 0.5f, CAT_H * 0.5f,
                                  rot, 1.0f, 1.0f,
                                  CAT_W, CAT_H, imgSrc, (uint16_t)C_BG);
    } else {
        s_cv.pushImage((int)(OX + bx), (int)(OY + by), CAT_W, CAT_H, imgSrc);
    }

    // ── まぶた ────────────────────────────────────────────────
    float lidBase = 0.0f;
    if (s_expr == EXPR_SAD)      lidBase = 0.58f;
    if (s_expr == EXPR_CONFUSED) lidBase = 0.24f;

    float kL = fmaxf(lidBase, s_blinkK);
    float kR = kL;
    if (s_expr == EXPR_BANZAI)  kR = 1.08f;
    if (s_expr == EXPR_HAPPY)   { kL = 1.08f; kR = 1.08f; }
    if (s_expr == EXPR_SQUINT)  { kL = 0.72f; kR = 0.72f; }  // 半目

    auto drawLid = [&](float imgCx, float k) {
        if (k < 0.02f) return;
        float ry = 59.0f * k;
        int cx = SX(imgCx, bx), cy = SY(188.0f + ry, by);
        int rx_s = (int)(42 * S), ry_s = max(1, (int)(ry * S));
        s_cv.fillEllipse(cx, cy, rx_s, ry_s, C_LID);
    };
    drawLid(162, kL);
    drawLid(295, kR);

    // ── 表情オーバーレイ ──────────────────────────────────────
    int thick = max(3, (int)(13 * S));

    if (s_expr == EXPR_HAPPY) {
        drawBezier(SX(132,bx), SY(254,by), SX(162,bx), SY(214,by),
                   SX(192,bx), SY(254,by), thick, C_INK);
        drawBezier(SX(265,bx), SY(254,by), SX(295,bx), SY(214,by),
                   SX(325,bx), SY(254,by), thick, C_INK);
    }
    if (s_expr == EXPR_BANZAI) {
        drawBezier(SX(265,bx), SY(254,by), SX(295,bx), SY(214,by),
                   SX(325,bx), SY(254,by), thick, C_INK);
    }
    if (s_expr == EXPR_CONFUSED) {
        int bt = max(3, (int)(14 * S)), bh = bt / 2;
        for (int o = -bh; o <= bh; o++) {
            s_cv.drawLine(SX(120,bx), SY(180,by)+o, SX(200,bx), SY(206,by)+o, C_INK);
            s_cv.drawLine(SX(337,bx), SY(180,by)+o, SX(257,bx), SY(206,by)+o, C_INK);
        }
    }
    if (s_expr == EXPR_SQUINT) {
        // 半目の下まぶたライン（目を細めて見つめる）
        for (int o = -1; o <= 1; o++) {
            s_cv.drawLine(SX(120,bx), SY(238,by)+o, SX(204,bx), SY(238,by)+o, C_INK);
            s_cv.drawLine(SX(253,bx), SY(238,by)+o, SX(337,bx), SY(238,by)+o, C_INK);
        }
    }

    // ── 口アニメ ──────────────────────────────────────────────
    bool showMouth = false;
    float mO = 0, mW = 15, mC = 5;
    if (s_expr == EXPR_SURPRISED) {
        showMouth = true; mO = 16; mW = 12; mC = 2;
    } else if (s_talking && s_talkEnv > 0.05f) {
        showMouth = true;
        mO = 5.0f + s_talkEnv * 15.0f * (0.55f + 0.45f * sinf(t * 26.0f));
    }
    if (showMouth) {
        s_cv.fillRoundRect(SX(200,bx), SY(302,by),
                           (int)(58*S), (int)(30*S), (int)(11*S), C_FACE);
        s_cv.fillEllipse(SX(229,bx), SY(312+mC,by),
                         (int)(mW*S), max(1,(int)(mO*0.5f*S)), C_INK);
    }

    // ── ステータステキスト ────────────────────────────────────
    char sc[64];
    portENTER_CRITICAL(&s_mux);
    memcpy(sc, s_status, sizeof(sc));
    portEXIT_CRITICAL(&s_mux);
    if (sc[0]) {
        s_cv.setTextColor(C_INK, C_BG);
        s_cv.setTextSize(1);
        s_cv.setCursor(4, DH - 12);
        s_cv.print(sc);
    }

    s_cv.pushSprite(0, 0);
}
