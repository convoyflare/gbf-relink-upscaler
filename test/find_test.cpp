// Tests src/gamefind.cpp without the game running: reads an exe (or an image that somebody already mapped) and looks for the places.
//   find_test <game exe>                       must give exactly the values of the build the mod knows
//   find_test <image.npy> <truth.json>         simulated game update: every place right or refused, never wrong
//   find_test <any other exe> none             must find nothing
//   find_test <game exe> damage <n>            n times: changes bytes at random inside the fingerprints; never wrong
//   find_test lies                             made-up exes (fake_engine.h) in which the fingerprints agree on something wrong: refused
// Exit code 0: passed.
#define _CRT_SECURE_NO_WARNINGS
#include <string>
#include "fake_engine.h" // with ../src/gamefind.cpp
#include <chrono>
#include <vector>

static std::vector<uint8_t> ReadAll(const char* path)
{
    std::vector<uint8_t> d; FILE* f = fopen(path, "rb"); if (!f) return d;
    _fseeki64(f, 0, SEEK_END); d.resize((size_t)_ftelli64(f)); _fseeki64(f, 0, SEEK_SET);
    if (fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
    fclose(f); return d;
}
static std::vector<uint8_t> Map(const std::vector<uint8_t>& raw) // like the loader does it, without relocating
{
    std::vector<uint8_t> img;
    if (raw.size() < 4096 || U32(raw.data()) % 65536 != IMAGE_DOS_SIGNATURE) return img;
    const uint32_t pe = U32(raw.data() + 0x3c); if (pe + sizeof(IMAGE_NT_HEADERS64) > raw.size()) return img;
    IMAGE_NT_HEADERS64 nt; memcpy(&nt, raw.data() + pe, sizeof(nt));
    if (nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return img;
    img.resize(nt.OptionalHeader.SizeOfImage); memcpy(img.data(), raw.data(), nt.OptionalHeader.SizeOfHeaders);
    for (int i = 0; i < nt.FileHeader.NumberOfSections; ++i) {
        IMAGE_SECTION_HEADER s; memcpy(&s, raw.data() + pe + 24 + nt.FileHeader.SizeOfOptionalHeader + i * sizeof(s), sizeof(s));
        const size_t n = s.Misc.VirtualSize < s.SizeOfRawData ? s.Misc.VirtualSize : s.SizeOfRawData;
        if (s.PointerToRawData + n <= raw.size() && s.VirtualAddress + n <= img.size()) memcpy(img.data() + s.VirtualAddress, raw.data() + s.PointerToRawData, n);
    }
    return img;
}
static uint64_t Base(const uint8_t* img) { const uint32_t pe = U32(img + 0x3c); IMAGE_NT_HEADERS64 nt; memcpy(&nt, img + pe, sizeof(nt)); return nt.OptionalHeader.ImageBase; }

// right / refused / wrong places; false when one is wrong
static bool Compare(const uint32_t (&got)[kGamePlaces], const uint32_t (&want)[kGamePlaces], int* right, int* refused, bool print)
{
    bool ok = true; *right = *refused = 0;
    for (int p = 0; p < kGamePlaces; ++p) {
        if (!got[p]) { ++*refused; if (print) printf("  %-15s refused\n", GamePlaceName(p)); }
        else if (got[p] == want[p]) ++*right;
        else { ok = false; printf("  %-15s WRONG: %#x, should be %#x\n", GamePlaceName(p), got[p], want[p]); }
    }
    return ok;
}

// Every part that is said to be there has all its places, and every part that has them is said to be there.
static bool Parts(unsigned g, const uint32_t (&got)[kGamePlaces])
{
    auto all = [&](int from, int to) { for (int p = from; p <= to; ++p) if (!got[p]) return false; return true; };
    const bool s = all(GP_renderW, GP_index), c = all(GP_camMode, GP_camDirty), t = all(GP_taaSlot, GP_resetFlag);
    const bool ok = g == ((s ? kFoundSizes : 0u) | (s && c ? kFoundCamera : 0u) | (s && t ? kFoundTaa : 0u));
    if (!ok) printf("  the parts said to be there (%u) are not those whose places are: FAIL\n", g);
    return ok;
}

static int Lies()
{
    struct Lie { const char* kind; std::vector<int> refused; };
    const Lie lies[] = {
        { "1", {} }, // nothing wrong with it
        { "exchanged", { GP_entryInternalW, GP_entryInternalH, GP_entryOutputW, GP_entryOutputH } }, // internal and output size in the table
        { "minus", { GP_entryInternalW, GP_entryInternalH, GP_entryOutputW, GP_entryOutputH } },     // the table is said to start behind itself: an offset of -4
        { "three", { GP_outputW, GP_index, GP_camMode, GP_resetFlag } },                          // several things at one place
        { "inside", { GP_table, GP_internalW, GP_internalH } },                                  // a variable in the middle of the table
        { "shifted", { GP_camW, GP_camH, GP_camAspect, GP_camOwnSize, GP_camDirty } },            // another pair of sizes in the camera
        { "args", { GP_taaFn, GP_taaSlot } },                                                    // the TAA function takes something else now
        { "bounds", { GP_index, GP_camMode, GP_resetRequest, GP_renderH, GP_camHolders, GP_holderCam } }, // in the code, behind the end, in read-only data, between two numbers, no list of pointers, no pointer
        { "twice", { GP_internalW, GP_internalH } },                                             // every fingerprint for them is there twice, and the first hits agree on a wrong place
        { "onetaa", { GP_taaFn, GP_taaSlot } },                                                  // one fingerprint only, for another function of the class
    };
    int bad = 0;
    for (const Lie& lie : lies) {
        FakeEngine& e = *new FakeEngine; if (!e.Start(lie.kind, 1920, 1080)) { printf("no memory\n"); return 2; }
        uint32_t got[kGamePlaces]; char note[1200]; int right, refused;
        const unsigned parts = GameFind(e.img, FakeEngine::kSize, (uint64_t)e.img, got, note, sizeof(note));
        bool ok = Parts(parts, got) && Compare(got, e.at, &right, &refused, false) && (!lie.refused.empty() || !refused);
        for (int p : lie.refused) if (got[p]) { ok = false; printf("  %s should have been refused\n", GamePlaceName(p)); }
        printf("%s: %d right, %d refused%s%s%s\n", lie.kind, right, refused, note[0] ? ": " : "", note, ok ? "" : "  <- FAIL"); bad += !ok;
        VirtualFree(e.img, 0, MEM_RELEASE); delete &e;
    }
    // two fingerprints that were in two functions once, but now match in the same one, are one witness
    Votes v{}; v.n = 2; v.value[0] = v.value[1] = 7; v.func[0] = 1; v.func[1] = 2; v.here[0] = v.here[1] = 5; uint32_t out = 0;
    if (Judge(v, &out) != -1) { ++bad; printf("same function now: FAIL\n"); }
    v.here[1] = 6; if (Judge(v, &out) != 1 || out != 7) { ++bad; printf("two functions: FAIL\n"); }
    // the same bytes behind a prefix are the end of another instruction (44 8B 05 is mov r8d, 8B 05 is mov eax): not the place, but not "only once" either
    const uint8_t load[] = { 0x8B, 0x05, 1, 2, 3, 4, 0x48, 0x83, 0xF8, 0x06, 0x0F, 0x83 };
    for (int with = 1; with <= 3; ++with) {
        uint8_t code[64] = {}; Pattern scan; if (!Parse("8B 05 ?? ?? ?? ?? 48 83 F8 06 0F 83", &scan)) return 2;
        if (with & 1) { memcpy(code + 8, load, sizeof(load)); code[7] = 0x44; }
        if (with & 2) { memcpy(code + 40, load, sizeof(load)); code[39] = 0x90; }
        Scan(code, sizeof(code), 0x1000, &scan, 1); const bool counts = scan.hits == 1 && scan.at;
        if (counts != (with == 2) || (counts && scan.at != 0x1028)) { ++bad; printf("prefix in front (%d): %d hits, at %#x: FAIL\n", with, scan.hits, scan.at); }
    }
    // a function listed in two pieces: the later one points back to the first
    std::vector<uint8_t> img(0x4000); auto put = [&](uint32_t at, std::initializer_list<uint32_t> d) { for (uint32_t x : d) { memcpy(&img[at], &x, 4); at += 4; } };
    Layout l{}; l.sect[0] = { 0, 0x4000, false, false }; l.n = 1; l.pdata = 0x3000; l.pdataSize = 36;
    put(0x3000, { 0x1000, 0x1100, 0x2000, 0x1200, 0x1300, 0x2100, 0x1300, 0x1380, 0x2000 }); img[0x2000] = 1; img[0x2100] = 1 | UNW_FLAG_CHAININFO << 3; img[0x2102] = 3; put(0x2100 + 4 + 8, { 0x1000, 0x1100, 0x2000 });
    const uint32_t ask[][2] = { { 0x1000, 0x1000 }, { 0x10ff, 0x1000 }, { 0x1100, 0 }, { 0x1250, 0x1000 }, { 0x1300, 0x1300 }, { 0x1380, 0 }, { 0x10, 0 } };
    for (auto& a : ask) if (FunctionAt(img.data(), l, a[0]) != a[1]) { ++bad; printf("function at %#x: %#x instead of %#x: FAIL\n", a[0], FunctionAt(img.data(), l, a[0]), a[1]); }
    printf(bad ? "FAIL\n" : "PASS\n"); return bad ? 1 : 0;
}

int main(int argc, char** argv)
{
    if (argc < 2) { printf("usage: see the top of find_test.cpp\n"); return 2; }
    if (!strcmp(argv[1], "lies")) return Lies();
    const std::string path = argv[1], what = argc > 2 ? argv[2] : "";
    std::vector<uint8_t> raw = ReadAll(path.c_str()), img;
    if (raw.empty()) { printf("cannot read %s\n", path.c_str()); return 2; }
    if (path.size() > 4 && path.substr(path.size() - 4) == ".npy") img.assign(raw.begin() + 10 + (raw[8] | raw[9] << 8), raw.end()); else img = Map(raw);
    raw.clear(); raw.shrink_to_fit();
    if (img.empty()) { printf("%s is no 64-bit exe\n", path.c_str()); return what == "none" ? 0 : 2; }
    uint32_t want[kGamePlaces]; memcpy(want, kKnownPlaces, sizeof(want));
    if (what.size() > 5 && what.substr(what.size() - 5) == ".json") {
        const std::vector<uint8_t> j = ReadAll(what.c_str()); const std::string s(j.begin(), j.end());
        for (int p = 0; p < kGamePlaces; ++p) {
            const std::string key = std::string("\"") + GamePlaceName(p) + "\""; const size_t at = s.find(key);
            if (at == std::string::npos) { printf("%s is missing in %s\n", GamePlaceName(p), what.c_str()); return 2; }
            want[p] = (uint32_t)strtoul(s.c_str() + s.find(':', at) + 1, nullptr, 0);
        }
    }
    uint32_t got[kGamePlaces]; char note[1200]; int right, refused;
    if (what == "damage") {
        // which bytes belong to fingerprints today
        Layout l; ReadLayout(img.data(), img.size(), &l); std::vector<uint32_t> at; auto pat = std::make_unique<Pattern[]>(kPrintCount);
        for (int i = 0; i < kPrintCount; ++i) Parse(kPrints[i].bytes, &pat[i]);
        Scan(img.data() + l.text.at, l.text.size, l.text.at, pat.get(), kPrintCount);
        for (int i = 0; i < kPrintCount; ++i) for (int k = 0; k < pat[i].n; ++k) at.push_back(pat[i].at + k);
        const int rounds = argc > 3 ? atoi(argv[3]) : 20; uint32_t rnd = 12345; int bad = 0, full = 0, some = 0;
        auto next = [&] { rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5; return rnd; };
        for (int r = 0; r < rounds; ++r) {
            std::vector<std::pair<uint32_t, uint8_t>> undo;
            for (uint32_t n = 1 + next() % (1 + (uint32_t)at.size() / (r % 2 ? 40 : 800)); n; --n) { const uint32_t a = at[next() % at.size()]; undo.push_back({ a, img[a] }); img[a] = (uint8_t)next(); }
            const unsigned g = GameFind(img.data(), img.size(), Base(img.data()), got, note, sizeof(note));
            if (!Compare(got, want, &right, &refused, false) || !Parts(g, got)) { ++bad; printf("  in round %d (%zu bytes changed)\n", r, undo.size()); }
            if (g == (kFoundSizes | kFoundCamera | kFoundTaa)) ++full; else if (g) ++some;
            for (size_t i = undo.size(); i--;) img[undo[i].first] = undo[i].second;
        }
        const bool ok = !bad && (full + some) * 3 >= rounds; // with all of it refused it would prove nothing
        printf("damage: %d rounds, everything found in %d, a part in %d, wrong in %d\n%s\n", rounds, full, some, bad, ok ? "PASS" : "FAIL");
        return ok ? 0 : 1;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const unsigned g = GameFind(img.data(), img.size(), Base(img.data()), got, note, sizeof(note));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    printf("%s: found%s%s%s%s in %.0f ms%s%s\n", path.substr(path.find_last_of("/\\") + 1).c_str(), g & kFoundSizes ? " sizes" : "", g & kFoundCamera ? " camera" : "", g & kFoundTaa ? " taa" : "", g ? "" : " nothing", ms, note[0] ? "; missing: " : "", note);
    if (what == "none") { printf(g ? "FAIL: nothing should be found\n" : "PASS\n"); return g ? 1 : 0; }
    const bool ok = Compare(got, want, &right, &refused, false) && Parts(g, got);
    printf("%d right, %d refused%s\n", right, refused, ok ? "" : ", WRONG ones above");
    // simulated updates in which nothing misleading was planted have to be found completely, otherwise a refusal looks like a success
    const std::string file = path.substr(path.find_last_of("/\\") + 1);
    const bool all = what.empty() || !file.compare(0, 4, "move") || !file.compare(0, 7, "changed") || !file.compare(0, 5, "files") || !file.compare(0, 6, "layout");
    bool pass = ok && (all ? refused == 0 : true);
    if (what.empty()) { // today's exe: every fingerprint is there once (a dead one would be missed by nobody)
        Layout l; ReadLayout(img.data(), img.size(), &l); auto pat = std::make_unique<Pattern[]>(kPrintCount); for (int i = 0; i < kPrintCount; ++i) Parse(kPrints[i].bytes, &pat[i]);
        Scan(img.data() + l.text.at, l.text.size, l.text.at, pat.get(), kPrintCount);
        for (int i = 0; i < kPrintCount; ++i) {
            if (pat[i].hits != 1) { pass = false; printf("  fingerprint %s: there %d times: FAIL\n", kPrints[i].name, pat[i].hits); }
        }
    }
    printf(pass ? "PASS\n" : "FAIL\n");
    return pass ? 0 : 1;
}
