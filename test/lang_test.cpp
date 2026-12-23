// Menu translations (src/lang_core.h) without the game or ImGui: the file parser, the printf check, the status line
// templates and the shipped files. Built and run by test\run_lang.cmd.   lang_test.exe <folder with the .po files>
// Exit 1 if a check fails.
#include "lang_core.h"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>

static int g_fail = 0, g_ok = 0;
static void Check(bool ok, const char* what) { if (ok) ++g_ok; else { ++g_fail; printf("  FAIL: %s\n", what); } }

static const char* const kHead = "msgid \"\"\nmsgstr \"\"\n\"Language: xx\\n\"\n\"X-Native-Name: Xx\\n\"\n\"X-English-Name: Test\\n\"\n\"X-Font: latin\\n\"\n\n";
static bool Parse(const std::string& s, LangTable& t) { t = LangTable{}; return LangParse(s.data(), s.size(), t); }
static std::string Row(const char* id, const char* str) { return std::string("msgid \"") + id + "\"\nmsgstr \"" + str + "\"\n\n"; }

int main(int argc, char** argv)
{
    // printf conversions: same number, order and spelling, nothing dangerous
    struct { const char* en; const char* tr; bool ok; } specs[] = {
        { "%d fps", "x %d", true }, { "%d fps", "x %s", false }, { "%d fps", "x", false }, { "%d fps", "%d %d", false },
        { "%s, preset %c", "%s %c", true }, { "%s, preset %c", "%c %s", false }, { "Now: %s", "%n", false }, { "Now: %s", "%*s", false },
        { "Now: %s", "%s %", false }, { "off", "50 % de", false }, { "off", "aus", true }, { "1%% low %.0f fps", "1 %% x %.0f", true },
        { "%ls detected", "%s x", false }, { "%.0f ms", "%.1f ms", false }, { "%d", "%1$d", false } };
    for (auto& s : specs) { char w[200]; snprintf(w, sizeof w, "printf check '%s' -> '%s' should be %s", s.en, s.tr, s.ok ? "accepted" : "refused"); Check(LangSameSpecs(s.en, s.tr) == s.ok, w); }

    // the parser
    LangTable t; const std::string h = kHead;
    Check(Parse(h + Row("Mode", "Modus"), t) && t.rows.size() == 1 && t.code == "xx" && t.name == "Xx" && t.english == "Test" && t.font == "latin", "plain file");
    Check(!strcmp(LangFind(t, nullptr, "Mode", false), "Modus") && !LangFind(t, nullptr, "Other", false) && !LangFind(t, nullptr, "", false), "lookup");
    { std::string c = "\xEF\xBB\xBF"; for (char ch : h + Row("Mode", "Modus")) { if (ch == '\n') c += '\r'; c += ch; } Check(Parse(c, t) && t.rows.size() == 1 && t.name == "Xx", "BOM and CRLF"); }
    Check(Parse(h + "msgid \"\"\n\"a\\n\"\n\"b\"\nmsgstr \"\"\n\"c\\n\"\n\"d\"\n", t) && LangFind(t, nullptr, "a\nb", false) && !strcmp(LangFind(t, nullptr, "a\nb", false), "c\nd"), "multi-line texts, no blank line at the end");
    Check(Parse(h + "#, fuzzy\n" + Row("A", "a") + Row("B", "b"), t) && t.machine == 1 && t.rows.size() == 2, "fuzzy is counted for its own row only");
    Check(Parse(h + "msgctxt \"Reflex\"\n" + Row("Off", "aus") , t) && !LangFind(t, nullptr, "Off", false) && LangFind(t, "Reflex", "Off", false), "context");
    Check(Parse(h + Row("%d fps", "%s fps"), t) && !LangFind(t, nullptr, "%d fps", true), "a wrong format row is not used");
    Check(!Parse(h + Row("Mode", "\xC3"), t), "cut-off UTF-8 refused");
    Check(!Parse(h + Row("Mode", "\xC0\xAF"), t), "overlong UTF-8 refused");
    Check(!Parse(h + std::string(520 * 1024, ' '), t), "too large refused");
    Check(!Parse(Row("Mode", "Modus"), t), "no header refused");
    Check(!Parse("msgid \"\"\nmsgstr \"\"\n\"Language: ../x\\n\"\n\"X-Native-Name: X\\n\"\n\"X-English-Name: X\\n\"\n", t), "bad code refused");
    Check(Parse("msgid \"\"\nmsgstr \"\"\n\"Language: pt_BR\\n\"\n\"X-Native-Name: X\\n\"\n\"X-English-Name: X\\n\"\n", t) && t.code == "pt-BR", "pt_BR, as .po editors write it, is pt-BR");
    const char* const badText[] = { "x##y", "x#", "x\xE2\x80\xAEy", "x\xF0\x9F\x98\x80", "x\\qy", "x\x01y" };
    for (const char* b : badText) Check(Parse(h + Row("Mode", b) + Row("B", "b"), t) && t.dropped == 1 && t.rows.size() == 1, b);

    // status lines: real ones, in a table whose translation of a template is "<template>"
    std::string all = h; for (const char* s : kLangStatus) { std::string e; for (const char* p = s; *p; ++p) { if (*p == '"' || *p == '\\') e += '\\'; e += *p; } all += Row(e.c_str(), ("<" + e + ">").c_str()); }
    Check(Parse(all, t) && !t.dropped, "status table");
    LangTable none; Parse(h, none);
    struct { const char* en; const char* out; } st[] = {
        { "DLSS active: 1920 x 1080 -> 3840 x 2160 (Performance, automatic model)", "<DLSS active: 1920 x 1080 -> 3840 x 2160 (<Performance>, <automatic model>)>" },
        { "DLSS active: 1920 x 1080 -> 3840 x 2160 (Automatic resolution, Transformer, preset K, reversed depth, sharpened)", "<DLSS active: 1920 x 1080 -> 3840 x 2160 (<Automatic resolution>, <Transformer>, <preset K>, <reversed depth>, <sharpened>)>" },
        { "DLSS: NGX init failed (0xBAD00001) - NVIDIA RTX GPU and driver required", "<DLSS: NGX init failed (0xBAD00001) - NVIDIA RTX GPU and driver required>" },
        { "DLSS: not available (init result 0xBAD00002, driver update needed; is nvngx_dlss.dll in the game folder?)", "<DLSS: not available (init result 0xBAD00002, driver update needed; <is nvngx_dlss.dll in the game folder?>)>" },
        { "DLSS: not available (init result 0xBAD00002; is nvngx_dlss.dll in the game folder?)", "<DLSS: not available (init result 0xBAD00002; <is nvngx_dlss.dll in the game folder?>)>" },
        { "XeSS: not available on Some GPU: GPU not supported (needs Shader Model 6.4 with DP4a) (-1)", "<XeSS: not available on Some GPU: GPU not supported (needs Shader Model 6.4 with DP4a) (-1)>" },
        { "limit 60 fps, Reflex on", "<limit 60 fps>, <Reflex on>" }, { "no limit, Reflex on + boost", "<no limit>, <Reflex on + boost>" },
        { "Now 58% of your resolution. Target 120 fps (8.3 ms); last: 7.9 ms per frame, GPU 6.1 ms. headroom: higher resolution", "<Now 58% of your resolution. Target 120 fps (8.3 ms); last: 7.9 ms per frame, GPU 6.1 ms. <headroom: higher resolution>>" },
        { "FSR 3.1.4 (built-in, experimental): 1280 x 720 -> 3840 x 2160", "<FSR 3.1.4 (built-in, experimental): 1280 x 720 -> 3840 x 2160>" },
        { "DLSS: CreateFeature 1x1 -> 2x2 quality 0 failed (0x1)", "DLSS: CreateFeature 1x1 -> 2x2 quality 0 failed (0x1)" }, { "", "" } };
    for (auto& s : st) { const std::string r = LangStatusText(t, s.en); if (r != s.out) printf("    got: %s\n", r.c_str()); Check(r == s.out, s.en); Check(LangStatusText(none, s.en) == s.en, "no table: unchanged"); }

    // the shipped files: nothing refused, every format row usable
    for (const char* code : { "de", "ja", "zh-CN" }) {
        std::ifstream f(std::string(argc > 1 ? argv[1] : "src/lang") + "/" + code + ".po", std::ios::binary);
        std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const bool ok = Parse(s, t);
        s.erase(std::remove(s.begin(), s.end(), '\r'), s.end()); // a fresh copy from git has Windows line endings: the blank line between two entries is looked for below
        printf("  %s: %zu texts, %d machine translated, %d refused\n", code, t.rows.size(), t.machine, t.dropped);
        Check(ok && t.code == code && !t.dropped && t.rows.size() > 200, code);
        // rows marked c-format in the file must really be usable as formats
        for (size_t at = 0; (at = s.find("c-format", at)) != std::string::npos; at += 8) {
            const size_t end = s.find("\n\n", at), id = s.find("msgid ", at);
            std::string one = std::string(kHead) + s.substr(id, (end == std::string::npos ? s.size() : end) - id) + "\n"; LangTable x;
            Check(Parse(one, x) && x.rows.size() == 1 && LangSameSpecs(x.rows.begin()->first.c_str(), x.rows.begin()->second.text.c_str()), "conversions of a c-format row");
        }
        // damaged files must never crash (only the result may differ)
        srand(1); for (int i = 0; i < 300; ++i) { std::string d = s; for (int k = 0; k < 20 && !d.empty(); ++k) d[((size_t)rand() * 32768 + rand()) % d.size()] = (char)rand(); LangTable x; if (Parse(d, x)) for (auto& r : x.rows) LangFind(x, nullptr, r.first.c_str(), true); }
    }
    printf(g_fail ? "LANG TEST: %d FAILED\n" : "LANG TEST: ALL PASSED\n", g_fail);
    return g_fail ? 1 : 0;
}
