#pragma once
// Concerto 版と共有する設定（%APPDATA%\efzrank\config.json、開発は config_dev.json）の、読み取り。
// 設計: docs/ゲーム内ランクマッチ設計.md（名前・トークンは Concerto 版と同じものを使う）。
// トークンは、ログにも画面にも出さない（このヘッダーの関数も、トークンを文字列に整形して返さない）。
#include <string>

namespace ranked
{
struct RankConfig
{
    bool loaded = false;          // ファイルを読めた
    std::string serverUrl;        // 例: https://…（末尾の / は除く）
    std::string playerName;
    std::string token;            // 取り扱い注意
    std::string udpHost;          // UDP（STUN・中継）サーバー。省略時は serverUrl のホスト
    int udpPort = 18081;          // 省略時は本番の 18081（開発は config に 28081）
    bool autoAccept = true;       // 成立したら、確認せずに承諾（MOD の既定。config.json の auto_accept は、ランチャーのもので、引き継がない）
    bool uploadReplays = false;   // Concerto 版の設定（upload_replays）: 試合のリプレイを送ることに同意
    bool registered() const { return !token.empty() && !playerName.empty(); }
};

// dev=false: config.json（本番）、dev=true: config_dev.json。
// directoryOverride が空でなければ、%APPDATA%\efzrank の代わりに、そのフォルダを読む（試験用）。
bool LoadRankConfig(RankConfig* out, bool dev = false, const std::wstring& directoryOverride = std::wstring());

// 登録（名前の入力 → サーバーに登録 → トークンを受け取る）の前は、config.json が無くてもよい。そのときの、既定のサーバー。
// 本番: https://133-167-68-44.sslip.io（UDP 18081）、開発: 手元のトンネル http://127.0.0.1:28080（UDP 28081）。
void ApplyDefaultConfig(RankConfig* cfg, bool dev);

// 登録した名前とトークンを、config.json（開発は config_dev.json）に書く。すでにファイルがあれば、ほかの項目（ランチャーの設定）は、そのまま残す。
// ファイルが無ければ、既定のサーバーを入れて作る。書けたら true（一時ファイルに書いてから、置き換える）。
bool SaveRegistration(const std::string& name, const std::string& token, bool dev, const std::wstring& directoryOverride = std::wstring());

// Development switch for the in-game client: environment variable EFZ_RANK_ENV=dev (reads config_dev.json and allows searching).
bool UseDevConfig();

// mod 版だけの設定（自動承諾・リプレイ送信）。Concerto 版の config.json には書き込まない（トークンなどを壊さないため）。
// ファイルが無ければ false（そのとき、呼び出し側は config の auto_accept / upload_replays を初期値にする）。
//
// 0.1.38 までは、ランチャーから引き継いだ「確認する」（auto_accept=false）を、本人が選んでいなくても、ほかの設定と一緒に保存していた。
// そのため、版の印（settings_version）が無いファイルは、一度だけ、自動承諾に戻して、印を付けて保存し直す。ほかの設定は変えない。
// 印があるファイルは、本人の選択として、そのまま読む。保存できなければ、この回は自動承諾で動き、次に読むときに、もう一度試す。
enum class ModSettingsMigration { None, Marked, Reset, SaveFailed };   // Marked: 印を付けただけ / Reset: 自動承諾に戻した
bool LoadModSettings(bool* autoAccept, bool* uploadReplays, bool dev, const std::wstring& directoryOverride = std::wstring(), std::string* character = nullptr, ModSettingsMigration* migration = nullptr, bool* returnTraining = nullptr);
bool SaveModSettings(bool autoAccept, bool uploadReplays, bool dev, const std::wstring& directoryOverride = std::wstring(), const std::string& character = std::string(), bool returnTraining = true);   // character: 「キャラクター」タブで選んだキャラの key（空 = 選んでいない）

// Test hook: environment variable EFZ_RANK_CONFIG_DIR points the client at another folder (a second game instance with its own account).
std::wstring ConfigDirOverrideFromEnv();
}
