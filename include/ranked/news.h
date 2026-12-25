#pragma once
// マルチメニューの「お知らせ」: 配布元は、Google ドライブの公開フォルダーにある Google ドキュメント（テキストとして取り出す）。
// ここは、取り出したテキストを、画面に出す行の並びに直すところだけ（通信・ファイル・描画は、ほかで）。
//   ・「//」で始まる行は、書く人向けの説明。ゲームには出さない
//   ・「■」で始まる行は、見出し
//   ・空行は、続いても1行にまとめる。先頭と末尾の空行は、捨てる
// hash は、出す内容の指紋（0 = 出す内容が無い）。既読かどうかは、最後に読んだ指紋と比べて決める。
#include <cstdint>
#include <string>
#include <vector>

namespace ranked
{
struct NewsLine { bool heading = false; std::string text; };   // text が空 = 空行
struct NewsDoc { std::vector<NewsLine> lines; uint64_t hash = 0; };

constexpr size_t kNewsMaxBytes = 64u * 1024u;   // これより大きい文書は、使わない
constexpr size_t kNewsMaxLines = 300;           // これより先の行は、捨てる
constexpr size_t kNewsMaxLineBytes = 900;       // 1行は、ここまで（UTF-8 の文字の途中では切らない）

// 読めたら true（出す行が1つも無くても true。そのときは lines が空で、hash は 0）。
// 文書ではないもの（ログインのページなどの HTML、大きすぎるもの）は false。
inline bool ParseNews(const std::string& raw, NewsDoc* out)
{
    if (out == nullptr) { return false; }
    out->lines.clear();
    out->hash = 0;
    if (raw.size() > kNewsMaxBytes) { return false; }
    size_t pos = 0;
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF && static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF) { pos = 3; }
    {
        size_t p = pos;
        while (p < raw.size() && (raw[p] == ' ' || raw[p] == '\t' || raw[p] == '\r' || raw[p] == '\n')) { ++p; }
        if (p < raw.size() && raw[p] == '<') { return false; }   // HTML（公開が止まっているときの、ログインのページなど）
    }
    // 行の前後の空白を取る。全角の空白（E3 80 80）も、空白として扱う
    auto trim = [](std::string s) {
        for (;;)
        {
            if (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) { s.pop_back(); continue; }
            if (s.size() >= 3 && s.compare(s.size() - 3, 3, "\xE3\x80\x80") == 0) { s.erase(s.size() - 3); continue; }
            break;
        }
        size_t b = 0;
        for (;;)
        {
            if (b < s.size() && (s[b] == ' ' || s[b] == '\t')) { ++b; continue; }
            if (s.size() >= b + 3 && s.compare(b, 3, "\xE3\x80\x80") == 0) { b += 3; continue; }
            break;
        }
        return s.substr(b);
    };
    bool lastBlank = true;   // 先頭の空行は、入れない
    while (pos <= raw.size() && out->lines.size() < kNewsMaxLines)
    {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) { nl = raw.size(); }
        std::string line = trim(raw.substr(pos, nl - pos));
        pos = nl + 1;
        for (char& ch : line) { if (static_cast<unsigned char>(ch) < 0x20) { ch = ' '; } }   // タブなどの制御文字は、空白に
        if (line.compare(0, 2, "//") == 0) { if (nl >= raw.size()) { break; } continue; }
        NewsLine row;
        if (line.compare(0, 3, "\xE2\x96\xA0") == 0) { row.heading = true; line = trim(line.substr(3)); if (line.empty()) { if (nl >= raw.size()) { break; } continue; } }
        if (line.size() > kNewsMaxLineBytes)
        {
            size_t cut = kNewsMaxLineBytes;
            while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) { --cut; }
            line.erase(cut);
        }
        if (line.empty())
        {
            if (!lastBlank) { out->lines.push_back(NewsLine()); lastBlank = true; }
        }
        else
        {
            row.text = line;
            out->lines.push_back(row);
            lastBlank = false;
        }
        if (nl >= raw.size()) { break; }
    }
    while (!out->lines.empty() && out->lines.back().text.empty()) { out->lines.pop_back(); }
    if (out->lines.empty()) { return true; }
    uint64_t h = 1469598103934665603ull;   // FNV-1a（64ビット）
    auto mix = [&h](unsigned char c) { h ^= c; h *= 1099511628211ull; };
    for (const NewsLine& l : out->lines)
    {
        mix(l.heading ? 'H' : 'T');
        for (char ch : l.text) { mix(static_cast<unsigned char>(ch)); }
        mix('\n');
    }
    out->hash = (h == 0) ? 1 : h;
    return true;
}
}
