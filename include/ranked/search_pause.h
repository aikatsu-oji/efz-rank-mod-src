#pragma once
// サーバーが、探索を休ませたとき（queue.paused）の、判断と文面（画面に触れない。テストできる）。
// 本人側の失敗（辞退・承諾なし・接続の失敗）が続くと、サーバーは、しばらく組まない。MOD は、探索を OFF にして、残り時間を伝える。
// 時間が来ても、自動では探し直さない。ランチャーの rank/pausegate.py と、同じ動きにそろえる。
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ranked
{
namespace json { struct Value; }

struct SearchPause
{
    std::string reason;
    std::string contact;     // 問い合わせ先（1 行。空なら出さない）
    uint64_t untilMs = 0;    // また探せる時刻
    bool Active(uint64_t nowMs) const { return nowMs < untilMs; }
    int MinutesLeft(uint64_t nowMs) const;   // 切り上げ。休止中でなければ 0
};

SearchPause ParseSearchPause(const json::Value& v, uint64_t nowMs);

enum class PauseText { Stopped, Still };   // いま止まった / 休止中に、探そうとした
std::vector<std::string> PauseLines(const SearchPause& p, uint64_t nowMs, PauseText kind, const std::function<std::string(const char*)>& tr);

// 画面の知らせを、いつまで出すか。席を外している間に止まることが多いので、時間だけでは消さない:
// 見える状態で 12 秒たち、そのうえ、操作があってから 6 秒たったら、消す。
class PauseNotice
{
public:
    static constexpr uint64_t kMinVisibleMs = 12000, kAfterInputMs = 6000;
    void Show(PauseText kind) { m_on = true; m_kind = kind; m_visibleMs = 0; m_lastMs = 0; m_inputMs = 0; }
    void Hide() { m_on = false; }
    bool On() const { return m_on; }
    PauseText Kind() const { return m_kind; }
    void Tick(uint64_t nowMs, bool visible, bool input);
private:
    bool m_on = false;
    PauseText m_kind = PauseText::Stopped;
    uint64_t m_visibleMs = 0, m_lastMs = 0, m_inputMs = 0;
};
}
