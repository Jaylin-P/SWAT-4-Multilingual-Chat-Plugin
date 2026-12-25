#include "config.h"
#include "win_lock.h"

#include <windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstring>

namespace swat4chat {

extern HMODULE g_selfModule;

static WinLock g_logMutex;
static bool g_debugEnabled = false;
static std::wstring g_logPath;

static double ParseSimpleDoubleW(const wchar_t* s, double fallback) {
    if (!s) return fallback;
    while (*s == L' ' || *s == L'\t') ++s;
    bool neg = false;
    if (*s == L'-') { neg = true; ++s; }
    else if (*s == L'+') { ++s; }

    double val = 0.0;
    bool hasDigits = false;
    while (*s >= L'0' && *s <= L'9') {
        val = val * 10.0 + (double)(*s - L'0');
        hasDigits = true;
        ++s;
    }
    if (*s == L'.' || *s == L',') {
        ++s;
        double scale = 0.1;
        while (*s >= L'0' && *s <= L'9') {
            val += (double)(*s - L'0') * scale;
            scale *= 0.1;
            hasDigits = true;
            ++s;
        }
    }
    if (!hasDigits) return fallback;
    return neg ? -val : val;
}

std::wstring GetPluginDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(g_selfModule, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L".";
    std::wstring path(buf, n);
    size_t sep = path.find_last_of(L"\\/");
    if (sep == std::wstring::npos) return L".";
    return path.substr(0, sep);
}

void SetDebugLogEnabled(bool enabled) {
    WinLockGuard lk(g_logMutex);
    g_debugEnabled = enabled;
    if (enabled && g_logPath.empty()) {
        g_logPath = GetPluginDir() + L"\\Swat4CnChat.log";
    }
}

void DebugLog(const char* fmt, ...) {
    if (!g_debugEnabled) return;
    WinLockGuard lk(g_logMutex);
    if (!g_debugEnabled || g_logPath.empty()) return;

    HANDLE h = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char prefix[32] = {};
    int prefixLen = wsprintfA(prefix, "[%02u:%02u:%02u.%03u] ",
                              (unsigned)st.wHour, (unsigned)st.wMinute,
                              (unsigned)st.wSecond, (unsigned)st.wMilliseconds);

    char body[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    int bodyLen = wvsprintfA(body, fmt, ap);
    va_end(ap);

    DWORD written = 0;
    if (prefixLen > 0) WriteFile(h, prefix, (DWORD)prefixLen, &written, nullptr);
    if (bodyLen > 0) WriteFile(h, body, (DWORD)bodyLen, &written, nullptr);
    static const char kCrLf[2] = { '\r', '\n' };
    WriteFile(h, kCrLf, 2, &written, nullptr);
    CloseHandle(h);
}

static void WriteDefaultIniIfMissing(const std::wstring& iniPath) {
    DWORD attr = GetFileAttributesW(iniPath.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) return;

#ifdef SWAT4CHAT_LANG_EN
    static const wchar_t kDefaultIni[] =
        L"; SWAT 4 Multilingual Chat & Event Overlay Plugin (Swat4CnChat)\r\n"
        L"; Restart the game after editing; uninstall by deleting dinput8.dll.\r\n"
        L"[Chat]\r\n"
        L"; Master switch: 1=enable overlay, 0=vanilla passthrough\r\n"
        L"Enabled=1\r\n"
        L"; Overlay UI language: en=English, zh=Simplified Chinese\r\n"
        L"UiLanguage=en\r\n"
        L"; Font face name (Windows font linking automatically handles CJK/Cyrillic/Arabic/European glyphs)\r\n"
        L"FontName=Segoe UI\r\n"
        L"; Base font size in pixels (recommended 16~22)\r\n"
        L"FontSize=18\r\n"
        L"; Auto-scale font slightly with game resolution: 1=on, 0=fixed pixels\r\n"
        L"AutoScaleFont=1\r\n"
        L"; 1=show all Global/Team/Web chat in this HD overlay; 0=multilingual messages only\r\n"
        L"UnifiedChat=1\r\n"
        L"; 1=also show in-game event broadcasts (kills/arrests/joins/votes/objectives/notices) with original colors; 0=chat only\r\n"
        L"ShowGameEvents=1\r\n"
        L"; 1=hide intercepted chat/event lines from vanilla SwatChatPanel (no duplicates); encoded lines are always hidden\r\n"
        L"SuppressVanillaChat=1\r\n"
        L"; Left margin in pixels\r\n"
        L"PosX=24\r\n"
        L"; Bottom anchor as ratio of viewport height (0.15~0.92, default 0.72 sits above the lower-left HUD)\r\n"
        L"PosYRatio=0.72\r\n"
        L"; Base panel width in pixels (at 1920px reference width)\r\n"
        L"Width=560\r\n"
        L"; Auto-adapt panel width & left margin to game resolution (prevents oversized box in windowed/low-res): 1=on, 0=fixed pixels\r\n"
        L"AutoScaleWidth=1\r\n"
        L"; Maximum visible lines at once (use PageUp/PageDown or mouse wheel while typing to scroll history)\r\n"
        L"MaxVisibleLines=9\r\n"
        L"; Seconds before idle chat fades out (0=never fade)\r\n"
        L"FadeSeconds=8\r\n"
        L"; Input box & active chat background opacity (0~255; 0=fully transparent backdrop)\r\n"
        L"BgOpacity=0\r\n"
        L"; 1=auto-disable OS IME during gameplay (prevents WASD triggering IME), enable only while chat input is open; 0=off\r\n"
        L"AutoDisableIme=1\r\n"
        L"; Diagnostic log: 1=write Swat4CnChat.log next to dinput8.dll\r\n"
        L"DebugLog=0\r\n";
#else
    static const wchar_t kDefaultIni[] =
        L"; SWAT4 中文社区多语言聊天插件配置 (Swat4CnChat)\r\n"
        L"; 修改后重启游戏生效；卸载只需删除同目录 dinput8.dll。\r\n"
        L"[Chat]\r\n"
        L"; 总开关：1=启用多语言聊天插件，0=完全透传原版\r\n"
        L"Enabled=1\r\n"
        L"; 插件界面语言：zh=简体中文，en=English\r\n"
        L"UiLanguage=zh\r\n"
        L"; 渲染字体名称（Win7 上自动回退为 Microsoft YaHei 微软雅黑，并自动支持简繁中日韩俄阿欧等语言）\r\n"
        L"FontName=Microsoft YaHei UI\r\n"
        L"; 基础字号（像素，推荐 16~22）\r\n"
        L"FontSize=18\r\n"
        L"; 是否随游戏分辨率自动微调字号：1=开启，0=固定像素\r\n"
        L"AutoScaleFont=1\r\n"
        L"; 1=所有公屏/队聊/网页聊天统一在本插件高清聊天框按时间顺序显示；0=仅显示中文/多语言消息\r\n"
        L"UnifiedChat=1\r\n"
        L"; 1=在插件高清聊天框内同步显示游戏事件播报（击杀/逮捕/进退服/换队/投票/任务/公告等，保留原版彩色）；0=仅显示聊天\r\n"
        L"ShowGameEvents=1\r\n"
        L"; 1=隐藏原版聊天框里已接管的聊天/事件行（避免重复显示）；编码消息永远自动隐藏\r\n"
        L"SuppressVanillaChat=1\r\n"
        L"; 聊天框左边距（像素）\r\n"
        L"PosX=24\r\n"
        L"; 聊天框底部位置（占画面高度比例，0.15~0.92，默认 0.72 位于左下 HUD 上方）\r\n"
        L"PosYRatio=0.72\r\n"
        L"; 聊天框基准宽度（像素，按 1920 宽为基准）\r\n"
        L"Width=560\r\n"
        L"; 是否随游戏分辨率自适应缩放聊天框宽度与左边距（防止切窗口/低分辨率时聊天框过宽）：1=开启，0=固定像素\r\n"
        L"AutoScaleWidth=1\r\n"
        L"; 同时显示的最大行数（按 PageUp/PageDown 或鼠标滚轮可翻看历史）\r\n"
        L"MaxVisibleLines=9\r\n"
        L"; 无新消息后自动淡出秒数（0=永不淡出）\r\n"
        L"FadeSeconds=8\r\n"
        L"; 输入框与激活态背景不透明度（0~255；0=全透明无黑底）\r\n"
        L"BgOpacity=0\r\n"
        L"; 1=关闭聊天框时自动屏蔽系统输入法（防止 WASD 弹出拼音），仅按 T/Y 打开聊天框时启用输入法；0=不干预\r\n"
        L"AutoDisableIme=1\r\n"
        L"; 排障日志开关：1=在同目录生成 Swat4CnChat.log\r\n"
        L"DebugLog=0\r\n";
#endif

    HANDLE h = CreateFileW(iniPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        // UTF-16LE BOM so GetPrivateProfileStringW reads Unicode comments & values cleanly on any Windows locale
        uint16_t bom = 0xFEFF;
        DWORD written = 0;
        WriteFile(h, &bom, sizeof(bom), &written, nullptr);
        WriteFile(h, kDefaultIni, (DWORD)(wcslen(kDefaultIni) * sizeof(wchar_t)), &written, nullptr);
        CloseHandle(h);
    }
}

static int ClampInt(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

PluginConfig LoadPluginConfig() {
    PluginConfig cfg;
    std::wstring iniPath = GetPluginDir() + L"\\Swat4CnChat.ini";
    WriteDefaultIniIfMissing(iniPath);

    cfg.enabled = GetPrivateProfileIntW(L"Chat", L"Enabled", 1, iniPath.c_str()) != 0;

    wchar_t langBuf[32] = {};
#ifdef SWAT4CHAT_LANG_EN
    GetPrivateProfileStringW(L"Chat", L"UiLanguage", L"en", langBuf, 32, iniPath.c_str());
#else
    GetPrivateProfileStringW(L"Chat", L"UiLanguage", L"zh", langBuf, 32, iniPath.c_str());
#endif
    if (langBuf[0] == L'e' || langBuf[0] == L'E') {
        cfg.uiEnglish = true;
    } else if (langBuf[0] == L'z' || langBuf[0] == L'Z' || langBuf[0] == L'c' || langBuf[0] == L'C') {
        cfg.uiEnglish = false;
    }

    wchar_t buf[256] = {};
#ifdef SWAT4CHAT_LANG_EN
    GetPrivateProfileStringW(L"Chat", L"FontName", L"Segoe UI", buf, 256, iniPath.c_str());
#else
    GetPrivateProfileStringW(L"Chat", L"FontName", L"Microsoft YaHei UI", buf, 256, iniPath.c_str());
#endif
    if (buf[0]) cfg.fontName = buf;

    cfg.fontSize = ClampInt((int)GetPrivateProfileIntW(L"Chat", L"FontSize", 18, iniPath.c_str()), 12, 36);
    cfg.autoScaleFont = GetPrivateProfileIntW(L"Chat", L"AutoScaleFont", 1, iniPath.c_str()) != 0;
    cfg.unifiedChat = GetPrivateProfileIntW(L"Chat", L"UnifiedChat", 1, iniPath.c_str()) != 0;
    cfg.showGameEvents = GetPrivateProfileIntW(L"Chat", L"ShowGameEvents", 1, iniPath.c_str()) != 0;
    cfg.suppressVanillaChat = GetPrivateProfileIntW(L"Chat", L"SuppressVanillaChat", 1, iniPath.c_str()) != 0;
    cfg.posX = ClampInt((int)GetPrivateProfileIntW(L"Chat", L"PosX", 24, iniPath.c_str()), 0, 2000);

    wchar_t fbuf[64] = {};
    GetPrivateProfileStringW(L"Chat", L"PosYRatio", L"0.72", fbuf, 64, iniPath.c_str());
    double ratio = ParseSimpleDoubleW(fbuf, 0.72);
    if (ratio >= 0.15 && ratio <= 0.92) cfg.posYRatio = (float)ratio;

    cfg.width = ClampInt((int)GetPrivateProfileIntW(L"Chat", L"Width", 560, iniPath.c_str()), 260, 1400);
    cfg.autoScaleWidth = GetPrivateProfileIntW(L"Chat", L"AutoScaleWidth", 1, iniPath.c_str()) != 0;
    cfg.maxVisibleLines = ClampInt((int)GetPrivateProfileIntW(L"Chat", L"MaxVisibleLines", 9, iniPath.c_str()), 3, 20);
    cfg.fadeSeconds = ClampInt((int)GetPrivateProfileIntW(L"Chat", L"FadeSeconds", 8, iniPath.c_str()), 0, 300);
    cfg.bgOpacity = ClampInt((int)GetPrivateProfileIntW(L"Chat", L"BgOpacity", 0, iniPath.c_str()), 0, 255);
    cfg.autoDisableIme = GetPrivateProfileIntW(L"Chat", L"AutoDisableIme", 1, iniPath.c_str()) != 0;

    wchar_t cbuf[MAX_PATH] = {};
    GetPrivateProfileStringW(L"Chat", L"ChainD3D9", L"", cbuf, MAX_PATH, iniPath.c_str());
    cfg.chainD3D9 = cbuf;

    cfg.debugLog = GetPrivateProfileIntW(L"Chat", L"DebugLog", 0, iniPath.c_str()) != 0;
    SetDebugLogEnabled(cfg.debugLog);
    return cfg;
}

} // namespace swat4chat
