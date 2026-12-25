#pragma once
// ランク機能用の、小さな JSON 読み取り（読み取り専用）。サーバーの応答と config.json を読むためだけに使う。
// 対応: オブジェクト・配列・文字列（\uXXXX と代用対）・数・真偽・null。深さは 32 まで。不正な入力は、失敗を返す（例外なし）。
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ranked::json
{
struct Value
{
    enum class Type { Null, Bool, Number, String, Array, Object };
    Type type = Type::Null;
    bool boolean = false;
    double number = 0.0;
    std::string string;
    std::vector<Value> array;
    std::map<std::string, Value> object;

    bool IsObject() const { return type == Type::Object; }
    bool IsArray() const { return type == Type::Array; }
    const Value* Find(const std::string& key) const;   // オブジェクトでなければ nullptr
    std::string StringOr(const std::string& key, const std::string& fallback = std::string()) const;
    double NumberOr(const std::string& key, double fallback = 0.0) const;
    bool BoolOr(const std::string& key, bool fallback = false) const;
};

bool Parse(const std::string& text, Value* out);
}
