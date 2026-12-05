#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace peek::core {

enum class JsonKind : std::uint8_t {
    Null = 0,
    Bool,
    Number,
    String,
    Array,
    Object,
};

struct JsonValue {
    JsonKind kind{JsonKind::Null};
    bool bool_val{false};
    double num_val{0.0};
    std::int64_t int_val{0};
    bool is_integer{false};
    std::string str_val;
    std::vector<JsonValue> arr_val;
    std::vector<std::pair<std::string, JsonValue>> obj_val;

    [[nodiscard]] static JsonValue MakeNull() noexcept { return {}; }
    [[nodiscard]] static JsonValue MakeBool(bool b) noexcept;
    [[nodiscard]] static JsonValue MakeInt(std::int64_t v) noexcept;
    [[nodiscard]] static JsonValue MakeNumber(double v) noexcept;
    [[nodiscard]] static JsonValue MakeString(std::string_view s);
    [[nodiscard]] static JsonValue MakeArray(std::vector<JsonValue> items = {});
    [[nodiscard]] static JsonValue MakeObject(std::vector<std::pair<std::string, JsonValue>> fields = {});

    [[nodiscard]] bool IsNull() const noexcept { return kind == JsonKind::Null; }
    [[nodiscard]] bool IsBool() const noexcept { return kind == JsonKind::Bool; }
    [[nodiscard]] bool IsNumber() const noexcept { return kind == JsonKind::Number; }
    [[nodiscard]] bool IsString() const noexcept { return kind == JsonKind::String; }
    [[nodiscard]] bool IsArray() const noexcept { return kind == JsonKind::Array; }
    [[nodiscard]] bool IsObject() const noexcept { return kind == JsonKind::Object; }

    [[nodiscard]] const JsonValue* Find(std::string_view key) const noexcept;
    [[nodiscard]] std::string GetString(std::string_view key, std::string_view fallback = {}) const;
    [[nodiscard]] std::int64_t GetInt(std::string_view key, std::int64_t fallback = 0) const noexcept;
    [[nodiscard]] bool GetBool(std::string_view key, bool fallback = false) const noexcept;
    [[nodiscard]] std::vector<std::string> GetStringArray(std::string_view key) const;

    void SetField(std::string_view key, JsonValue val);
};

struct McpIncomingRequest {
    bool has_id{false};
    std::string id_raw_json{"null"}; // Preserves exact JSON literal ("1", "\"abc\"", etc.)
    std::string method;
    JsonValue params;
};

struct McpToolCallResult {
    bool is_error{false};
    std::string text_utf8;
    std::string image_base64;
    std::string image_mime_type{"image/jpeg"};
};

class McpProtocol {
public:
    [[nodiscard]] static std::optional<JsonValue> ParseJson(std::string_view text);
    [[nodiscard]] static std::string SerializeJson(const JsonValue& val);
    [[nodiscard]] static std::string EscapeJsonString(std::string_view raw_utf8);

    [[nodiscard]] static std::optional<McpIncomingRequest> ParseJsonRpcLine(std::string_view line);

    [[nodiscard]] static std::string BuildInitializeResponse(
        std::string_view id_raw_json,
        std::string_view requested_protocol_version);

    [[nodiscard]] static std::string BuildPongResponse(std::string_view id_raw_json);

    [[nodiscard]] static std::string BuildToolsListResponse(std::string_view id_raw_json);

    [[nodiscard]] static std::string BuildToolCallResponse(
        std::string_view id_raw_json,
        const McpToolCallResult& result);

    [[nodiscard]] static std::string BuildErrorResponse(
        std::string_view id_raw_json,
        int code,
        std::string_view message_utf8);
};

} // namespace peek::core
