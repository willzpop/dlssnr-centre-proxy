// hotkey_text.h - keyboard shortcuts written as text in the ini ("Ctrl+Shift+N", "Alt+F9", "F10", "Ctrl+Num1").
// Shared by dlssnr-centre-proxy and evo-dlss-hook (keep both copies the same).
#pragma once
#include <windows.h>
#include <wchar.h>
#include <stdio.h>

struct HotkeyDef
{
    int vk;          // Windows virtual-key code, 0 = no shortcut
    bool ctrl, shift, alt;
};

static int HotkeyNamedVK(const wchar_t *k)
{
    struct N { const wchar_t *name; int vk; };
    static const N names[] = {
        {L"Space", VK_SPACE}, {L"Enter", VK_RETURN}, {L"Return", VK_RETURN}, {L"Tab", VK_TAB}, {L"Backspace", VK_BACK},
        {L"Insert", VK_INSERT}, {L"Ins", VK_INSERT}, {L"Delete", VK_DELETE}, {L"Del", VK_DELETE},
        {L"Home", VK_HOME}, {L"End", VK_END}, {L"PageUp", VK_PRIOR}, {L"PgUp", VK_PRIOR}, {L"PageDown", VK_NEXT}, {L"PgDn", VK_NEXT},
        {L"Up", VK_UP}, {L"Down", VK_DOWN}, {L"Left", VK_LEFT}, {L"Right", VK_RIGHT},
        {L"Pause", VK_PAUSE}, {L"ScrollLock", VK_SCROLL}, {L"PrintScreen", VK_SNAPSHOT},
        {L"NumAdd", VK_ADD}, {L"NumPlus", VK_ADD}, {L"NumSubtract", VK_SUBTRACT}, {L"NumMinus", VK_SUBTRACT},
        {L"NumMultiply", VK_MULTIPLY}, {L"NumDivide", VK_DIVIDE}, {L"NumDecimal", VK_DECIMAL}, {L"NumDot", VK_DECIMAL},
        {L"Semicolon", VK_OEM_1}, {L"Equals", VK_OEM_PLUS}, {L"Comma", VK_OEM_COMMA}, {L"Minus", VK_OEM_MINUS},
        {L"Period", VK_OEM_PERIOD}, {L"Slash", VK_OEM_2}, {L"Backquote", VK_OEM_3}, {L"Tilde", VK_OEM_3},
        {L"LeftBracket", VK_OEM_4}, {L"Backslash", VK_OEM_5}, {L"RightBracket", VK_OEM_6}, {L"Quote", VK_OEM_7},
    };
    for (const N &n : names)
        if (_wcsicmp(k, n.name) == 0)
            return n.vk;
    // F1..F24
    if ((k[0] == L'F' || k[0] == L'f') && iswdigit(k[1]))
    {
        int n = _wtoi(k + 1);
        if (n >= 1 && n <= 24)
            return VK_F1 + n - 1;
    }
    // Num0..Num9 / Numpad0..Numpad9
    if (_wcsnicmp(k, L"Numpad", 6) == 0 && iswdigit(k[6]) && !k[7])
        return VK_NUMPAD0 + (k[6] - L'0');
    if (_wcsnicmp(k, L"Num", 3) == 0 && iswdigit(k[3]) && !k[4])
        return VK_NUMPAD0 + (k[3] - L'0');
    // single letter or digit
    if (k[0] && !k[1])
    {
        wchar_t c = (wchar_t)towupper(k[0]);
        if ((c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9'))
            return (int)c;
        switch (c)
        {
        case L'-': return VK_OEM_MINUS;
        case L'=': return VK_OEM_PLUS;
        case L',': return VK_OEM_COMMA;
        case L'.': return VK_OEM_PERIOD;
        case L'/': return VK_OEM_2;
        case L'`': return VK_OEM_3;
        case L'[': return VK_OEM_4;
        case L'\\': return VK_OEM_5;
        case L']': return VK_OEM_6;
        case L'\'': return VK_OEM_7;
        }
    }
    // raw virtual-key code: 0x4E or 78
    if (iswdigit(k[0]))
    {
        long v = wcstol(k, nullptr, 0);
        if (v > 0 && v < 256)
            return (int)v;
    }
    return 0;
}

// "Ctrl+Shift+N" -> {N, ctrl, shift}. Empty, "none" or "off" -> no shortcut (true, vk 0).
// Returns false when the text can't be read (caller keeps the old / default shortcut).
static bool ParseHotkey(const wchar_t *text, HotkeyDef *out)
{
    HotkeyDef d = {0, false, false, false};
    wchar_t buf[128];
    wcsncpy_s(buf, 128, text ? text : L"", _TRUNCATE);
    wchar_t *s = buf;
    while (*s == L' ' || *s == L'\t')
        ++s;
    if (!*s || _wcsicmp(s, L"none") == 0 || _wcsicmp(s, L"off") == 0 || wcscmp(s, L"0") == 0)
    {
        *out = d;
        return true;
    }
    wchar_t *ctx = nullptr;
    for (wchar_t *part = wcstok_s(s, L"+", &ctx); part; part = wcstok_s(nullptr, L"+", &ctx))
    {
        while (*part == L' ')
            ++part;
        size_t n = wcslen(part);
        while (n && part[n - 1] == L' ')
            part[--n] = 0;
        if (!n)
            return false;
        if (_wcsicmp(part, L"Ctrl") == 0 || _wcsicmp(part, L"Control") == 0)
            d.ctrl = true;
        else if (_wcsicmp(part, L"Shift") == 0)
            d.shift = true;
        else if (_wcsicmp(part, L"Alt") == 0)
            d.alt = true;
        else
        {
            if (d.vk)
                return false; // two main keys
            d.vk = HotkeyNamedVK(part);
            if (!d.vk)
                return false;
        }
    }
    if (!d.vk)
        return false; // only modifiers
    *out = d;
    return true;
}

static void HotkeyName(const HotkeyDef &h, char *out, size_t cap)
{
    if (!h.vk)
    {
        strncpy_s(out, cap, "none", _TRUNCATE);
        return;
    }
    char key[32];
    if ((h.vk >= 'A' && h.vk <= 'Z') || (h.vk >= '0' && h.vk <= '9'))
        _snprintf_s(key, sizeof(key), _TRUNCATE, "%c", (char)h.vk);
    else if (h.vk >= VK_F1 && h.vk <= VK_F24)
        _snprintf_s(key, sizeof(key), _TRUNCATE, "F%d", h.vk - VK_F1 + 1);
    else if (h.vk >= VK_NUMPAD0 && h.vk <= VK_NUMPAD9)
        _snprintf_s(key, sizeof(key), _TRUNCATE, "Num%d", h.vk - VK_NUMPAD0);
    else
        _snprintf_s(key, sizeof(key), _TRUNCATE, "0x%02X", h.vk);
    _snprintf_s(out, cap, _TRUNCATE, "%s%s%s%s", h.ctrl ? "Ctrl+" : "", h.shift ? "Shift+" : "", h.alt ? "Alt+" : "", key);
}

// True once per press: the key is down with exactly these modifiers (so Ctrl+Shift+N doesn't also fire a plain N).
static bool HotkeyPressed(const HotkeyDef &h, bool &wasDown)
{
    if (h.vk <= 0 || h.vk >= 256)
    {
        wasDown = false;
        return false;
    }
    bool down = (GetAsyncKeyState(h.vk) & 0x8000) != 0 &&
                ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) == h.ctrl &&
                ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) == h.shift &&
                ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) == h.alt;
    bool fire = down && !wasDown;
    wasDown = down;
    return fire;
}
