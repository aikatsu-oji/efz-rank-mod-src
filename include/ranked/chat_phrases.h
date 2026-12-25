#pragma once
// Preset-phrase chat for the whole lobby. Only a phrase number travels over the network; every client builds the text in
// its own language (the English text here is the key of netplay::i18n::Tr, the Japanese lives in i18n_ja.cpp).
// Ids must stay stable: never renumber, only append (an unknown id from a newer client is simply not shown).
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "ranked/titles.h"

namespace ranked
{
struct ChatCat { std::string id, ja, en; };
struct ChatPhrase { int id = 0; std::string cat, ja, en; };
struct ChatCatalog
{
    std::vector<ChatCat> cats;
    std::vector<ChatPhrase> phrases;
    std::string version;
};

// The bundled list (same as the server's seed). Used until the list has been fetched from the server (GET /chat/phrases).
inline const ChatCatalog& BundledChatCatalog()
{
    static const ChatCatalog k = {
        { {"greeting", "あいさつ", "Greetings"}, {"match", "対戦", "Matches"}, {"reaction", "リアクション", "Reactions"}, {"request", "おねがい", "Requests"} },
        {
            {1, "greeting", "こんにちは！", "Hello!"}, {2, "greeting", "はじめまして。", "Nice to meet you."},
            {3, "greeting", "対戦ありがとうございました！", "Thanks for the match!"}, {4, "greeting", "いい試合でした！", "Good game!"},
            {5, "greeting", "またよろしくお願いします！", "See you again!"},
            {11, "match", "誰か対戦しませんか？", "Anyone up for a match?"}, {12, "match", "もう一戦どうですか？", "One more match?"},
            {13, "match", "次もお願いします。", "Please play the next one too."}, {14, "match", "対戦相手を探しています。", "Looking for an opponent."},
            {15, "match", "ランクマッチ、誰かいませんか？", "Ranked match, anyone?"},
            {21, "reaction", "ナイスプレイ！", "Nice play!"}, {22, "reaction", "惜しかった！", "That was close!"},
            {23, "reaction", "うーん、負けました…", "Oops, I lost."}, {24, "reaction", "強いですね！", "You're strong!"},
            {25, "reaction", "次はがんばります。", "I'll do better next time."},
            {31, "request", "手加減してください。", "Please go easy on me."}, {32, "request", "まだ初心者です。", "I'm still a beginner."},
            {33, "request", "コツを教えてください。", "Please teach me some tips."}, {34, "request", "気軽に遊びたいです。", "Just a casual game, please."},
            {35, "request", "すみません、そろそろ失礼します。", "Sorry, I have to leave."},
        },
        "bundled"
    };
    return k;
}

inline std::mutex& ChatCatalogMutex() { static std::mutex m; return m; }
inline std::shared_ptr<const ChatCatalog>& ChatCatalogSlot() { static std::shared_ptr<const ChatCatalog> c; return c; }
inline void SetChatCatalog(ChatCatalog c)
{
    std::lock_guard<std::mutex> lock(ChatCatalogMutex());
    ChatCatalogSlot() = std::make_shared<const ChatCatalog>(std::move(c));
}
// The fetched list, or the bundled one. Never null.
inline std::shared_ptr<const ChatCatalog> GetChatCatalog()
{
    {
        std::lock_guard<std::mutex> lock(ChatCatalogMutex());
        if (ChatCatalogSlot()) { return ChatCatalogSlot(); }
    }
    return std::shared_ptr<const ChatCatalog>(std::shared_ptr<void>(), &BundledChatCatalog());
}

inline const ChatPhrase* FindChatPhrase(const ChatCatalog& cat, int id)
{
    for (const ChatPhrase& p : cat.phrases) { if (p.id == id) { return &p; } }
    return nullptr;
}

// Japanese only when the UI is Japanese and the screen font can draw it; otherwise English.
template <class CanShow>
std::string ChatText(const ChatPhrase& p, bool japanese, const CanShow& canShow)
{
    return (japanese && !p.ja.empty() && canShow(p.ja)) ? p.ja : p.en;
}
template <class CanShow>
std::string ChatCatText(const ChatCat& c, bool japanese, const CanShow& canShow)
{
    return (japanese && !c.ja.empty() && canShow(c.ja)) ? c.ja : c.en;
}

// One received message. `name` already contains the sender's title when there is one.
struct ChatEntry { int64_t serverId = 0; int phrase = 0; int charId = -1; bool mine = false; std::string name; TitleRef title; };

class ChatLog
{
public:
    static ChatLog& Get() { static ChatLog l; return l; }
    void Push(const ChatEntry& e)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const ChatEntry& x : m_items) { if (x.serverId == e.serverId && e.serverId != 0) { return; } }   // history + live overlap
        m_items.push_back(e);
        while (m_items.size() > 40) { m_items.pop_front(); }
        ++m_version;
    }
    void ReplaceHistory(const std::vector<ChatEntry>& items)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_items.assign(items.begin(), items.end());
        ++m_version;
    }
    std::vector<ChatEntry> Snapshot() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return std::vector<ChatEntry>(m_items.begin(), m_items.end());
    }
    uint64_t Version() const { std::lock_guard<std::mutex> lock(m_mutex); return m_version; }
    void Clear() { std::lock_guard<std::mutex> lock(m_mutex); m_items.clear(); ++m_version; }
private:
    mutable std::mutex m_mutex;
    std::deque<ChatEntry> m_items;
    uint64_t m_version = 0;
};
}
