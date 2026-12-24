// Menu translations: the table, the lookups and the checks only (no Windows, no ImGui), so test\lang_test.cpp can run
// them. The key is the English text itself: a string without a translation, or whose English text has changed since,
// shows in English. Files: gettext .po (msgctxt, msgid, msgstr, "#, fuzzy" = made by a machine, not checked by a person).
#pragma once
#include <string>
#include <unordered_map>
#include <cstring>
#include <cstdio>

struct LangRow { std::string text; int fmt = -1; };       // fmt: -1 not checked, 0 specifiers differ, 1 usable as a format
struct LangTable {
    std::unordered_map<std::string, LangRow> rows;        // key: English text, or context + '\4' + English text
    std::string code, name, english, font;                // header: Language, X-Native-Name, X-English-Name, X-Font
    int machine = 0, dropped = 0;                         // fuzzy rows in use; rows refused
};

// Decodes one character. 0 = not valid UTF-8 (or a zero byte).
inline unsigned LangChar(const char*& p, const char* end)
{
    const unsigned char c = (unsigned char)*p;
    if (c < 0x80) { ++p; return c; }
    const int n = c >= 0xC2 && c <= 0xDF ? 1 : c >= 0xE0 && c <= 0xEF ? 2 : c >= 0xF0 && c <= 0xF4 ? 3 : 0;
    if (!n || end - p <= n) return 0;
    unsigned u = c & (0x3F >> n);
    for (int i = 1; i <= n; ++i) { const unsigned char d = (unsigned char)p[i]; if ((d & 0xC0) != 0x80) return 0; u = (u << 6) | (d & 0x3F); }
    if ((n == 2 && u < 0x800) || (n == 3 && u < 0x10000) || (u >= 0xD800 && u <= 0xDFFF) || u > 0x10FFFF) return 0;
    p += n + 1; return u;
}
inline bool LangUtf8Ok(const char* p, size_t n) { for (const char* e = p + n; p < e;) if (!LangChar(p, e)) return false; return true; }

// A translation that may be shown: no control characters, no "##" and no '#' at the end (they would change ImGui's ids or cut the text), no
// characters that reorder text, nothing above U+FFFF (ImWchar is 16-bit).
inline bool LangTextOk(const std::string& s)
{
    if (s.empty() || s.size() > 6000 || s.find("##") != std::string::npos || s.back() == '#') return false;
    for (const char *p = s.c_str(), *e = p + s.size(); p < e;) {
        const unsigned u = LangChar(p, e);
        if (u == 0 || (u < 32 && u != '\n') || u == 0x7F || u > 0xFFFF) return false;
        if (u == 0x200E || u == 0x200F || (u >= 0x202A && u <= 0x202E) || (u >= 0x2066 && u <= 0x2069)) return false;
    }
    return true;
}

// The next printf conversion ("%.2f" without the %). 1 = found, 0 = end, -1 = a % that is not one of the plain
// conversions used here ("%n", "%*d", "50 % of", ...).
inline int LangNextSpec(const char*& p, std::string& out)
{
    while (*p) {
        if (*p++ != '%') continue;
        if (*p == '%') { ++p; continue; }
        const char* b = p;
        p += strspn(p, "+-0#123456789.");
        if (*p == 'l') ++p;
        if (!*p || !strchr("dufgsxXc", *p)) return -1;
        out.assign(b, ++p); return 1;
    }
    return 0;
}
// True when `tr` takes exactly the arguments of `en`, in the same order: only then may it be passed to printf.
inline bool LangSameSpecs(const char* en, const char* tr)
{
    std::string a, b;
    for (;;) {
        const int x = LangNextSpec(en, a), y = LangNextSpec(tr, b);
        if (x < 0 || y < 0 || x != y) return false;
        if (x == 0) return true;
        if (a != b) return false;
    }
}

inline std::string LangHeader(const std::string& h, const char* key)
{
    const std::string k = std::string("\n") + key + ": ", s = "\n" + h;
    const size_t at = s.find(k); if (at == std::string::npos) return "";
    const size_t b = at + k.size(), e = s.find('\n', b);
    return s.substr(b, e == std::string::npos ? std::string::npos : e - b);
}
inline bool LangCodeOk(const std::string& c)
{
    if (c.size() < 2 || c.size() > 11) return false;
    for (char ch : c) if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-')) return false;
    return true;
}

inline bool LangParse(const char* s, size_t n, LangTable& t)
{
    if (n >= 3 && memcmp(s, "\xEF\xBB\xBF", 3) == 0) { s += 3; n -= 3; }
    if (!n || n > 512 * 1024 || !LangUtf8Ok(s, n)) return false;
    std::string ctx, id, str; std::string* to = nullptr; bool haveStr = false, fuzzy = false, bad = false;
    auto flush = [&] {
        if (id.empty() && ctx.empty()) {
            t.code = LangHeader(str, "Language"); t.name = LangHeader(str, "X-Native-Name");
            t.english = LangHeader(str, "X-English-Name"); t.font = LangHeader(str, "X-Font");
        } else if (!str.empty()) {
            if (bad || !LangTextOk(str) || t.rows.size() >= 4000) ++t.dropped;
            else { LangRow r; r.text = str; if (t.rows.emplace(ctx.empty() ? id : ctx + '\4' + id, r).second && fuzzy) ++t.machine; }
        }
        ctx.clear(); id.clear(); str.clear(); to = nullptr; haveStr = fuzzy = bad = false;
    };
    for (const char *p = s, *end = s + n; p < end;) {
        const char* e = (const char*)memchr(p, '\n', end - p); if (!e) e = end;
        std::string ln(p, e); p = e < end ? e + 1 : end;
        ln.erase(0, ln.find_first_not_of(" \t") == std::string::npos ? ln.size() : ln.find_first_not_of(" \t"));
        if (!ln.empty() && ln[0] == '#') {
            if (haveStr) flush();
            if (ln.compare(0, 2, "#,") == 0 && ln.find("fuzzy") != std::string::npos) fuzzy = true;
            continue;
        }
        if (ln.compare(0, 7, "msgctxt") == 0) { if (haveStr) flush(); ctx.clear(); to = &ctx; }
        else if (ln.compare(0, 12, "msgid_plural") == 0) { to = nullptr; bad = true; }
        else if (ln.compare(0, 5, "msgid") == 0) { if (haveStr) flush(); id.clear(); to = &id; }
        else if (ln.compare(0, 6, "msgstr") == 0) { str.clear(); to = &str; haveStr = true; }
        const size_t q = ln.find('"');
        if (!to || q == std::string::npos) continue;
        for (size_t i = q + 1; i < ln.size() && ln[i] != '"'; ++i) {
            if (ln[i] != '\\') { *to += ln[i]; continue; }
            const char c = ++i < ln.size() ? ln[i] : 0;
            if (c == 'n') *to += '\n'; else if (c == 't') *to += '\t'; else if (c == '"' || c == '\\') *to += c; else bad = true;
        }
    }
    if (haveStr) flush();
    for (char& ch : t.code) if (ch == '_') ch = '-';   // .po editors write pt_BR
    return LangCodeOk(t.code) && !t.name.empty() && LangTextOk(t.name) && !t.english.empty() && LangTextOk(t.english);
}

inline const char* LangFind(LangTable& t, const char* ctx, const char* en, bool asFormat)
{
    if (!en[0]) return nullptr; // "" is the header's key
    auto it = t.rows.find(ctx ? std::string(ctx) + '\4' + en : std::string(en));
    if (it == t.rows.end()) return nullptr;
    LangRow& r = it->second;
    if (asFormat) { if (r.fmt < 0) r.fmt = LangSameSpecs(en, r.text.c_str()) ? 1 : 0; if (!r.fmt) return nullptr; }
    return r.text.c_str();
}

// ---- status lines: finished English text -> template with {1}..{8} -> translation (filled in by replacing text, no printf)
// A gap takes the shortest text that lets the rest match ("{2} ({3})" also fits "a (b) (1)").
inline bool LangMatch(const char* t, const char* s, std::string* cap)
{
    for (; *t; ++t, ++s) {
        if (t[0] == '{' && t[1] >= '1' && t[1] <= '8' && t[2] == '}') {
            for (const char* at = s; *at;) if (LangMatch(t + 3, ++at, cap)) { cap[t[1] - '1'].assign(s, at); return true; }
            return false;
        }
        if (*t != *s) return false; // also ends when the status is shorter
    }
    return !*s;
}
inline int LangSlots(const char* s) { int m = 0; for (; *s; ++s) if (s[0] == '{' && s[1] >= '1' && s[1] <= '8' && s[2] == '}') m |= 1 << (s[1] - '1'); return m; }

// First match wins: a longer form comes before a shorter one that would also match.
static const char* const kLangStatus[] = {
    "DLSS: not initialised yet", "DLSS: ready (waiting for the first frame)", "DLSS: ready (idle)",
    "DLSS active: {1} x {2} -> {3} x {4} ({5})",
    "DLSS: not used because {1} - reinstall the mod's files",
    "DLSS: NGX init failed ({1}) - NVIDIA RTX GPU and driver required",
    "DLSS: not available (init result {1}, driver update needed; {2})", "DLSS: not available (init result {1}; {2})",
    "under Proton DLSS needs an NVIDIA GPU and the launch option PROTON_ENABLE_NVAPI=1", "is nvngx_dlss.dll in the game folder?",
    "FSR: not initialised yet", "FSR: ready (waiting for the first frame)", "FSR: ready (idle)",
    "FSR active: {1} x {2} -> {3} x {4} ({5})",
    "FSR: not used because {1} - reinstall the mod's files",
    "FSR: ID3D11Device5 not available (Windows 10 1703 or later needed)",
    "FSR: D3D12 device creation failed ({1}) - DirectX 12 GPU needed",
    "FSR: its Direct3D 12 device was lost ({1}) - restart the game to use it again",
    "FSR: amd_fidelityfx_loader_dx12.dll not found next to the mod's DLL (error {1})",
    "FSR: no FSR upscaler available (query {1}; is amd_fidelityfx_upscaler_dx12.dll in the game folder?)",
    "FSR: shared input textures could not be created (Proton: D3D11/D3D12 resource sharing between DXVK and vkd3d-proton is not available on this setup)",
    "FSR (built-in): not initialised yet", "FSR (built-in): ready (waiting for the first frame)", "FSR (built-in): ready (idle)",
    "FSR (built-in): needs Direct3D feature level 11_0",
    "FSR (built-in): this GPU/driver cannot read R16G16_FLOAT textures through UAVs (typed UAV loads: {1}, format: {2})",
    "FSR 3.1.4 (built-in, experimental): {1} x {2} -> {3} x {4}, {5}", "FSR 3.1.4 (built-in, experimental): {1} x {2} -> {3} x {4}",
    "XeSS: not initialised yet", "XeSS: ready (waiting for the first frame)", "XeSS: ready (idle)",
    "XeSS active: {1} x {2} -> {3} x {4} (XeSS {5}, {6})",
    "XeSS: not used because {1} - reinstall the mod's files",
    "XeSS: not available under Wine / Proton (it needs D3D11 / D3D12 resource sharing)",
    "XeSS: not available on {1}: GPU not supported (needs Shader Model 6.4 with DP4a) ({2})",
    "XeSS: not available on {1}: driver not supported (update the GPU driver) ({2})", "XeSS: not available on {1}: {2} ({3})",
    "XeSS: ID3D11Device5 not available (Windows 10 1703 or later needed)",
    "XeSS: libxess.dll needs the Microsoft Visual C++ 2015-2022 Redistributable (x64) - install it from Microsoft",
    "XeSS: libxess.dll could not be loaded (error {1})",
    "XeSS: D3D12 device creation failed ({1}) - DirectX 12 GPU needed",
    "XeSS: its Direct3D 12 device was lost ({1}) - restart the game to use it again",
    "XeSS: render scale not supported by XeSS at this resolution - pick another mode",
    "Now {1}% of your resolution. Target {2} fps ({3} ms); last: {4} ms per frame, GPU {5} ms. {6}", "Starting...",
    "Now {1}% of your resolution. Target {2} fps drawn by the game ({3} fps shown); last: {4} ms per frame, GPU {5} ms. {6}",
    "started at your quality level", "lowest allowed render scale changed", "highest allowed render scale changed",
    "a lower resolution did not raise the frame rate: not lowering for {1} s",
    "below the target frame rate: lower resolution", "headroom: higher resolution",
    "Frame rate / latency: idle", "limit {1} fps", "no limit", "Reflex unavailable", "Reflex on + boost", "Reflex on", "Reflex off",
    "Anti-Lag 2 unavailable", "Anti-Lag 2 on", "Anti-Lag 2 off",
    // parts inside the brackets, separated by ", "
    "DLAA", "Native AA", "Ultra Quality Plus", "Ultra Quality", "Quality", "Balanced", "Performance", "Ultra Performance", "Custom",
    "Automatic resolution", "automatic model", "unknown preset", "CNN", "Transformer", "Transformer 2", "preset {1}", "reversed depth", "sharpened", "yes", "no",
};

inline std::string LangStatusText(LangTable& t, const std::string& s, int depth = 0)
{
    for (const char* tpl : kLangStatus) {
        if (strstr(s.c_str(), ", ") && !strstr(tpl, ", ") && !strstr(tpl, ": ")) continue; // one part of a list, not all of it
        std::string cap[8];
        if (!LangMatch(tpl, s.c_str(), cap)) continue;
        const char* tr = LangFind(t, nullptr, tpl, false);
        if (!tr || LangSlots(tr) != LangSlots(tpl)) return s; // no (usable) translation: English
        std::string out;
        for (const char* p = tr; *p;) {
            if (p[0] == '{' && p[1] >= '1' && p[1] <= '8' && p[2] == '}') { const std::string& c = cap[p[1] - '1']; out += depth < 3 ? LangStatusText(t, c, depth + 1) : c; p += 3; }
            else out += *p++;
        }
        return out;
    }
    const size_t at = s.find(", ");
    if (at == std::string::npos || depth >= 8) return s;
    return LangStatusText(t, s.substr(0, at), depth + 1) + ", " + LangStatusText(t, s.substr(at + 2), depth + 1);
}

