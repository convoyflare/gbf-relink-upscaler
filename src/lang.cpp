// Menu languages: finds the .po files (resources LANG_* in this DLL, then relink_hook_lang_<code>.po next to it, which
// replaces a built-in one) and holds the active table. The parsing and the checks are in lang_core.h.
#define WIN32_LEAN_AND_MEAN
#include "overlay.h"
#include "lang.h"
#include <set>
#ifdef RELINK_DEV
#include "imgui.h"
#include "imgui_internal.h" // ImHashStr
#endif

static std::vector<LangInfo> g_list;
static std::unordered_map<std::string, std::string> g_src; // code -> file text
static std::unordered_map<std::string, std::wstring> g_ext; // code -> external file, read again at every switch
static bool g_scanned = false, g_on = false;
static LangTable g_t;
static LangInfo g_cur;

static LangInfo InfoOf(const LangTable& t)
{
    LangInfo i; i.code = t.code; i.name = t.name; i.english = t.english; i.font = t.font.empty() ? "latin" : t.font;
    i.machine = t.machine; i.total = (int)t.rows.size(); return i;
}
static void AddLang(const std::string& text, const wchar_t* extPath)
{
    LangTable t;
    if (!LangParse(text.data(), text.size(), t) || _stricmp(t.code.c_str(), "en") == 0) { Log("menu language: %ls is not a usable language file", extPath ? extPath : L"(built in)"); return; }
    if (t.dropped) Log("menu language %s: %d texts refused", t.code.c_str(), t.dropped);
    bool found = false;
    for (LangInfo& i : g_list) if (_stricmp(i.code.c_str(), t.code.c_str()) == 0) { t.code = i.code; i = InfoOf(t); found = true; } // "DE" = "de"
    if (!found) g_list.push_back(InfoOf(t));
    if (extPath) g_ext[t.code] = extPath; else g_src[t.code] = text;
}
static bool ReadSmall(const wchar_t* path, std::string& out)
{
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{}; DWORD got = 0; bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 512 * 1024;
    if (ok) { out.resize((size_t)sz.QuadPart); ok = ReadFile(f, &out[0], (DWORD)out.size(), &got, nullptr) && got == out.size(); }
    CloseHandle(f); return ok;
}
static BOOL CALLBACK OnRes(HMODULE m, LPCWSTR type, LPWSTR name, LONG_PTR)
{
    if (IS_INTRESOURCE(name) || wcsncmp(name, L"LANG_", 5) != 0) return TRUE;
    HRSRC r = FindResourceW(m, name, type); HGLOBAL g = r ? LoadResource(m, r) : nullptr;
    const char* p = g ? (const char*)LockResource(g) : nullptr;
    if (p) AddLang(std::string(p, SizeofResource(m, r)), nullptr);
    return TRUE;
}
const std::vector<LangInfo>& Lang_List()
{
    if (g_scanned) return g_list;
    g_scanned = true;
    HMODULE m = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&OnRes, &m))
        EnumResourceNamesW(m, RT_RCDATA, OnRes, 0);
    wchar_t q[MAX_PATH]; swprintf_s(q, L"%s\\relink_hook_lang_*.po", g_dir);
    WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(q, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        int n = 0;
        do { std::wstring p = std::wstring(g_dir) + L"\\" + fd.cFileName; std::string s; if (ReadSmall(p.c_str(), s)) AddLang(s, p.c_str()); }
        while (++n < 32 && FindNextFileW(h, &fd));
        FindClose(h);
    }
    return g_list;
}
bool Lang_Load(const char* code)
{
    g_on = false; g_t = LangTable{};
    if (_stricmp(code, "en") == 0) return true;
    for (LangInfo& i : const_cast<std::vector<LangInfo>&>(Lang_List())) {
        if (_stricmp(i.code.c_str(), code) != 0) continue;
        std::string text; const auto ext = g_ext.find(i.code);
        if (ext == g_ext.end() || !ReadSmall(ext->second.c_str(), text)) { const auto own = g_src.find(i.code); if (own == g_src.end()) return false; text = own->second; }
        LangTable t;
        if (!LangParse(text.data(), text.size(), t) || _stricmp(t.code.c_str(), i.code.c_str()) != 0) {
            const auto own = g_src.find(i.code); // an edited file that broke: the built-in text, when there is one
            Log("menu language %s: the file next to the mod is not usable%s", i.code.c_str(), own != g_src.end() ? ", using the built-in one" : "");
            t = LangTable{};
            if (own == g_src.end() || !LangParse(own->second.data(), own->second.size(), t)) return false;
        }
        t.code = i.code;
        g_t = std::move(t); g_cur = i = InfoOf(g_t); g_on = true;
        return true;
    }
    return false;
}
bool Lang_On() { return g_on; }
const LangInfo* Lang_Current() { return g_on ? &g_cur : nullptr; }
int Lang_CountMissing(bool (*has)(unsigned, void*), void* u, int* total)
{
    std::set<unsigned> seen; int miss = 0;
    for (const auto& r : g_t.rows) for (const char *p = r.second.text.c_str(), *e = p + r.second.text.size(); p < e;) {
        const unsigned c = LangChar(p, e); if (!c) break;
        if (c > 32 && seen.insert(c).second && !has(c, u)) ++miss;
    }
    if (total) *total = (int)seen.size();
    return miss;
}
const char* T(const char* en) { const char* r = g_on ? LangFind(g_t, nullptr, en, false) : nullptr; return r ? r : en; }
const char* Tc(const char* ctx, const char* en) { const char* r = g_on ? LangFind(g_t, ctx, en, false) : nullptr; return r ? r : en; }
const char* TF(const char* en) { const char* r = g_on ? LangFind(g_t, nullptr, en, true) : nullptr; return r ? r : en; }
const char* TL(const char* en)
{
    if (!g_on) return en;
    const char* h = strstr(en, "##");
    const char* tr = LangFind(g_t, nullptr, (h ? std::string(en, h) : std::string(en)).c_str(), false);
    if (!tr) return en;
    static char buf[4][512]; static int k = 0; k = (k + 1) & 3;
    const int n = snprintf(buf[k], sizeof(buf[k]), "%s###%s", tr, en); // ImGui hashes only what follows ###
    if (n <= 0 || n >= (int)sizeof(buf[k])) return en;
#ifdef RELINK_DEV
    if (ImHashStr(buf[k]) != ImHashStr(en)) { static int logs = 0; if (logs++ < 20) Log("menu language: id of '%s' changed by its translation", en); }
#endif
    return buf[k];
}
std::string TStatus(const char* en) { return g_on ? LangStatusText(g_t, en) : std::string(en); }

