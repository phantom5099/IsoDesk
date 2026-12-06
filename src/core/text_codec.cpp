#include "core/text_codec.hpp"

#include <algorithm>
#include <array>

namespace isodesk::core {

std::string AsciiLower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

std::string TruncateUtf8Safe(std::string_view s, std::size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return std::string(s);
    }
    std::size_t cut = max_bytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0U) == 0x80U) {
        --cut;
    }
    return std::string(s.substr(0, cut));
}

std::string SanitizeSingleLine(std::string_view s, std::size_t max_bytes) {
    std::string cleaned;
    cleaned.reserve(std::min(s.size(), max_bytes + 8U));
    bool prev_space = false;
    for (char c : s) {
        if (c == '\r' || c == '\n' || c == '\t') {
            if (!prev_space && !cleaned.empty()) {
                cleaned.push_back(' ');
                prev_space = true;
            }
        } else {
            cleaned.push_back(c);
            prev_space = (c == ' ');
        }
    }
    while (!cleaned.empty() && cleaned.back() == ' ') {
        cleaned.pop_back();
    }
    if (cleaned.size() <= max_bytes) {
        return cleaned;
    }
    return TruncateUtf8Safe(cleaned, max_bytes) + "...";
}

std::string EncodeBase64(std::span<const std::uint8_t> data) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2U) / 3U) * 4U);

    std::size_t i = 0;
    while (i + 3U <= data.size()) {
        const std::uint32_t triple =
            (static_cast<std::uint32_t>(data[i]) << 16U) |
            (static_cast<std::uint32_t>(data[i + 1U]) << 8U) |
            static_cast<std::uint32_t>(data[i + 2U]);
        out.push_back(kAlphabet[(triple >> 18U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 12U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 6U) & 0x3FU]);
        out.push_back(kAlphabet[triple & 0x3FU]);
        i += 3U;
    }

    const std::size_t rem = data.size() - i;
    if (rem == 1U) {
        const std::uint32_t triple = static_cast<std::uint32_t>(data[i]) << 16U;
        out.push_back(kAlphabet[(triple >> 18U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 12U) & 0x3FU]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2U) {
        const std::uint32_t triple =
            (static_cast<std::uint32_t>(data[i]) << 16U) |
            (static_cast<std::uint32_t>(data[i + 1U]) << 8U);
        out.push_back(kAlphabet[(triple >> 18U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 12U) & 0x3FU]);
        out.push_back(kAlphabet[(triple >> 6U) & 0x3FU]);
        out.push_back('=');
    }
    return out;
}

std::vector<std::uint8_t> DecodeBase64(std::string_view base64) {
    static constexpr auto kDecodeTable = []() {
        std::array<std::int16_t, 256> tab{};
        tab.fill(-1);
        const char* alpha = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        for (int i = 0; i < 64; ++i) {
            tab[static_cast<unsigned char>(alpha[i])] = static_cast<std::int16_t>(i);
        }
        return tab;
    }();

    std::vector<std::uint8_t> out;
    out.reserve((base64.size() * 3U) / 4U);

    std::uint32_t val = 0;
    int valb = -8;
    for (char ch : base64) {
        if (ch == '=' || ch == '\r' || ch == '\n' || ch == ' ') {
            if (ch == '=') break;
            continue;
        }
        const std::int16_t d = kDecodeTable[static_cast<unsigned char>(ch)];
        if (d < 0) {
            break;
        }
        val = (val << 6U) + static_cast<std::uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<std::uint8_t>((val >> static_cast<unsigned>(valb)) & 0xFFU));
            valb -= 8;
        }
    }
    return out;
}

} // namespace isodesk::core
