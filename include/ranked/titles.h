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
// Plate images (480x96 PNG on Google Drive): the file id per language. byParam: for a title that takes a parameter, key = character id or years ("1".."30").
struct TitleImages
{
    std::string ja, en;
    std::map<std::string, std::string> byParamJa, byParamEn;
};
struct TitleCatalog
{
    std::map<std::string, TitleName> titles;
    std::map<std::string, std::pair<std::string, std::string>> chars;   // id -> (ja, en)
    std::vector<std::string> order, charOrder;   // the server's order (the map above is sorted by id)
    std::string version;
    std::map<std::string, TitleImages> images;   // title id -> plate images (absent = text only)
    std::map<int, std::pair<std::string, std::string>> rankImages;   // rank number (tier) -> image (ja, en) of the rank itself, 2:1 PNG
    std::string imageUrl;                         // the download address with "{fileId}" in it; empty = no images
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

// A Drive file id as we accept it: letters, digits, '-' and '_' only (it becomes a file name and a part of an address).
// A character id as it goes into the JSON of PUT /me/title. Some ids hold a space and brackets ("Nayuki (Sleepy)"); quotes, backslashes and control characters never pass.
inline bool TitleCharOk(const std::string& id)
{
    for (const char c : id)
    {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == ' ' || c == '(' || c == ')';
        if (!ok) { return false; }
    }
    return id.size() <= 64;
}

inline bool ImageIdOk(const std::string& id)
{
    if (id.size() < 10 || id.size() > 80) { return false; }
    for (const char c : id)
    {
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) { return false; }
    }
    return true;
}

// The download address template is only accepted on Google Drive's download host, with one "{fileId}" in it.
inline bool ImageUrlOk(const std::string& url)
{
    const std::string prefix = "https://drive.usercontent.google.com/download?";
    if (url.size() > 300 || url.compare(0, prefix.size(), prefix) != 0) { return false; }
    const size_t at = url.find("{fileId}");
    if (at == std::string::npos || url.find("{fileId}", at + 1) != std::string::npos) { return false; }
    for (const char c : url) { if (static_cast<unsigned char>(c) < 33 || static_cast<unsigned char>(c) > 126 || c == '"' || c == '<' || c == '>') { return false; } }
    return true;
}

// The plate image of a displayed title: the file id for the UI language (Japanese when the language has none). Empty = no image, show the text.
inline std::string TitleImageId(const TitleCatalog& cat, const TitleRef& ref, bool japanese)
{
    if (cat.imageUrl.empty() || ref.id.empty()) { return std::string(); }
    const auto it = cat.images.find(ref.id);
    if (it == cat.images.end()) { return std::string(); }
    const TitleImages& im = it->second;
    const auto t = cat.titles.find(ref.id);
    const std::string param = t != cat.titles.end() ? t->second.param : std::string();
    if (param.empty()) { return (!japanese && !im.en.empty()) ? im.en : im.ja; }
    std::string key;
    if (param == "char") { key = ref.chr; }
    else if (param == "years" && ref.years > 0) { key = std::to_string(ref.years); }
    // No parameter given (the entry of such a title in the title list, before its character / years is chosen): the title's own image, when the server has one.
    if (key.empty()) { return (!japanese && !im.en.empty()) ? im.en : im.ja; }
    if (!japanese) { const auto e = im.byParamEn.find(key); if (e != im.byParamEn.end()) { return e->second; } }
    const auto j = im.byParamJa.find(key);
    return j != im.byParamJa.end() ? j->second : std::string();
}

// The image of a rank (not a title). Only the ranks above 10 dan are shown as an image; everything else, and a rank the server has no image for, is text (empty).
constexpr int kFirstImageTier = 20;
inline std::string RankImageId(const TitleCatalog& cat, int tier, bool japanese)
{
    if (tier < kFirstImageTier || cat.imageUrl.empty()) { return std::string(); }
    const auto it = cat.rankImages.find(tier);
    if (it == cat.rankImages.end()) { return std::string(); }
    return (!japanese && !it->second.second.empty()) ? it->second.second : it->second.first;
}

inline std::string TitleImageAddress(const TitleCatalog& cat, const std::string& fileId)
{
    if (cat.imageUrl.empty() || !ImageIdOk(fileId)) { return std::string(); }
    const size_t at = cat.imageUrl.find("{fileId}");
    if (at == std::string::npos) { return std::string(); }
    return cat.imageUrl.substr(0, at) + fileId + cat.imageUrl.substr(at + 8);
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
