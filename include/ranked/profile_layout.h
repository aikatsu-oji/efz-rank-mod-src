#pragma once
// プロフィールの画面の縦の並び（純粋な計算。ゲームに依存しない。試験: ranked_tests の TestProfileLayout）
// 箱の高さは画面の高さ H に比例し、文字の大きさは固定。小さい画面では文字のほうが勝つので、箱を中身より小さくしない。
// 箱が伸びた分は、下の行の間を少し詰めて返す（下のボタン・最近の対戦に、はみ出さないように）
namespace ranked
{
enum class BannerTitle { None, Text, Plate };

struct BannerSizes
{
    float H = 480.0f, base = 22.0f;
    bool titleRows = false;                     // 自分のプロフィール: 称号は、箱の下の別の行に出す
    BannerTitle title = BannerTitle::None;      // 箱の中に出す称号
    float name = 0.0f, titleText = 0.0f, stats = 0.0f, userId = 0.0f;   // 実際に描く文字の大きさ（0 = 出さない）
};

struct BannerLayout
{
    float height = 0.0f;
    float nameY = 0.0f, titleY = 0.0f, titleH = 0.0f, idY = 0.0f, statsY = 0.0f;   // 箱の上端から
    float proportional = 0.0f;                  // 画面に比例した高さ（これより height が大きければ、その分だけ伸びた）
};

inline BannerLayout LayoutBanner(const BannerSizes& s)
{
    BannerLayout b;
    b.nameY = 6.0f;
    float y = b.nameY + s.name;
    if (s.title != BannerTitle::None)
    {
        b.titleY = y + 6.0f;
        b.titleH = s.title == BannerTitle::Plate ? s.base * 1.6f : s.titleText + 6.0f;
        y = b.titleY + b.titleH;
    }
    b.height = (s.userId > 0.0f ? s.H * 0.02f : 0.0f) + (s.titleRows ? s.H * 0.125f : s.title == BannerTitle::None ? s.H * 0.12f : s.H * 0.165f)
        + (s.title == BannerTitle::Plate ? s.base * 0.6f : 0.0f);
    b.proportional = b.height;
    const float need = y + 4.0f + (s.userId > 0.0f ? s.userId + 3.0f : 0.0f) + s.stats + 6.0f;
    if (b.height < need) { b.height = need; }
    b.statsY = b.height - s.stats - 6.0f;
    b.idY = b.statsY - s.userId - 3.0f;
    return b;
}

// 箱より下の間隔
struct ProfileSpacing { float afterBanner = 0.0f, section = 0.0f, donutR = 0.0f, linePitch = 1.25f; };
inline ProfileSpacing SpacingBelow(const BannerSizes& s, const BannerLayout& b)
{
    ProfileSpacing p;
    p.afterBanner = s.H * 0.014f;
    p.section = s.H * (s.titleRows ? 0.004f : 0.008f);
    p.donutR = s.H * 0.058f;
    // 伸びた分を、間隔から順に返す。伸びていなければ、そのまま
    float over = b.height - b.proportional;
    const auto give = [&over](float& v, float least, float times)
    {
        if (over <= 0.0f || v <= least) { return; }
        const float cut = (v - least) * times < over ? v - least : over / times;
        v -= cut; over -= cut * times;
    };
    give(p.afterBanner, 4.0f, 1.0f);
    give(p.section, 1.0f, 2.0f);
    give(p.donutR, s.base, 2.0f);                   // 使用キャラの円
    float line = s.base * 0.92f * p.linePitch;      // 戦績の 3 行
    give(line, s.base * 0.92f * 1.05f, 3.0f);
    p.linePitch = over < b.height - b.proportional ? line / (s.base * 0.92f) : p.linePitch;
    return p;
}
}
