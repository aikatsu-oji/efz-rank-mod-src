#pragma once
// Title ids come from the server; names live here (English) and in i18n_ja.cpp (Japanese).
// Order must match server/src/titles.ts. Unknown ids give an empty name (the title is simply not shown).
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ranked
{
inline const char* TitleEnglish(const std::string& id)
{
    struct E { const char* id; const char* en; };
    static const E kTitles[] = {
        {"rookie", "Rookie"}, {"beginner", "Beginner"}, {"fawn", "Newborn Fawn"},
        {"char_worry", "Undecided on a Character"}, {"no_mid", "No Mid Attacks"},
        {"shallow_chap", "Shallow Chap Player"},
        // These three take a parameter (character name / years): the text has %s or %d.
        {"veteran_char", "Veteran %s Player"}, {"char_love", "%s love"}, {"years_warrior", "%d-Year Veteran"}, {"first_game", "First Battle"}, {"first_win", "First Win"},
        {"free_fan", "Free Match Fan"}, {"regular", "Regular"}, {"veteran", "Veteran"},
        {"certified", "Certified"}, {"streak3", "3 Win Streak"}, {"streak5", "5 Win Streak"},
        {"dan1", "1st Dan"}, {"dan5", "5th Dan"}, {"dan10", "10th Dan"}, {"top_winner", "Top Winner"},
    };
    for (const E& e : kTitles) { if (id == e.id) { return e.en; } }
    return "";
}

// ---- The title catalog from the server (GET /titles). Names come from the server, so titles added later show up
// without a mod update. When the catalog has not been fetched, the bundled names above are used.
// A player's displayed title: the id, plus the parameter that the title takes (character name or years).
struct TitleRef
{
    std::string id;
    std::string chr;     // veteran_char / char_love
    int years = 0;       // years_warrior
};

struct TitleName { std::string ja, en, param; };   // param: "char", "years" or ""
struct TitleCatalog
{
    std::map<std::string, TitleName> titles;
    std::map<std::string, std::pair<std::string, std::string>> chars;   // id -> (ja, en)
    std::vector<std::string> order, charOrder;   // the server's order (the map above is sorted by id)
    std::string version;
};

inline std::mutex& CatalogMutex() { static std::mutex m; return m; }
inline std::shared_ptr<const TitleCatalog>& CatalogSlot() { static std::shared_ptr<const TitleCatalog> c; return c; }
inline void SetTitleCatalog(TitleCatalog c)
{
    std::lock_guard<std::mutex> lock(CatalogMutex());
    CatalogSlot() = std::make_shared<const TitleCatalog>(std::move(c));
}
inline std::shared_ptr<const TitleCatalog> GetTitleCatalog()
{
    std::lock_guard<std::mutex> lock(CatalogMutex());
    return CatalogSlot();
}

// Replace the first "%s" by value. The template comes from the server, so it is never used as a printf format.
inline std::string FillParam(const std::string& tmpl, const std::string& value)
{
    const size_t at = tmpl.find("%s");
    if (at == std::string::npos) { return tmpl; }
    return tmpl.substr(0, at) + value + tmpl.substr(at + 2);
}

// The text of a title for the catalog. Empty = do not show it (unknown id, or its parameter is missing).
// japanese: the UI language. canShow(text): can the screen font draw the Japanese text? When it cannot, the title is not shown (empty).
inline std::string CatalogTitleText(const TitleCatalog& cat, const std::string& id, bool japanese,
                                    const std::string& titleChar, int titleYears,
                                    const std::function<bool(const std::string&)>& canShow)
{
    const auto it = cat.titles.find(id);
    if (it == cat.titles.end()) { return std::string(); }
    const TitleName& t = it->second;
    std::string jaParam, enParam;
    if (t.param == "char")
    {
        const auto c = cat.chars.find(titleChar);
        if (c == cat.chars.end()) { return std::string(); }
        jaParam = c->second.first;
        enParam = c->second.second;
    }
    else if (t.param == "years")
    {
        if (titleYears <= 0 || titleYears > 99) { return std::string(); }
        jaParam = enParam = std::to_string(titleYears);
    }
    if (japanese && !t.ja.empty())
    {
        const std::string ja = FillParam(t.ja, jaParam);
        // A name the screen cannot draw is not a title here: show nothing (no English stand-in on the Japanese screen).
        return (!canShow || canShow(ja)) ? ja : std::string();
    }
    return FillParam(t.en.empty() ? t.ja : t.en, enParam);
}
}  // namespace ranked
