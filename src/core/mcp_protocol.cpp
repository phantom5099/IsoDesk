#include "core/mcp_protocol.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <format>

namespace peek::core {

JsonValue JsonValue::MakeBool(bool b) noexcept {
    JsonValue v{};
    v.kind = JsonKind::Bool;
    v.bool_val = b;
    return v;
}

JsonValue JsonValue::MakeInt(std::int64_t n) noexcept {
    JsonValue v{};
    v.kind = JsonKind::Number;
    v.int_val = n;
    v.num_val = static_cast<double>(n);
    v.is_integer = true;
    return v;
}

JsonValue JsonValue::MakeNumber(double n) noexcept {
    JsonValue v{};
    v.kind = JsonKind::Number;
    v.num_val = n;
    v.int_val = static_cast<std::int64_t>(n);
    v.is_integer = false;
    return v;
}

JsonValue JsonValue::MakeString(std::string_view s) {
    JsonValue v{};
    v.kind = JsonKind::String;
    v.str_val.assign(s);
    return v;
}

JsonValue JsonValue::MakeArray(std::vector<JsonValue> items) {
    JsonValue v{};
    v.kind = JsonKind::Array;
    v.arr_val = std::move(items);
    return v;
}

JsonValue JsonValue::MakeObject(std::vector<std::pair<std::string, JsonValue>> fields) {
    JsonValue v{};
    v.kind = JsonKind::Object;
    v.obj_val = std::move(fields);
    return v;
}

const JsonValue* JsonValue::Find(std::string_view key) const noexcept {
    if (kind != JsonKind::Object) {
        return nullptr;
    }
    for (const auto& [k, v] : obj_val) {
        if (k == key) {
            return &v;
        }
    }
    return nullptr;
}

std::string JsonValue::GetString(std::string_view key, std::string_view fallback) const {
    const JsonValue* f = Find(key);
    if (f != nullptr && f->kind == JsonKind::String) {
        return f->str_val;
    }
    return std::string(fallback);
}

std::int64_t JsonValue::GetInt(std::string_view key, std::int64_t fallback) const noexcept {
    const JsonValue* f = Find(key);
    if (f == nullptr) {
        return fallback;
    }
    if (f->kind == JsonKind::Number) {
        return f->is_integer ? f->int_val : static_cast<std::int64_t>(std::llround(f->num_val));
    }
    return fallback;
}

bool JsonValue::GetBool(std::string_view key, bool fallback) const noexcept {
    const JsonValue* f = Find(key);
    if (f != nullptr && f->kind == JsonKind::Bool) {
        return f->bool_val;
    }
    return fallback;
}

std::vector<std::string> JsonValue::GetStringArray(std::string_view key) const {
    std::vector<std::string> out;
    const JsonValue* f = Find(key);
    if (f == nullptr || f->kind != JsonKind::Array) {
        return out;
    }
    for (const auto& item : f->arr_val) {
        if (item.kind == JsonKind::String) {
            out.push_back(item.str_val);
        }
    }
    return out;
}

void JsonValue::SetField(std::string_view key, JsonValue val) {
    if (kind != JsonKind::Object) {
        kind = JsonKind::Object;
        obj_val.clear();
    }
    for (auto& [k, v] : obj_val) {
        if (k == key) {
            v = std::move(val);
            return;
        }
    }
    obj_val.emplace_back(std::string(key), std::move(val));
}

namespace {

void AppendUtf8Codepoint(std::string& out, std::uint32_t cp) {
    if (cp <= 0x7FU) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | ((cp >> 6U) & 0x1FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | ((cp >> 12U) & 0x0FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    } else if (cp <= 0x10FFFFU) {
        out.push_back(static_cast<char>(0xF0U | ((cp >> 18U) & 0x07U)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
    }
}

int HexVal(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

class JsonParser {
public:
    explicit JsonParser(std::string_view src) noexcept : src_(src) {}

    std::optional<JsonValue> ParseDocument() {
        SkipWs();
        auto v = ParseValue(0);
        if (!v) return std::nullopt;
        SkipWs();
        if (pos_ != src_.size()) return std::nullopt;
        return v;
    }

private:
    std::string_view src_;
    std::size_t pos_{0};

    void SkipWs() noexcept {
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool MatchLiteral(std::string_view lit) noexcept {
        if (src_.substr(pos_).starts_with(lit)) {
            pos_ += lit.size();
            return true;
        }
        return false;
    }

    bool ParseHex4(std::uint32_t& out) noexcept {
        if (pos_ + 4U > src_.size()) return false;
        std::uint32_t acc = 0;
        for (int i = 0; i < 4; ++i) {
            const int h = HexVal(src_[pos_ + static_cast<std::size_t>(i)]);
            if (h < 0) return false;
            acc = (acc << 4U) | static_cast<std::uint32_t>(h);
        }
        pos_ += 4U;
        out = acc;
        return true;
    }

    std::optional<std::string> ParseString() {
        if (pos_ >= src_.size() || src_[pos_] != '"') return std::nullopt;
        ++pos_;
        std::string out;
        while (pos_ < src_.size()) {
            const char c = src_[pos_++];
            if (c == '"') {
                return out;
            }
            if (static_cast<unsigned char>(c) < 0x20U) {
                return std::nullopt;
            }
            if (c != '\\') {
                out.push_back(c);
                continue;
            }
            if (pos_ >= src_.size()) return std::nullopt;
            const char esc = src_[pos_++];
            switch (esc) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t u1 = 0;
                    if (!ParseHex4(u1)) return std::nullopt;
                    if (u1 >= 0xD800U && u1 <= 0xDBFFU) {
                        if (pos_ + 2U <= src_.size() && src_[pos_] == '\\' && src_[pos_ + 1U] == 'u') {
                            pos_ += 2U;
                            std::uint32_t u2 = 0;
                            if (!ParseHex4(u2) || u2 < 0xDC00U || u2 > 0xDFFFU) {
                                return std::nullopt;
                            }
                            const std::uint32_t cp =
                                0x10000U + (((u1 - 0xD800U) << 10U) | (u2 - 0xDC00U));
                            AppendUtf8Codepoint(out, cp);
                        } else {
                            return std::nullopt;
                        }
                    } else {
                        AppendUtf8Codepoint(out, u1);
                    }
                    break;
                }
                default:
                    return std::nullopt;
            }
        }
        return std::nullopt;
    }

    std::optional<JsonValue> ParseNumber() {
        const std::size_t start = pos_;
        if (pos_ < src_.size() && src_[pos_] == '-') ++pos_;
        if (pos_ >= src_.size()) return std::nullopt;
        if (src_[pos_] == '0') {
            ++pos_;
        } else if (src_[pos_] >= '1' && src_[pos_] <= '9') {
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        } else {
            return std::nullopt;
        }

        bool is_float = false;
        if (pos_ < src_.size() && src_[pos_] == '.') {
            is_float = true;
            ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') return std::nullopt;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }
        if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
            is_float = true;
            ++pos_;
            if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) ++pos_;
            if (pos_ >= src_.size() || src_[pos_] < '0' || src_[pos_] > '9') return std::nullopt;
            while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '9') ++pos_;
        }

        const std::string_view token = src_.substr(start, pos_ - start);
        if (!is_float) {
            std::int64_t iv = 0;
            const auto [ptr, ec] = std::from_chars(token.data(), token.data() + token.size(), iv);
            if (ec == std::errc{} && ptr == token.data() + token.size()) {
                return JsonValue::MakeInt(iv);
            }
        }
        std::string tmp(token);
        char* end_p = nullptr;
        const double dv = std::strtod(tmp.c_str(), &end_p);
        if (end_p == tmp.c_str() + tmp.size()) {
            return JsonValue::MakeNumber(dv);
        }
        return std::nullopt;
    }

    std::optional<JsonValue> ParseValue(int depth) {
        if (depth > 48) return std::nullopt;
        SkipWs();
        if (pos_ >= src_.size()) return std::nullopt;

        const char c = src_[pos_];
        if (c == 'n') {
            if (MatchLiteral("null")) return JsonValue::MakeNull();
            return std::nullopt;
        }
        if (c == 't') {
            if (MatchLiteral("true")) return JsonValue::MakeBool(true);
            return std::nullopt;
        }
        if (c == 'f') {
            if (MatchLiteral("false")) return JsonValue::MakeBool(false);
            return std::nullopt;
        }
        if (c == '"') {
            auto s = ParseString();
            if (!s) return std::nullopt;
            return JsonValue::MakeString(*s);
        }
        if (c == '[') {
            ++pos_;
            SkipWs();
            std::vector<JsonValue> items;
            if (pos_ < src_.size() && src_[pos_] == ']') {
                ++pos_;
                return JsonValue::MakeArray(std::move(items));
            }
            for (;;) {
                auto elem = ParseValue(depth + 1);
                if (!elem) return std::nullopt;
                items.push_back(std::move(*elem));
                SkipWs();
                if (pos_ >= src_.size()) return std::nullopt;
                if (src_[pos_] == ']') {
                    ++pos_;
                    return JsonValue::MakeArray(std::move(items));
                }
                if (src_[pos_] != ',') return std::nullopt;
                ++pos_;
            }
        }
        if (c == '{') {
            ++pos_;
            SkipWs();
            std::vector<std::pair<std::string, JsonValue>> fields;
            if (pos_ < src_.size() && src_[pos_] == '}') {
                ++pos_;
                return JsonValue::MakeObject(std::move(fields));
            }
            for (;;) {
                SkipWs();
                auto key = ParseString();
                if (!key) return std::nullopt;
                SkipWs();
                if (pos_ >= src_.size() || src_[pos_] != ':') return std::nullopt;
                ++pos_;
                auto val = ParseValue(depth + 1);
                if (!val) return std::nullopt;
                fields.emplace_back(std::move(*key), std::move(*val));
                SkipWs();
                if (pos_ >= src_.size()) return std::nullopt;
                if (src_[pos_] == '}') {
                    ++pos_;
                    return JsonValue::MakeObject(std::move(fields));
                }
                if (src_[pos_] != ',') return std::nullopt;
                ++pos_;
            }
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            return ParseNumber();
        }
        return std::nullopt;
    }
};

void SerializeImpl(const JsonValue& v, std::string& out) {
    switch (v.kind) {
        case JsonKind::Null:
            out += "null";
            return;
        case JsonKind::Bool:
            out += (v.bool_val ? "true" : "false");
            return;
        case JsonKind::Number:
            if (v.is_integer) {
                out += std::format("{}", v.int_val);
            } else if (std::isfinite(v.num_val)) {
                out += std::format("{}", v.num_val);
            } else {
                out += "0";
            }
            return;
        case JsonKind::String:
            out.push_back('"');
            out += McpProtocol::EscapeJsonString(v.str_val);
            out.push_back('"');
            return;
        case JsonKind::Array:
            out.push_back('[');
            for (std::size_t i = 0; i < v.arr_val.size(); ++i) {
                if (i > 0) out.push_back(',');
                SerializeImpl(v.arr_val[i], out);
            }
            out.push_back(']');
            return;
        case JsonKind::Object:
            out.push_back('{');
            for (std::size_t i = 0; i < v.obj_val.size(); ++i) {
                if (i > 0) out.push_back(',');
                out.push_back('"');
                out += McpProtocol::EscapeJsonString(v.obj_val[i].first);
                out += "\":";
                SerializeImpl(v.obj_val[i].second, out);
            }
            out.push_back('}');
            return;
    }
}

} // namespace

std::optional<JsonValue> McpProtocol::ParseJson(std::string_view text) {
    if (text.size() >= 3U &&
        static_cast<unsigned char>(text[0]) == 0xEFU &&
        static_cast<unsigned char>(text[1]) == 0xBBU &&
        static_cast<unsigned char>(text[2]) == 0xBFU) {
        text.remove_prefix(3U);
    }
    JsonParser p(text);
    return p.ParseDocument();
}

std::string McpProtocol::SerializeJson(const JsonValue& val) {
    std::string out;
    out.reserve(256);
    SerializeImpl(val, out);
    return out;
}

std::string McpProtocol::EscapeJsonString(std::string_view raw_utf8) {
    std::string out;
    out.reserve(raw_utf8.size() + 16U);
    for (char ch : raw_utf8) {
        const auto uc = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (uc < 0x20U) {
                    out += std::format("\\u{:04x}", static_cast<unsigned>(uc));
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    return out;
}

std::optional<McpIncomingRequest> McpProtocol::ParseJsonRpcLine(std::string_view line) {
    auto doc = ParseJson(line);
    if (!doc || !doc->IsObject()) {
        return std::nullopt;
    }
    const JsonValue* method_val = doc->Find("method");
    if (method_val == nullptr || !method_val->IsString()) {
        return std::nullopt;
    }

    McpIncomingRequest req{};
    req.method = method_val->str_val;
    if (const JsonValue* id_val = doc->Find("id"); id_val != nullptr) {
        req.has_id = true;
        req.id_raw_json = SerializeJson(*id_val);
    }
    if (const JsonValue* p_val = doc->Find("params"); p_val != nullptr) {
        req.params = *p_val;
    } else {
        req.params = JsonValue::MakeObject();
    }
    return req;
}

std::string McpProtocol::BuildInitializeResponse(
    std::string_view id_raw_json,
    std::string_view requested_protocol_version) {
    std::string_view proto = "2024-11-05";
    if (requested_protocol_version == "2025-03-26" || requested_protocol_version == "2024-11-05") {
        proto = requested_protocol_version;
    }
    return std::format(
        R"({{"jsonrpc":"2.0","id":{},"result":{{"protocolVersion":"{}","capabilities":{{"tools":{{"listChanged":false}}}},"serverInfo":{{"name":"isodesk-mcp","version":"0.2.0"}}}}}})",
        id_raw_json.empty() ? "null" : id_raw_json,
        proto);
}

std::string McpProtocol::BuildPongResponse(std::string_view id_raw_json) {
    return std::format(
        R"({{"jsonrpc":"2.0","id":{},"result":{{}}}})",
        id_raw_json.empty() ? "null" : id_raw_json);
}

std::string McpProtocol::BuildToolsListResponse(std::string_view id_raw_json) {
    static constexpr std::string_view kToolsArrayJson = R"([
{"name":"desktop_seat_ensure","description":"Start or reuse IsoDesk's isolated background Windows desktop seat (<1s cold boot, zero focus stealing on host desktop). Grants full access on mount_paths plus non-inheriting ancestor traverse ACLs so Java Path.toRealPath() and WatchService work seamlessly.","inputSchema":{"type":"object","properties":{"backend":{"type":"string","enum":["auto","isolation_session","host_window"],"description":"Isolation backend (default: auto -> MXC IsolationSession)."},"mount_paths":{"type":"array","items":{"type":"string"},"description":"Host directory paths granted to the isolated agent seat."},"resolution":{"type":"string","description":"Optional virtual desktop resolution request (e.g. '1920x1080', '1280x720')."}},"additionalProperties":false}},
{"name":"desktop_seat_release","description":"Stop and deprovision the active isolated desktop seat, terminating all child apps and revoking temporary directory ACLs.","inputSchema":{"type":"object","properties":{},"additionalProperties":false}},
{"name":"desktop_launch_app","description":"Launch a GUI application, game, browser, or dedicated console window inside the isolated desktop seat. Verifies cwd accessibility, isolates Chromium/Edge/VS Code user-data-dir by default, and returns resolved executable, command_line, effective_cwd, pid, and hwnd.","inputSchema":{"type":"object","properties":{"executable":{"type":"string","description":"Executable name or full path (e.g. notepad.exe, msedge.exe, java.exe, powershell.exe)."},"args":{"type":"string","description":"Optional command-line arguments."},"cwd":{"type":"string","description":"Optional working directory (must be accessible to the isolated seat; mount first via desktop_seat_ensure)."},"isolate_profile":{"type":"boolean","description":"Auto-inject isolated --user-data-dir for single-instance browsers/IDEs (default: true)."}},"required":["executable"],"additionalProperties":false}},
{"name":"desktop_run_command","description":"Execute a CLI command or script synchronously inside the isolated desktop session with captured stdout, stderr, and exit_code (ideal for probes, file checks, builds, or headless launchers without screen-scraping a console).","inputSchema":{"type":"object","properties":{"command":{"type":"string","description":"Command line or script text to execute inside the isolated seat."},"shell":{"type":"string","enum":["powershell","cmd","raw"],"description":"Execution shell wrapper (default: 'powershell'). Use 'raw' to pass command directly to CreateProcessW."},"cwd":{"type":"string","description":"Optional working directory."},"timeout_ms":{"type":"integer","description":"Maximum wait time in milliseconds before terminating (default: 30000, max: 300000)."}},"required":["command"],"additionalProperties":false}},
{"name":"desktop_manage_process","description":"List running processes inside the isolated desktop session or terminate a specific leftover/hung child process tree by pid or process_name without tearing down the seat.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["list","kill"],"description":"'list' active session processes or 'kill' matching process(es)."},"pid":{"type":"integer","description":"Target process ID inside the isolated session when action is 'kill'."},"process_name":{"type":"string","description":"Optional executable name filter (e.g. 'java.exe') when action is 'kill' or 'list'."}},"required":["action"],"additionalProperties":false}},
{"name":"desktop_observe","description":"Observe the isolated desktop: returns visible windows (including OpenGL/Chromium full-bleed framebuffer capture), pruned interactive UIAutomation elements with [#id] anchors, and an optional screenshot.","inputSchema":{"type":"object","properties":{"include_screenshot":{"type":"boolean","description":"Attach compressed JPEG screenshot (default: true)."},"annotate_som":{"type":"boolean","description":"Draw [#id] Set-of-Marks boxes on the screenshot (default: false)."},"max_elements":{"type":"integer","description":"Maximum interactive UIA elements to return (default: 100)."},"window_filter":{"type":"string","description":"Optional substring filter on window title."}},"additionalProperties":false}},
{"name":"desktop_act_element","description":"Perform a zero-drift UIAutomation semantic action directly on an [#id] element from the latest desktop_observe call.","inputSchema":{"type":"object","properties":{"element_id":{"type":"integer","description":"1-based [#id] anchor from desktop_observe."},"action":{"type":"string","enum":["click","double_click","right_click","set_value","focus","toggle","scroll_down","scroll_up"],"description":"Action to perform on the element."},"value":{"type":"string","description":"Text value when action is set_value."}},"required":["element_id","action"],"additionalProperties":false}},
{"name":"desktop_input","description":"Inject native hardware-queue mouse or keyboard input inside the isolated desktop seat (updates idle/AFK timers in games without touching the host user's cursor or focus).","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["click","double_click","right_click","move","drag","wheel","type","key_chord"],"description":"Input primitive to execute."},"x":{"type":"integer","description":"Target X coordinate in isolated desktop pixels."},"y":{"type":"integer","description":"Target Y coordinate in isolated desktop pixels."},"end_x":{"type":"integer","description":"Drag destination X coordinate."},"end_y":{"type":"integer","description":"Drag destination Y coordinate."},"delta_y":{"type":"integer","description":"Mouse wheel delta (e.g. -120 down, +120 up)."},"text":{"type":"string","description":"Unicode text to type when action is type."},"keys":{"type":"string","description":"Key chord such as 'Enter', 'Escape', 'Tab', 'Ctrl+L', 'Ctrl+Shift+I', 'Alt+F4'."}},"required":["action"],"additionalProperties":false}},
{"name":"desktop_request_human_help","description":"Alert the human user via IsoDesk's frameless Picture-in-Picture window (e.g. for QR login, 2FA, CAPTCHA, or confirmation) and wait until the human finishes and clicks Resume.","inputSchema":{"type":"object","properties":{"reason":{"type":"string","description":"Clear prompt shown to the human explaining what action is needed."},"timeout_sec":{"type":"integer","description":"Max seconds to wait for human completion (default: 180)."}},"required":["reason"],"additionalProperties":false}}
])";

    std::string compact;
    compact.reserve(kToolsArrayJson.size());
    bool in_str = false;
    for (std::size_t i = 0; i < kToolsArrayJson.size(); ++i) {
        const char c = kToolsArrayJson[i];
        if (c == '"' && (i == 0 || kToolsArrayJson[i - 1] != '\\')) {
            in_str = !in_str;
        }
        if (!in_str && (c == '\n' || c == '\r')) {
            continue;
        }
        compact.push_back(c);
    }

    return std::format(
        R"({{"jsonrpc":"2.0","id":{},"result":{{"tools":{}}}}})",
        id_raw_json.empty() ? "null" : id_raw_json,
        compact);
}

std::string McpProtocol::BuildToolCallResponse(
    std::string_view id_raw_json,
    const McpToolCallResult& result) {
    std::string content = std::format(
        R"([{{"type":"text","text":"{}"}})",
        EscapeJsonString(result.text_utf8));
    if (!result.image_base64.empty()) {
        content += std::format(
            R"(,{{"type":"image","data":"{}","mimeType":"{}"}})",
            EscapeJsonString(result.image_base64),
            EscapeJsonString(result.image_mime_type.empty() ? "image/jpeg" : result.image_mime_type));
    }
    content.push_back(']');

    return std::format(
        R"({{"jsonrpc":"2.0","id":{},"result":{{"content":{},"isError":{}}}}})",
        id_raw_json.empty() ? "null" : id_raw_json,
        content,
        result.is_error ? "true" : "false");
}

std::string McpProtocol::BuildErrorResponse(
    std::string_view id_raw_json,
    int code,
    std::string_view message_utf8) {
    return std::format(
        R"({{"jsonrpc":"2.0","id":{},"error":{{"code":{},"message":"{}"}}}})",
        id_raw_json.empty() ? "null" : id_raw_json,
        code,
        EscapeJsonString(message_utf8));
}

} // namespace peek::core
