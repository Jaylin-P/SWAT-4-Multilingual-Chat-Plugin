#include "codec.h"

#include <windows.h>
#include <algorithm>

namespace swat4chat {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out((size_t)needed, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &out[0], needed, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const std::string& u8) {
    if (u8.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, u8.data(), (int)u8.size(), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out((size_t)needed, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u8.data(), (int)u8.size(), &out[0], needed);
    return out;
}

bool IsPurePrintableAscii(const std::wstring& w) {
    for (wchar_t ch : w) {
        if (ch < 0x20 || ch > 0x7E) return false;
    }
    return true;
}

std::wstring SanitizeInputText(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    bool prevSpace = true;
    for (wchar_t ch : raw) {
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') {
            ch = L' ';
        } else if (ch < 0x20 || ch == 0x7F) {
            continue;
        }
        if (ch == L' ') {
            if (!prevSpace) {
                out.push_back(L' ');
                prevSpace = true;
            }
        } else {
            out.push_back(ch);
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out;
}

static bool IsHexDigitW(wchar_t c) {
    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F');
}

std::wstring StripUeMarkup(const std::wstring& raw) {
    std::wstring out;
    out.reserve(raw.size());
    size_t i = 0;
    const size_t n = raw.size();
    while (i < n) {
        if (raw[i] == L'[') {
            // [c=RRGGBB] or [C=RRGGBB]
            if (i + 9 < n && (raw[i + 1] == L'c' || raw[i + 1] == L'C') && raw[i + 2] == L'=' && raw[i + 9] == L']') {
                bool hexOk = true;
                for (size_t k = 3; k <= 8; ++k) {
                    if (!IsHexDigitW(raw[i + k])) { hexOk = false; break; }
                }
                if (hexOk) { i += 10; continue; }
            }
            // [b], [u], [i]
            if (i + 2 < n && raw[i + 2] == L']' &&
                (raw[i + 1] == L'b' || raw[i + 1] == L'B' ||
                 raw[i + 1] == L'u' || raw[i + 1] == L'U' ||
                 raw[i + 1] == L'i' || raw[i + 1] == L'I')) {
                i += 3; continue;
            }
            // [\c], [\b], [\u], [\i] or [/c], [/b]
            if (i + 3 < n && (raw[i + 1] == L'\\' || raw[i + 1] == L'/') && raw[i + 3] == L']' &&
                (raw[i + 2] == L'c' || raw[i + 2] == L'C' ||
                 raw[i + 2] == L'b' || raw[i + 2] == L'B' ||
                 raw[i + 2] == L'u' || raw[i + 2] == L'U' ||
                 raw[i + 2] == L'i' || raw[i + 2] == L'I')) {
                i += 4; continue;
            }
        }
        out.push_back(raw[i]);
        ++i;
    }
    return out;
}

static int HexValW(wchar_t c) {
    if (c >= L'0' && c <= L'9') return c - L'0';
    if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
    if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
    return -1;
}

static uint32_t EnhanceDarkSpanColor(uint32_t rgb) {
    // Boost classic SWAT4 dark saturated colors so they stay crisp over dark translucent HUD backdrop
    if (rgb == 0x0000FFu) return 0x5CB8FFu; // SWAT pure blue -> crisp tactical sky blue
    if (rgb == 0xFF0000u) return 0xFF6464u; // Suspect pure red -> crisp coral red
    if (rgb == 0xFF00FFu) return 0xEE82FFu; // Vote/kick pure magenta -> clean violet
    if (rgb == 0x808080u) return 0xC8D2DCu; // Dim gray -> legible silver

    uint32_t r = (rgb >> 16) & 0xFFu;
    uint32_t g = (rgb >> 8) & 0xFFu;
    uint32_t b = rgb & 0xFFu;
    // Perceived luma (0..255); lift very dark colors gently while preserving hue
    uint32_t luma = (r * 77u + g * 150u + b * 29u) >> 8;
    if (luma < 92u) {
        uint32_t boost = (92u - luma);
        r = std::min<uint32_t>(255u, r + boost);
        g = std::min<uint32_t>(255u, g + boost);
        b = std::min<uint32_t>(255u, b + boost);
        return (r << 16) | (g << 8) | b;
    }
    return rgb;
}

std::vector<RichTextSpan> ParseUeRichText(const std::wstring& raw, uint32_t defaultRgb) {
    std::vector<RichTextSpan> spans;
    if (raw.empty()) return spans;

    std::vector<uint32_t> colorStack;
    colorStack.push_back(defaultRgb);
    bool curBold = false;
    std::wstring curText;
    curText.reserve(raw.size());

    auto flushSpan = [&]() {
        if (curText.empty()) return;
        uint32_t col = colorStack.back();
        if (!spans.empty() && spans.back().colorRgb == col && spans.back().bold == curBold) {
            spans.back().text += curText;
        } else {
            spans.push_back({ curText, col, curBold });
        }
        curText.clear();
    };

    size_t i = 0;
    const size_t n = raw.size();
    while (i < n) {
        if (raw[i] == L'[') {
            // [c=RRGGBB] or [C=RRGGBB]
            if (i + 9 < n && (raw[i + 1] == L'c' || raw[i + 1] == L'C') && raw[i + 2] == L'=' && raw[i + 9] == L']') {
                uint32_t rgb = 0;
                bool ok = true;
                for (size_t k = 3; k <= 8; ++k) {
                    int hv = HexValW(raw[i + k]);
                    if (hv < 0) { ok = false; break; }
                    rgb = (rgb << 4) | (uint32_t)hv;
                }
                if (ok) {
                    flushSpan();
                    uint32_t lifted = EnhanceDarkSpanColor(rgb);
                    if (colorStack.size() < 16) colorStack.push_back(lifted);
                    else colorStack.back() = lifted;
                    i += 10;
                    continue;
                }
            }
            // [\c] or [/c]
            if (i + 3 < n && (raw[i + 1] == L'\\' || raw[i + 1] == L'/') &&
                (raw[i + 2] == L'c' || raw[i + 2] == L'C') && raw[i + 3] == L']') {
                flushSpan();
                if (colorStack.size() > 1) colorStack.pop_back();
                i += 4;
                continue;
            }
            // [b] / [B]
            if (i + 2 < n && (raw[i + 1] == L'b' || raw[i + 1] == L'B') && raw[i + 2] == L']') {
                if (!curBold) {
                    flushSpan();
                    curBold = true;
                }
                i += 3;
                continue;
            }
            // [\b] / [/b]
            if (i + 3 < n && (raw[i + 1] == L'\\' || raw[i + 1] == L'/') &&
                (raw[i + 2] == L'b' || raw[i + 2] == L'B') && raw[i + 3] == L']') {
                if (curBold) {
                    flushSpan();
                    curBold = false;
                }
                i += 4;
                continue;
            }
            // [u], [i], [\u], [\i], [/u], [/i]
            if (i + 2 < n && raw[i + 2] == L']' &&
                (raw[i + 1] == L'u' || raw[i + 1] == L'U' || raw[i + 1] == L'i' || raw[i + 1] == L'I')) {
                i += 3;
                continue;
            }
            if (i + 3 < n && (raw[i + 1] == L'\\' || raw[i + 1] == L'/') && raw[i + 3] == L']' &&
                (raw[i + 2] == L'u' || raw[i + 2] == L'U' || raw[i + 2] == L'i' || raw[i + 2] == L'I')) {
                i += 4;
                continue;
            }
        }

        wchar_t ch = raw[i++];
        if (ch == L'\r' || ch == L'\n' || ch == L'\t') ch = L' ';
        else if (ch < 0x20 || ch == 0x7F) continue;
        curText.push_back(ch);
    }

    flushSpan();

    // Trim leading/trailing whitespace across span boundaries
    while (!spans.empty()) {
        auto& s = spans.front().text;
        while (!s.empty() && s.front() == L' ') s.erase(s.begin());
        if (s.empty()) spans.erase(spans.begin());
        else break;
    }
    while (!spans.empty()) {
        auto& s = spans.back().text;
        while (!s.empty() && s.back() == L' ') s.pop_back();
        if (s.empty()) spans.pop_back();
        else break;
    }
    return spans;
}

static const char kB64UrlChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string Base64UrlEncode(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8) | (uint32_t)data[i + 2];
        out.push_back(kB64UrlChars[(v >> 18) & 0x3F]);
        out.push_back(kB64UrlChars[(v >> 12) & 0x3F]);
        out.push_back(kB64UrlChars[(v >> 6) & 0x3F]);
        out.push_back(kB64UrlChars[v & 0x3F]);
        i += 3;
    }
    size_t rem = len - i;
    if (rem == 1) {
        uint32_t v = (uint32_t)data[i] << 16;
        out.push_back(kB64UrlChars[(v >> 18) & 0x3F]);
        out.push_back(kB64UrlChars[(v >> 12) & 0x3F]);
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)data[i] << 16) | ((uint32_t)data[i + 1] << 8);
        out.push_back(kB64UrlChars[(v >> 18) & 0x3F]);
        out.push_back(kB64UrlChars[(v >> 12) & 0x3F]);
        out.push_back(kB64UrlChars[(v >> 6) & 0x3F]);
    }
    return out;
}

static int B64UrlVal(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return 26 + (c - 'a');
    if (c >= '0' && c <= '9') return 52 + (c - '0');
    if (c == '-' || c == '+') return 62;
    if (c == '_' || c == '/') return 63;
    return -1;
}

bool Base64UrlDecode(const std::string& b64, std::string& outBytes) {
    outBytes.clear();
    if (b64.empty()) return false;
    size_t cleanLen = b64.size();
    while (cleanLen > 0 && b64[cleanLen - 1] == '=') --cleanLen;
    if (cleanLen == 0 || (cleanLen % 4) == 1) return false;

    outBytes.reserve((cleanLen * 3) / 4);
    uint32_t buf = 0;
    int bits = 0;
    for (size_t i = 0; i < cleanLen; ++i) {
        int v = B64UrlVal(b64[i]);
        if (v < 0) return false;
        buf = (buf << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            outBytes.push_back((char)((buf >> bits) & 0xFF));
        }
    }
    return !outBytes.empty();
}

static bool IsValidUtf8(const std::string& s) {
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) {
            ++i;
        } else if ((c & 0xE0) == 0xC0) {
            if (i + 1 >= n || ((uint8_t)s[i + 1] & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x1F) << 6) | ((uint8_t)s[i + 1] & 0x3F);
            if (cp < 0x80) return false;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            if (i + 2 >= n || ((uint8_t)s[i + 1] & 0xC0) != 0x80 || ((uint8_t)s[i + 2] & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x0F) << 12) | (((uint8_t)s[i + 1] & 0x3F) << 6) | ((uint8_t)s[i + 2] & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
            i += 3;
        } else if ((c & 0xF8) == 0xF0) {
            if (i + 3 >= n || ((uint8_t)s[i + 1] & 0xC0) != 0x80 || ((uint8_t)s[i + 2] & 0xC0) != 0x80 || ((uint8_t)s[i + 3] & 0xC0) != 0x80) return false;
            uint32_t cp = ((c & 0x07) << 18) | (((uint8_t)s[i + 1] & 0x3F) << 12) | (((uint8_t)s[i + 2] & 0x3F) << 6) | ((uint8_t)s[i + 3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

static std::string IntToAscii(int v) {
    if (v == 0) return "0";
    bool neg = v < 0;
    uint32_t u = neg ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
    char buf[16];
    int n = 0;
    while (u > 0) {
        buf[n++] = (char)('0' + (u % 10u));
        u /= 10u;
    }
    std::string out;
    if (neg) out.push_back('-');
    while (n > 0) out.push_back(buf[--n]);
    return out;
}

static std::string FormatBase36Tag(uint32_t seq) {
    static const char kB36[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    uint32_t v = seq % (36 * 36);
    std::string out(2, '0');
    out[0] = kB36[(v / 36) % 36];
    out[1] = kB36[v % 36];
    return out;
}

std::vector<std::wstring> EncodeOutgoingChat(const std::wstring& rawText, uint32_t& tagCounter) {
    std::wstring clean = SanitizeInputText(rawText);
    if (clean.empty()) return {};

    // Pure printable ASCII -> send completely raw (zero prefix, 100% transparent to vanilla players & server commands)
    if (IsPurePrintableAscii(clean)) {
        // Avoid accidental collision with our own wire prefix if someone literally types "~c:"
        if (clean.size() >= 3 && clean[0] == L'~' && clean[1] == L'c' &&
            (clean[2] == L':' || clean.size() >= 8)) {
            // Fall through to UTF-8 encoding only if it literally begins with "~c:"
            if (clean[2] != L':') {
                std::vector<std::wstring> parts;
                const size_t kMaxAscii = 118;
                for (size_t pos = 0; pos < clean.size(); pos += kMaxAscii) {
                    parts.push_back(clean.substr(pos, kMaxAscii));
                }
                return parts;
            }
        } else {
            std::vector<std::wstring> parts;
            const size_t kMaxAscii = 118;
            for (size_t pos = 0; pos < clean.size(); pos += kMaxAscii) {
                parts.push_back(clean.substr(pos, kMaxAscii));
            }
            return parts;
        }
    }

    std::string u8 = WideToUtf8(clean);
    if (u8.empty()) return {};

    // Single-chunk budget: "~c:" (3) + base64url(<=84 bytes -> <=112 chars) = <=115 chars total
    constexpr size_t kSingleMaxBytes = 84;
    if (u8.size() <= kSingleMaxBytes) {
        std::string b64 = Base64UrlEncode((const uint8_t*)u8.data(), u8.size());
        std::string wire = "~c:" + b64;
        return { Utf8ToWide(wire) };
    }

    // Multi-chunk budget: "~c<2tag><1i>/<1n>:" (8 chars) + base64url(<=78 bytes -> <=104 chars) = <=112 chars
    // Max 4 chunks (~312 UTF-8 bytes = ~104 Chinese characters in a single message!)
    constexpr size_t kChunkMaxBytes = 78;
    constexpr size_t kMaxChunks = 4;
    std::vector<std::string> slices;
    size_t pos = 0;
    while (pos < u8.size() && slices.size() < kMaxChunks) {
        size_t take = std::min(kChunkMaxBytes, u8.size() - pos);
        // Back up to UTF-8 codepoint boundary so even individual chunks are valid UTF-8
        if (pos + take < u8.size()) {
            while (take > 1 && (((uint8_t)u8[pos + take]) & 0xC0) == 0x80) {
                --take;
            }
        }
        slices.push_back(u8.substr(pos, take));
        pos += take;
    }

    if (slices.size() == 1) {
        std::string b64 = Base64UrlEncode((const uint8_t*)slices[0].data(), slices[0].size());
        return { Utf8ToWide("~c:" + b64) };
    }

    ++tagCounter;
    std::string tag = FormatBase36Tag(tagCounter);
    std::vector<std::wstring> out;
    out.reserve(slices.size());
    const int tot = (int)slices.size();
    for (int i = 0; i < tot; ++i) {
        std::string b64 = Base64UrlEncode((const uint8_t*)slices[i].data(), slices[i].size());
        std::string wire = "~c" + tag + IntToAscii(i + 1) + "/" + IntToAscii(tot) + ":" + b64;
        out.push_back(Utf8ToWide(wire));
    }
    return out;
}

static bool IsAlnumLower(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z');
}

DecodeResult ChatWireDecoder::Feed(const std::wstring& senderKey,
                                   int channelKey,
                                   const std::wstring& wireText,
                                   uint64_t nowMs) {
    DecodeResult res;
    std::wstring trimmed = wireText;
    while (!trimmed.empty() && (trimmed.front() == L' ' || trimmed.front() == L'\t')) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && (trimmed.back() == L' ' || trimmed.back() == L'\t' || trimmed.back() == L'\r' || trimmed.back() == L'\n')) trimmed.pop_back();

    if (trimmed.size() < 5 || trimmed[0] != L'~' || trimmed[1] != L'c') {
        res.wasEncoded = false;
        res.readyToDisplay = true;
        res.text = wireText;
        return res;
    }

    // Must be ASCII to be our wire format
    if (!IsPurePrintableAscii(trimmed)) {
        res.wasEncoded = false;
        res.readyToDisplay = true;
        res.text = wireText;
        return res;
    }
    std::string ascii = WideToUtf8(trimmed);

    // Case 1: Single packet "~c:<b64url>"
    if (ascii.size() >= 5 && ascii[2] == ':') {
        std::string payload = ascii.substr(3);
        std::string decodedBytes;
        if (Base64UrlDecode(payload, decodedBytes) && IsValidUtf8(decodedBytes)) {
            res.wasEncoded = true;
            res.readyToDisplay = true;
            res.text = Utf8ToWide(decodedBytes);
            return res;
        }
        res.wasEncoded = false;
        res.readyToDisplay = true;
        res.text = wireText;
        return res;
    }

    // Case 2: Multi-chunk "~c<tag2><idx>/<tot>:<b64url>"
    if (ascii.size() >= 10 &&
        IsAlnumLower(ascii[2]) && IsAlnumLower(ascii[3]) &&
        ascii[4] >= '1' && ascii[4] <= '4' &&
        ascii[5] == '/' &&
        ascii[6] >= '2' && ascii[6] <= '4' &&
        ascii[7] == ':') {
        int idx = ascii[4] - '0';
        int tot = ascii[6] - '0';
        if (idx >= 1 && idx <= tot) {
            std::string payload = ascii.substr(8);
            std::string decodedBytes;
            if (Base64UrlDecode(payload, decodedBytes) && IsValidUtf8(decodedBytes)) {
                res.wasEncoded = true;
                std::string groupKey = WideToUtf8(senderKey) + "|" + IntToAscii(channelKey) + "|" + ascii.substr(2, 2);
                auto& grp = pending_[groupKey];
                if (grp.total != tot) {
                    grp.sender = senderKey;
                    grp.channel = channelKey;
                    grp.total = tot;
                    grp.firstSeenMs = nowMs;
                    grp.parts.assign((size_t)tot, {});
                    grp.received.assign((size_t)tot, false);
                }
                grp.parts[(size_t)(idx - 1)] = decodedBytes;
                grp.received[(size_t)(idx - 1)] = true;

                bool allDone = true;
                for (bool r : grp.received) {
                    if (!r) { allDone = false; break; }
                }
                if (allDone) {
                    std::string joined;
                    for (const auto& p : grp.parts) joined += p;
                    pending_.erase(groupKey);
                    res.readyToDisplay = true;
                    res.text = Utf8ToWide(joined);
                } else {
                    res.readyToDisplay = false;
                }
                return res;
            }
        }
    }

    res.wasEncoded = false;
    res.readyToDisplay = true;
    res.text = wireText;
    return res;
}

std::vector<ChatWireDecoder::FlushedMessage> ChatWireDecoder::FlushExpired(uint64_t nowMs, uint64_t timeoutMs) {
    std::vector<FlushedMessage> out;
    for (auto it = pending_.begin(); it != pending_.end(); ) {
        if (nowMs >= it->second.firstSeenMs && (nowMs - it->second.firstSeenMs) >= timeoutMs) {
            std::string joined;
            for (size_t i = 0; i < it->second.parts.size(); ++i) {
                if (it->second.received[i]) joined += it->second.parts[i];
            }
            if (!joined.empty() && IsValidUtf8(joined)) {
                out.push_back({ it->second.sender, it->second.channel, Utf8ToWide(joined) });
            }
            it = pending_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

bool ParseWebChatCaption(const std::wstring& rawCaption,
                         std::wstring& outUser,
                         std::wstring& outBody) {
    std::wstring clean = StripUeMarkup(rawCaption);
    // Trim leading spaces
    size_t start = 0;
    while (start < clean.size() && clean[start] == L' ') ++start;
    if (clean.compare(start, 6, L"[Web] ") != 0) return false;
    size_t colon = clean.find(L": ", start + 6);
    if (colon == std::wstring::npos || colon <= start + 6) return false;
    outUser = clean.substr(start + 6, colon - (start + 6));
    outBody = clean.substr(colon + 2);
    return !outUser.empty() && !outBody.empty();
}

} // namespace swat4chat
