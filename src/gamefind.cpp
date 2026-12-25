// gamefind.cpp - finds the places the mod uses in the game's exe again after a game update (see gamefind.h).
//
// How: a "fingerprint" is a short piece of the game's code with everything left open that changes when the game is built
// again (addresses, distances). What was left open tells where the value is that this code works with. A fingerprint only
// counts when it is in the game exactly once, and a place only when fingerprints from at least two different functions
// (in the build the mod knows and in this one) give the same answer and none gives another one; lines that the compiler has
// copied into several functions are one witness. The TAA function also has
// to be in the class table of the class with that name. The values inside one of the game's objects have to keep their
// distances. Whatever is not certain is reported as missing: the mod writes to some of these places.
// Nothing here writes to the game, and nothing here is used while the exe is the build the mod knows.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <memory>
#include "gamefind.h"

const uint32_t kKnownPlaces[kGamePlaces] = {
#define X(name, value) value,
    GAME_PLACES(X)
#undef X
};
const char* GamePlaceName(int place)
{
    static const char* const names[kGamePlaces] = {
#define X(name, value) #name,
        GAME_PLACES(X)
#undef X
    };
    return place >= 0 && place < kGamePlaces ? names[place] : "?";
}

namespace {
enum Kind : uint8_t {
    kRel32,  // the place = end of the instruction + the signed 32-bit number in it
    kRva32,  // the 32-bit number itself is the RVA (array access with the exe's base in a register)
    kNum32,  // the 32-bit number is the value (structure offset, size)
    kNum8,   // the same with 8 bits
    kSite,   // the place = the function the fingerprint is in; at: where that starts today, seen from the fingerprint
};
constexpr uint8_t kNoGive = 0xFF;
struct Give { uint8_t place = kNoGive; Kind kind = kRel32; int16_t at = 0; uint8_t end = 0; int16_t add = 0; }; // at: where in the fingerprint; end: where that instruction ends (kRel32)
struct Print { const char* name; uint32_t func; const char* bytes; Give gives[10]; }; // func: whose lines these are, by the start of that function today; copies of them in other functions have the same number
#include "gamefind_prints.h"
const char kTaaTakes[] = "trans@TemporalAntiAliasingComponent@cy@@UEAAXV?$shared_ptr@$$CBVTemporalAntiAliasingParameter@cy@@@std@@@Z@"; // void trans(shared_ptr<const ...>)
constexpr int kPrintCount = (int)(sizeof(kPrints) / sizeof(kPrints[0]));

constexpr int kMaxBytes = 64;
struct Pattern { uint8_t b[kMaxBytes], m[kMaxBytes]; int n, anchor, next, hits; uint32_t at; }; // it counts with one hit and at not 0

struct Range { uint32_t at, size; bool write, exec; };
struct Layout { Range sect[32]; int n; Range text; uint32_t pdata, pdataSize; };

uint32_t U32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint64_t U64(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }

bool Readable(const uint8_t* p, size_t n)
{
    const uint8_t* end = p + n;
    while (p < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        p = (const uint8_t*)mbi.BaseAddress + mbi.RegionSize;
    }
    return true;
}

bool ReadLayout(const uint8_t* img, size_t size, Layout* l)
{
    *l = {};
    if (size < 4096 || U32(img) % 65536 != IMAGE_DOS_SIGNATURE) return false;
    const uint32_t pe = U32(img + 0x3c);
    if (pe > 2048 || U32(img + pe) != IMAGE_NT_SIGNATURE) return false;
    IMAGE_NT_HEADERS64 nt; memcpy(&nt, img + pe, sizeof(nt));
    if (nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;
    const size_t first = pe + 24 + nt.FileHeader.SizeOfOptionalHeader;
    for (int i = 0; i < nt.FileHeader.NumberOfSections && l->n < 32; ++i) {
        IMAGE_SECTION_HEADER s; if (first + (i + 1) * sizeof(s) > 4096) return false;
        memcpy(&s, img + first + i * sizeof(s), sizeof(s));
        if (!s.Misc.VirtualSize || s.VirtualAddress >= size || s.Misc.VirtualSize > size - s.VirtualAddress) continue;
        const Range r{ s.VirtualAddress, s.Misc.VirtualSize, (s.Characteristics & IMAGE_SCN_MEM_WRITE) != 0, (s.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0 };
        if (!Readable(img + r.at, r.size)) continue; // the start-up protection may have closed a section of its own
        l->sect[l->n++] = r;
        if (!memcmp(s.Name, ".text", 6)) l->text = r;
    }
    const auto& ex = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (ex.VirtualAddress && ex.VirtualAddress < size && ex.Size <= size - ex.VirtualAddress && Readable(img + ex.VirtualAddress, ex.Size)) { l->pdata = ex.VirtualAddress; l->pdataSize = ex.Size; }
    return l->text.size != 0;
}

const Range* SectionOf(const Layout& l, uint32_t rva, uint32_t bytes)
{
    for (int i = 0; i < l.n; ++i) if (rva >= l.sect[i].at && rva - l.sect[i].at <= l.sect[i].size && bytes <= l.sect[i].size - (rva - l.sect[i].at)) return &l.sect[i];
    return nullptr;
}

// Start of the function around rva, 0 when the exe lists none there. The list is sorted; a function can be in it in several pieces.
uint32_t FunctionAt(const uint8_t* img, const Layout& l, uint32_t rva)
{
    for (int hop = 0; hop < 8; ++hop) {
        size_t lo = 0, hi = l.pdataSize / 12;
        while (lo < hi) { const size_t mid = (lo + hi) / 2; if (U32(img + l.pdata + mid * 12) <= rva) lo = mid + 1; else hi = mid; }
        if (!lo) return 0;
        const uint8_t* e = img + l.pdata + (lo - 1) * 12; const uint32_t info = U32(e + 8);
        if (rva >= U32(e + 4)) return 0;
        if (!SectionOf(l, info, 4) || !(img[info] >> 3 & UNW_FLAG_CHAININFO)) return U32(e);
        const uint32_t first = info + 4 + (img[info + 2] + 1u) / 2 * 4; // a later piece: behind its unwind codes is the one before it
        if (!SectionOf(l, first, 12)) return 0;
        rva = U32(img + first);
    }
    return 0;
}

bool Parse(const char* s, Pattern* p)
{
    *p = {}; p->next = -1;
    auto hex = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; };
    while (*s) {
        if (*s == ' ') { ++s; continue; }
        if (p->n >= kMaxBytes) return false;
        if (s[0] == '?' && s[1] == '?') { ++p->n; s += 2; continue; }
        const int a = hex(s[0]), b = a < 0 ? -1 : hex(s[1]);
        if (b < 0) return false;
        p->b[p->n] = (uint8_t)(a * 16 + b); p->m[p->n++] = 0xFF; s += 2;
    }
    return p->n >= 8;
}

bool Prefix(uint8_t b) { return (b & 0xF0) == 0x40 || b == 0x66 || b == 0xF2 || b == 0xF3; }

// All fingerprints in one pass: each is looked for by the rarest pair of neighbouring bytes in it.
void Scan(const uint8_t* text, uint32_t size, uint32_t rva, Pattern* p, int count)
{
    auto freq = std::make_unique<uint32_t[]>(65536); auto first = std::make_unique<uint8_t[]>(65536); // first: number + 1 of a fingerprint with this pair
    for (uint32_t part = 0; part < 16; ++part) { // how often the pairs are: from 16 samples
        const uint32_t len = size / 16 < 131072 ? size / 16 : 131072, at = (uint32_t)((uint64_t)size * part / 16);
        for (uint32_t i = 0; i + 1 < len; ++i) ++freq[text[at + i] | text[at + i + 1] << 8];
    }
    for (int k = 0; k < count; ++k) {
        int best = -1; uint32_t rare = 0;
        for (int i = 0; i + 1 < p[k].n; ++i) if (p[k].m[i] && p[k].m[i + 1]) {
            const uint32_t f = freq[p[k].b[i] | p[k].b[i + 1] << 8];
            if (best < 0 || f < rare) { best = i; rare = f; }
        }
        if (best < 0) continue; // never matches
        p[k].anchor = best;
        const int pair = p[k].b[best] | p[k].b[best + 1] << 8;
        p[k].next = first[pair] - 1; first[pair] = (uint8_t)(k + 1);
    }
    const uint8_t *q = text, *const end = text + size - 1;
    for (; q < end; ++q) {
        uint16_t pair; memcpy(&pair, q, 2);
        for (int k = first[pair] - 1; k >= 0; k = p[k].next) {
            Pattern& f = p[k]; const uint8_t* s = q - f.anchor;
            if (s < text || (size_t)(text + size - s) < (size_t)f.n) continue;
            int i = 0; while (i < f.n && !((s[i] ^ f.b[i]) & f.m[i])) ++i;
            if (i < f.n) continue;
            // A prefix in front makes a longer instruction of the first one (mov r8d instead of mov eax): the same bytes, but they
            // tell something else. This cannot be the place then, but it counts: the bytes are not in the game only once any more.
            const bool other = s > text && Prefix(s[-1]) && !Prefix(f.b[0]) && f.b[0] != 0xC4 && f.b[0] != 0xC5 && f.b[0] != 0x62;
            if (!f.hits++ && !other) f.at = rva + (uint32_t)(s - text);
        }
    }
}

// The class tables of a class, by its name in the exe: name -> type descriptor -> object locators -> tables.
int ClassTables(const uint8_t* img, const Layout& l, uint64_t ptrBase, const char* name, uint32_t* out, int cap)
{
    const size_t len = strlen(name) + 1; int found = 0;
    for (int i = 0; i < l.n; ++i) {
        const Range& d = l.sect[i]; if (d.exec || !d.write || d.size < len) continue;
        const uint8_t *p = img + d.at, *const end = p + d.size - len;
        while (p <= end && (p = (const uint8_t*)memchr(p, name[0], end - p + 1)) != nullptr) {
            if (memcmp(p, name, len) != 0) { ++p; continue; }
            const uint32_t td = (uint32_t)(p - img) - 0x10; ++p;
            for (int j = 0; j < l.n; ++j) {
                const Range& r = l.sect[j]; if (r.exec || r.write || r.size < 32) continue;
                for (uint32_t c = (r.at + 3) & ~3u; c + 24 <= r.at + r.size; c += 4) {
                    if (U32(img + c + 0xC) != td || U32(img + c) != 1 || U32(img + c + 0x14) != c) continue;
                    const uint64_t ptr = ptrBase + c;
                    for (int k = 0; k < l.n; ++k) {
                        const Range& t = l.sect[k]; if (t.exec || t.write || t.size < 16) continue;
                        for (uint32_t v = (t.at + 7) & ~7u; v + 16 <= t.at + t.size; v += 8)
                            if (U64(img + v) == ptr && found < cap) out[found++] = v + 8;
                    }
                }
            }
        }
    }
    return found;
}

// Is this text in the exe's own data? That is where the names are that the compiler gave the classes.
bool HasText(const uint8_t* img, const Layout& l, const char* text)
{
    const size_t len = strlen(text);
    for (int i = 0; i < l.n; ++i) {
        const Range& d = l.sect[i]; if (d.exec || !d.write || d.size < len) continue;
        const uint8_t *p = img + d.at, *const end = p + d.size - len;
        while (p <= end && (p = (const uint8_t*)memchr(p, text[0], end - p + 1)) != nullptr) if (!memcmp(p++, text, len)) return true;
    }
    return false;
}

struct Votes { uint32_t value[32], func[32], here[32]; int n; bool full; }; // func: the function in the build the mod knows, here: in this one; full: more answers than fit

// 0 nothing said, 1 accepted, -1 only one function says it, -2 contradiction
int Judge(const Votes& v, uint32_t* out)
{
    if (!v.n) return 0;
    if (v.full) return -2; // not judged without having seen them all
    bool two = false;
    for (int i = 0; i < v.n; ++i) { if (v.value[i] != v.value[0]) return -2; for (int j = 0; j < i; ++j) two |= v.func[i] != v.func[j] && v.here[i] != v.here[j]; }
    if (!two) return -1;
    *out = v.value[0]; return 1;
}
} // namespace

unsigned GameFind(const uint8_t* img, size_t size, uint64_t ptrBase, uint32_t (&out)[kGamePlaces], char* note, size_t noteSize)
{
    if (noteSize) note[0] = 0;
    memset(out, 0, sizeof(out));
    Layout l;
    if (!ReadLayout(img, size, &l)) { snprintf(note, noteSize, "the game's code is not readable yet"); return 0; }

    static_assert(kPrintCount < 255, "one byte per fingerprint in Scan");
    auto pat = std::make_unique<Pattern[]>(kPrintCount); auto votes = std::make_unique<Votes[]>(kGamePlaces);
    for (int i = 0; i < kPrintCount; ++i) if (!Parse(kPrints[i].bytes, &pat[i])) { snprintf(note, noteSize, "fingerprint %s is damaged", kPrints[i].name); return 0; }
    Scan(img + l.text.at, l.text.size, l.text.at, pat.get(), kPrintCount);

    auto say = [&](int place, uint32_t value, uint32_t func, uint32_t here) { Votes& v = votes[place]; if (v.n < 32) { v.value[v.n] = value; v.here[v.n] = here; v.func[v.n++] = func; } else v.full = true; };
    for (int i = 0; i < kPrintCount; ++i) {
        if (pat[i].hits != 1 || !pat[i].at) continue;
        const uint8_t* s = img + pat[i].at; uint32_t here = FunctionAt(img, l, pat[i].at); if (!here) here = pat[i].at;
        for (const Give& g : kPrints[i].gives) {
            if (g.place == kNoGive) break;
            uint32_t v = 0;
            switch (g.kind) {
            case kRel32: v = pat[i].at + g.end + U32(s + g.at); break;
            case kRva32: case kNum32: v = U32(s + g.at); break;
            case kNum8: v = (uint32_t)(int32_t)(int8_t)s[g.at]; break;
            case kSite: v = here; break;
            }
            say(g.place, v + g.add, kPrints[i].func, here);
        }
    }
    // the TAA function: the class table is the second witness, and says where the pointer to it is. What the function takes is part of the
    // names of the small functions inside it: if that is something else now, the mod must not stand in for it
    if (votes[GP_taaFn].n >= 2 && HasText(img, l, kTaaTakes)) { // one alone could mean another function of that class
        uint32_t tables[8]; const int n = ClassTables(img, l, ptrBase, ".?AVTemporalAntiAliasingComponent@cy@@", tables, 8);
        for (int t = 0; t < n; ++t)
            for (uint32_t k = 0; k < 64 && SectionOf(l, tables[t] + k * 8, 8); ++k) {
                const uint64_t fn = U64(img + tables[t] + k * 8) - ptrBase;
                if (fn < l.text.at || fn - l.text.at >= l.text.size) break; // the table ends here
                if ((uint32_t)fn != votes[GP_taaFn].value[0]) continue;
                say(GP_taaFn, (uint32_t)fn, tables[t], tables[t]); say(GP_taaSlot, tables[t] + k * 8, 1, 1); say(GP_taaSlot, tables[t] + k * 8, 2, 2); // two slots: a contradiction, as it should be
            }
    }

    // What the values have to be like. A wrong one never gets further than this function.
    auto inData = [&](int p, uint32_t bytes, uint32_t align, bool write) { const Range* r = SectionOf(l, out[p], bytes); return r && !r->exec && (!write || r->write) && out[p] % align == 0; };
    auto holders = [&] { // 12 pointers to objects of the exe's own data, some of them empty
        int set = 0;
        for (uint32_t i = 0; i < 12; ++i) {
            const uint64_t v = U64(img + out[GP_camHolders] + i * 8), at = v - ptrBase; if (!v) continue;
            const Range* r = at < size ? SectionOf(l, (uint32_t)at, 8) : nullptr;
            if (!r || !r->write || r->exec || at % 8) return false;
            ++set;
        }
        return set >= 4;
    };
    auto good = [&](int p) {
        switch (p) {
        case GP_table: return inData(p, 6 * out[GP_entrySize], 4, true);
        case GP_entrySize: return out[p] >= 0x34 && out[p] <= 0x200 && out[p] % 4 == 0;
        case GP_entryInternalW: case GP_entryInternalH: case GP_entryOutputW: case GP_entryOutputH: return out[p] % 4 == 0 && out[p] < out[GP_entrySize]; // not "+ 4 <=": -4 would pass
        case GP_camHolders: return inData(p, 12 * 8, 8, false) && holders();
        case GP_flags: return inData(p, 8, 8, true);
        case GP_holderCam: return out[p] % 8 == 0 && out[p] < 0x1000;
        case GP_flags1024: return out[p] < 0x1000;
        case GP_camW: case GP_camH: case GP_camAspect: return out[p] % 4 == 0 && out[p] >= 8 && out[p] < 0x4000;
        case GP_camOwnSize: case GP_camDirty: return out[p] >= 8 && out[p] < 0x4000;
        case GP_taaFn: return FunctionAt(img, l, out[p]) == out[p];
        case GP_taaSlot: return inData(p, 8, 8, false);
        case GP_taaIndex: return out[p] >= 8 && out[p] < 0x270 && out[p] % 4 == 0; // the object's size in the build the mod knows
        default: return inData(p, 4, 4, true);
        }
    };
    int state[kGamePlaces];
    for (int p = 0; p < kGamePlaces; ++p) state[p] = Judge(votes[p], &out[p]);
    for (int p = 0; p < kGamePlaces; ++p) if (state[p] == 1 && !good(p)) state[p] = -3;
    // Values inside one of the game's objects may move together, but not drift apart or change places: then it is not the same object any more.
    static const int objects[][6] = { { GP_entryInternalW, GP_entryInternalH, GP_entryOutputW, GP_entryOutputH, -1 }, { GP_camW, GP_camH, GP_camAspect, GP_camOwnSize, GP_camDirty, -1 } };
    for (auto& o : objects) {
        bool same = true;
        for (int i = 0; o[i] >= 0; ++i) if (state[o[i]] == -3 || (state[o[0]] == 1 && state[o[i]] == 1 && out[o[i]] - out[o[0]] != kKnownPlaces[o[i]] - kKnownPlaces[o[0]])) same = false;
        for (int i = 0; o[i] >= 0; ++i) if (!same && state[o[i]] == 1) state[o[i]] = -3;
    }
    static const int addresses[] = { GP_renderW, GP_renderH, GP_internalW, GP_internalH, GP_outputW, GP_outputH, GP_table, GP_index, GP_camMode, GP_camHolders, GP_flags, GP_taaSlot, GP_resetRequest, GP_resetFlag };
    auto bytes = [&](int p) { return p == GP_table ? 6 * out[GP_entrySize] : p == GP_camHolders ? 12u * 8 : p == GP_flags || p == GP_taaSlot ? 8u : 4u; };
    int was[kGamePlaces]; memcpy(was, state, sizeof(was)); // compared with how it was before: of three at one place, all three go
    for (int a : addresses) for (int b : addresses) if (a != b && was[a] == 1 && was[b] == 1 && out[a] < out[b] + bytes(b) && out[b] < out[a] + bytes(a)) state[a] = state[b] = -2; // two different things at one place

    auto part = [&](unsigned bit, int from, int to) { for (int p = from; p <= to; ++p) if (state[p] != 1) return 0u; return bit; };
    unsigned got = part(kFoundSizes, GP_renderW, GP_index);
    if (got) got |= part(kFoundCamera, GP_camMode, GP_camDirty) | part(kFoundTaa, GP_taaSlot, GP_resetFlag);
    size_t w = 0;
    for (int p = 0; p < kGamePlaces; ++p) {
        if (state[p] == 1) continue;
        out[p] = 0;
        if (w == noteSize) continue;
        static const char* const why[] = { "implausible", "contradiction", "only one witness", "not found" };
        const int k = snprintf(note + w, noteSize - w, "%s%s (%s)", w ? ", " : "", GamePlaceName(p), why[state[p] + 3]);
        w = k < 0 || (size_t)k >= noteSize - w ? noteSize : w + (size_t)k; // no more room
    }
    return got;
}
