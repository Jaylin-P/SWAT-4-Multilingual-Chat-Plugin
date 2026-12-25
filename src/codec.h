#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace swat4chat {

// UTF-16 <-> UTF-8 helpers (Windows Win32 WideCharToMultiByte / MultiByteToWideChar)
std::string WideToUtf8(const std::wstring& w);
std::wstring Utf8ToWide(const std::string& u8);

// True if every wchar is printable ASCII [0x20..0x7E] (so it can be sent raw for 100% vanilla compat).
bool IsPurePrintableAscii(const std::wstring& w);

// Sanitize control characters (\r, \n, \t -> space) and trim whitespace.
std::wstring SanitizeInputText(const std::wstring& raw);

// Strip Unreal GUI rich-text markup ([c=xxxxxx], [\c], [b], [\b], [u], [\u], [k=...]).
std::wstring StripUeMarkup(const std::wstring& raw);

// Parsed rich-text span from UE2 markup ([c=RRGGBB], [\c], [b], [\b], etc.)
struct RichTextSpan {
    std::wstring text;
    uint32_t colorRgb = 0xE8EEF5u; // 0x00RRGGBB
    bool bold = false;
};

// Parse UE2 rich-text string (e.g. SwatChatPanel::AddChat NewText) into colored/bold spans,
// automatically boosting overly dark saturated colors (like SWAT pure #0000FF) for dark HUD readability.
std::vector<RichTextSpan> ParseUeRichText(const std::wstring& raw, uint32_t defaultRgb = 0xE8EEF5u);

// URL-safe Base64 without padding (A-Za-z0-9-_).
std::string Base64UrlEncode(const uint8_t* data, size_t len);
bool Base64UrlDecode(const std::string& b64, std::string& outBytes);

// Encode outgoing user chat text into 1..N wire strings safe for SWAT4 Say/TeamSay:
// - Pure printable ASCII -> raw text (zero prefix, invisible to vanilla players).
// - Non-ASCII (CJK, Cyrillic, Arabic, etc.) -> "~c:<b64url>" or multi-chunk "~c<tag><i/n>:<b64url>".
std::vector<std::wstring> EncodeOutgoingChat(const std::wstring& text, uint32_t& tagCounter);

// Result of decoding a potentially encoded wire payload.
struct DecodeResult {
    bool wasEncoded = false;     // true if wire payload carried ~c: / ~c<tag><i/n>: tag
    bool readyToDisplay = false; // true if complete (or non-encoded); false if waiting for more chunks
    std::wstring text;           // decoded UTF-16 text when readyToDisplay == true
};

// Stateful multi-chunk wire decoder with timeout flush.
class ChatWireDecoder {
public:
    // Try decoding `wireText` from `(senderKey, channelKey)` at monotonic timestamp `nowMs`.
    DecodeResult Feed(const std::wstring& senderKey,
                      int channelKey,
                      const std::wstring& wireText,
                      uint64_t nowMs);

    // Flush any incomplete chunks older than `timeoutMs` so partial packets aren't lost forever.
    struct FlushedMessage {
        std::wstring sender;
        int channel = 0;
        std::wstring text;
    };
    std::vector<FlushedMessage> FlushExpired(uint64_t nowMs, uint64_t timeoutMs = 5000);

private:
    struct PendingChunkGroup {
        std::wstring sender;
        int channel = 0;
        int total = 0;
        uint64_t firstSeenMs = 0;
        std::vector<std::string> parts;
        std::vector<bool> received;
    };

    std::unordered_map<std::string, PendingChunkGroup> pending_;
};

// Parse Swat4CnLive's webchat Caption line ("[c=35d6ff][b][Web] User[\b][\c][c=ffffff]: Msg[\c]")
// into (webUser, body). Returns true if it is a [Web] broadcast line.
bool ParseWebChatCaption(const std::wstring& rawCaption,
                         std::wstring& outUser,
                         std::wstring& outBody);

} // namespace swat4chat
