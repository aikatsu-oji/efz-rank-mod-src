// 元のトレーニングへ戻している間（画面を隠している間）だけ、このゲームの音を消す。ここは判断だけ（テストから使う）。
// Windows は、アプリごとの消音を覚える: 消したまま落ちると、次に起動しても無音になる。だから、消したものを控えておき、次の起動で戻す
#pragma once

#include <cstdint>
#include <set>
#include <string>

namespace ranked
{
constexpr uint64_t kMuteLimitMs = 45000;   // 戻すのをあきらめる時間（40 秒）より、少し長く

// 消していてよいか
class MuteHold
{
public:
    bool Want(uint64_t nowMs, bool covering)
    {
        if (!covering) { m_on = false; return false; }
        if (!m_on) { m_on = true; m_startMs = nowMs; }
        return nowMs - m_startMs < kMuteLimitMs;
    }

private:
    bool m_on = false;
    uint64_t m_startMs = 0;
};

// こちらが消した音の控え。id は、起動し直しても変わらない名前（1 行に 1 つで保存する）
class MuteLedger
{
public:
    // この音を、いま消すべきか。前から消えていて、こちらが消したのでなければ、触らない
    bool Take(const std::string& id, bool mutedNow)
    {
        if (mutedNow) { return false; }
        m_ids.insert(id);
        return true;
    }
    bool Owns(const std::string& id) const { return m_ids.count(id) != 0; }
    void Release(const std::string& id) { m_ids.erase(id); }
    bool Empty() const { return m_ids.empty(); }
    std::string Save() const
    {
        std::string s;
        for (const std::string& id : m_ids) { s += id + "\n"; }
        return s;
    }
    void Load(const std::string& text)
    {
        m_ids.clear();
        std::string line;
        for (const char c : text + "\n")
        {
            if (c == '\r') { continue; }
            if (c != '\n') { line += c; continue; }
            if (!line.empty()) { m_ids.insert(line); }
            line.clear();
        }
    }

private:
    std::set<std::string> m_ids;
};
}
