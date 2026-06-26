#pragma once
#include <Arduino.h>

enum AvatarExpression {
    EXPR_NORMAL,
    EXPR_HAPPY,      // 笑顔・目が細い・口角上がる
    EXPR_SAD,        // しょんぼり・目が垂れる・口が下がる
    EXPR_THINKING,   // ? マーク浮遊・目線が斜め上
    EXPR_CONFUSED,   // 汗マーク
    EXPR_SURPRISED,  // びっくり目・O口
    EXPR_BANZAI,     // 万歳（両腕を上げる）
    EXPR_EYECOVER,   // 目隠し（手で顔を隠す）
    EXPR_SQUINT,     // 目を細める（手が近づいたとき）
};

void avatarInit();
void avatarUpdate(bool isTalking);
void avatarSetExpression(AvatarExpression expr);
void avatarShowStatus(const char* text);
void avatarStartSpeaking();  // 発話開始（ジャンプアニメ＋ビートリセット）
