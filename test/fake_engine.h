// fake_engine.h - an "updated game" for fake_game.exe dlss jit (FAKE_ENGINE=...). It makes an exe image in memory that holds
// nothing but the fingerprints of src\gamefind_prints.h, all at new places and with all values moved, and a tiny engine that
// works with these values the way the game does. The mod's developer build searches this image like an updated game
// (RELINK_TEST_IMAGE=wait until it is ready). Nothing of the game is needed.
//   FAKE_ENGINE=1       everything is there
//   FAKE_ENGINE=liar    the values are found, but the scene is drawn at another size than they say: the mod must not write anything
//   FAKE_ENGINE=deaf    everything looks right at full size, but the game does not follow when it is asked for another size
//   FAKE_ENGINE=swapped the fingerprints agree on something wrong: the internal and the output size (the game's copies of them) are exchanged
//   FAKE_ENGINE=copy    the same: the render size is said to be at a place that always holds the full size
//   FAKE_ENGINE=apart   the same with the internal size: nothing may be written there, and it does not follow the table
//   FAKE_ENGINE=bit     the bit for the fixed size of 1024 is said to be one that is always set: the camera must not get that size
//   FAKE_ENGINE=badcam  the way to the camera leads nowhere: the mod works without that part
//   FAKE_ENGINE=noreq   the history reset is said to be at a place that holds something else: nothing may be written there
//   FAKE_ENGINE=aaoff   for its first 300 frames the game's anti-aliasing is off: the TAA function returns at once, the reset stays at 2 as at the start
//   FAKE_ENGINE=nopass  the game's upscale pass looks different: the upscaler would never run, and the picture would stay blurry
//   FAKE_ENGINE=blind   the TAA draw looks different: nothing can be proven
//   FAKE_ENGINE=special for its first 400 frames at another size the game draws at 1280x720, whatever it is asked for
//   FAKE_ENGINE=odd     the internal size is said to be at a place that never holds it: table and copies do not fit, nothing can be proven
//   FAKE_ENGINE=nocam   the fingerprints that lead to the camera are missing: the mod works without that part
//   FAKE_ENGINE=notaa   those of the TAA function are missing: the same
//   FAKE_ENGINE=nosize  those of the picture sizes are missing: the mod must leave the game alone
//   FAKE_ENGINE=noreq0  like noreq, but that place holds 0, as most of a game's memory does
//   FAKE_ENGINE=noflag  the flag of the history reset is said to be at a place that always holds 1: nobody may believe it
//   FAKE_ENGINE=notcam  the way to the camera leads to an object of the game that is no camera: nothing may be written there
//   FAKE_ENGINE=nocamsmall  like nocam, and the game has set the camera up at a smaller size than it draws at now: the jitter is too large
//   FAKE_ENGINE=owncam  the camera has a size of its own: it keeps it
//   FAKE_ENGINE=scene   some time after it follows the game puts its own size back into the table, as on every scene transition
//   FAKE_ENGINE=deafset like deaf, and meanwhile the player changes the game's own setting: that has to be there again afterwards
//   FAKE_ENGINE=deafsame  like deaf, and meanwhile the player picks just the resolution the mod has asked for
//   FAKE_ENGINE=half    at first only a part of the code is ready (no fingerprints that lead to the camera)
//   FAKE_ENGINE=wander  the render size is said to be at a place that only holds it at first, later something else
//   FAKE_ENGINE=closed  some time after the first other size nobody can read the settings table any more
//   FAKE_ENGINE=format  the game's upscale pass writes into a picture of another kind, in which no upscaler can work
//   FAKE_ENGINE=nojit   like notaa, and the camera data have changed too: nobody knows the jitter
//   FAKE_ENGINE=camdata  only the camera data have changed: the TAA function still tells its index, but nobody can tell whether that one is right
//   FAKE_ENGINE=stops   the same, and after 400 pictures the TAA's colour input is of another kind, which no upscaler can use
//   FAKE_ENGINE=latecam  the camera data only come after 1000 pictures, as while a slow PC loads
//   FAKE_ENGINE=nowidth  like minimised, but only the width is 0: no game does that, so the table is not the real one
//   FAKE_ENGINE=minimised  soon after the first other size the output size is 0x0 for a while and nothing is drawn
//   FAKE_ENGINE=late    the code only becomes readable after 3 seconds (start-up protection)
//   FAKE_OWN=1440x810   with any of these: the player has chosen that render size in the game itself, which scales it up with a pass of its own
// For find_test.exe lies (only the finder, each of these has to be refused): exchanged, minus, three, inside, args, onetaa, shifted
#pragma once
#include "../src/gamefind.cpp"
#include <cmath>
#include <vector>

struct FakeEngine {
    static constexpr uint32_t kSize = 0x5000000, kText = 0x1000, kTextSize = 0x1000000, kRdata = 0x1800000, kRdataSize = 0x400000, kData = 0x2000000, kDataSize = 0x2000000, kPdata = 0x1D00000;
    uint8_t* img = nullptr; uint32_t at[kGamePlaces] = {}, says[kGamePlaces] = {}; std::string kind; // says: what the fingerprints tell
    uint8_t cam[0x5000] = {}, flags[0x1000] = {}, self[0x1000] = {};
    uint32_t foreign = 0; int32_t foreignWas = 0; bool foreignHit = false; int cam1024 = 0; // foreign: a value of the game that the mod is led to
    int outW = 0, outH = 0, frame = 0, special = 0, camWrong = 0, camWrongMax = 0, resets = 0, sizes = 0, lastW = 0, pictures = 0, bad = 0; bool wrote = false;
    uint32_t rnd = 2463534242u;
    int ownW = 0, ownH = 0, since = 0, copies[6] = {}; bool closed = false, cut = false, away = false; // ownW, ownH: the size the game itself last put into its table; since: frames since the mod's first other size
    struct Built { int w, h; float aspect; } built = {};    // the projection: made from the camera's values when its dirty mark is set, as in the real game
    std::vector<uint8_t> dataWas, camWas; uint8_t thing[0x5000] = {}; // what the memory was like at the start
    struct Later { uint32_t at; std::vector<uint8_t> bytes; }; std::vector<Later> later; // "half": what is still to be decrypted
    static uint32_t Page(uint32_t a) { return a & ~0xFFFu; }
    uint32_t Next() { rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5; return rnd; }
    int32_t& I(int p) { return *(int32_t*)(img + at[p]); }
    int32_t& E(int field) { return *(int32_t*)(img + at[GP_table] + (uint32_t)I(GP_index) * at[GP_entrySize] + at[field]); }

    static uint64_t TaaFrame(void* self, void* b, void* c, void* d); // the game's per-frame TAA function, in short
    void Decrypt() { memcpy(img + 0x6ceabf, "\x87\x0D\xAB\x19\x5A\x06", 6); memcpy(img + 0x6b6660, "\x8B\x0D\x0A\x9E\x5B\x06", 6); } // the two spots by which the mod knows its build

    bool Start(const char* what, int w, int h)
    {
        kind = what; outW = ownW = w; outH = ownH = h; char own[24]; if (GetEnvironmentVariableA("FAKE_OWN", own, sizeof(own))) sscanf_s(own, "%dx%d", &ownW, &ownH);
        built = { ownW, ownH, (float)ownW / (float)ownH };
        const bool known = kind.compare(0, 5, "known") == 0; const uint32_t size = known ? 0x832a000 : kSize; // known: the build the mod was made for, nothing has moved
        img = (uint8_t*)VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!img) return false;
        memcpy(at, kKnownPlaces, sizeof(at));
        uint32_t d = kData + 0x1000;
        if (!known) { // new places for everything: other addresses, and the values inside the game's structures have moved too
        for (int p : { GP_entrySize, GP_entryInternalW, GP_entryInternalH, GP_entryOutputW, GP_entryOutputH, GP_taaIndex }) at[p] += 4;
        for (int p : { GP_holderCam, GP_camW, GP_camH, GP_camAspect, GP_camOwnSize, GP_camDirty }) at[p] += 8;
        at[GP_flags1024] += 1;
        for (int p : { GP_flags, GP_outputH, GP_index, GP_renderH, GP_internalW, GP_resetFlag, GP_table, GP_renderW, GP_camMode, GP_outputW, GP_resetRequest, GP_internalH }) { at[p] = d; d += 0x1000 + (Next() % 64) * 8; }
        at[GP_camHolders] = kRdata + 0x3000; at[GP_taaFn] = kText + 0x400000;
        if (kind == "closed") at[GP_table] = kData + 0x800000; // pages of its own
        }
        for (uint32_t i = 0; i < kTextSize; i += 4) { const uint32_t v = Next(); memcpy(img + kText + i, &v, 4); }

        IMAGE_DOS_HEADER dos{}; dos.e_magic = IMAGE_DOS_SIGNATURE; dos.e_lfanew = 0x80; memcpy(img, &dos, sizeof(dos));
        IMAGE_NT_HEADERS64 nt{}; nt.Signature = IMAGE_NT_SIGNATURE; nt.FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64; nt.FileHeader.NumberOfSections = 3; nt.FileHeader.TimeDateStamp = known ? 0x6af45430 : 0x12345678;
        nt.FileHeader.SizeOfOptionalHeader = sizeof(nt.OptionalHeader); nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC; nt.OptionalHeader.SizeOfImage = size; nt.OptionalHeader.ImageBase = (uint64_t)img;
        nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION] = { kPdata, 12 * 3 };
        memcpy(img + 0x80, &nt, sizeof(nt));
        IMAGE_SECTION_HEADER s[3] = {};
        memcpy(s[0].Name, ".text", 5); s[0].VirtualAddress = kText; s[0].Misc.VirtualSize = kTextSize; s[0].Characteristics = IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ;
        memcpy(s[1].Name, ".rdata", 6); s[1].VirtualAddress = kRdata; s[1].Misc.VirtualSize = kRdataSize; s[1].Characteristics = IMAGE_SCN_MEM_READ;
        memcpy(s[2].Name, ".data", 5); s[2].VirtualAddress = kData; s[2].Misc.VirtualSize = kDataSize; s[2].Characteristics = IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE;
        memcpy(img + 0x80 + 24 + sizeof(nt.OptionalHeader), s, sizeof(s));

        // the class of the TAA: name, locator, table with the per-frame function in slot 5
        const char name[] = ".?AVTemporalAntiAliasingComponent@cy@@"; const uint32_t td = kData + 0x800, col = kRdata + 0x1000, table = kRdata + 0x2008;
        memcpy(img + td + 0x10, name, sizeof(name));
        const std::string takes = std::string(".?AV<lambda_0>@?0?\?") + kTaaTakes; memcpy(img + kData + 0x900, takes.c_str(), takes.size() + 1);
        if (kind == "args") img[kData + 0x900 + takes.size() - 3] = 'M'; // it takes a float as well
        const uint32_t loc[6] = { 1, 0, 0, td, kRdata + 0x1100, col }; memcpy(img + col, loc, sizeof(loc));
        const uint64_t toLoc = (uint64_t)img + col; memcpy(img + table - 8, &toLoc, 8);
        for (uint32_t k = 0; k < 9; ++k) { const uint64_t fn = (uint64_t)img + (k == 5 ? at[GP_taaFn] : kText + 0x300000 + k * 0x100); memcpy(img + table + k * 8, &fn, 8); }
        if (!known) at[GP_taaSlot] = table + 5 * 8;
        const uint64_t frameFn = (uint64_t)img + at[GP_taaFn]; memcpy(img + at[GP_taaSlot], &frameFn, 8);
        if (kind != "known_late") Decrypt();
        const uint32_t fns[9] = { kText + 0x300000, kText + 0x300080, 0, at[GP_taaFn], at[GP_taaFn] + 0x800, 0, at[GP_taaFn] + 0x1000, at[GP_taaFn] + 0x1100, 0 }; memcpy(img + kPdata, fns, sizeof(fns));

        // the fingerprints
        memcpy(says, at, sizeof(says));
        if (kind == "swapped") { std::swap(says[GP_internalW], says[GP_outputW]); std::swap(says[GP_internalH], says[GP_outputH]); }
        if (kind == "copy" || kind == "apart") { const int p = kind == "copy" ? GP_renderW : GP_internalW; foreign = says[p] = d + 0x100; says[p + 1] = d + 0x104; *(int32_t*)(img + d + 0x100) = outW; *(int32_t*)(img + d + 0x104) = outH; }
        if (kind == "noreq" || kind == "noreq0") { foreign = says[GP_resetRequest] = d + 0x100; *(int32_t*)(img + d + 0x100) = kind == "noreq"; }
        if (kind == "noflag") { foreign = says[GP_resetFlag] = d + 0x100; *(int32_t*)(img + d + 0x100) = 1; }
        if (kind == "bounds") { says[GP_index] = kText + 0x200000; says[GP_camMode] = kSize + 0x1000; says[GP_resetRequest] = kRdata + 0x100000; says[GP_renderH] += 2; says[GP_camHolders] = kRdata + 0x200000; says[GP_holderCam] += 4; }
        if (kind == "notcam") says[GP_holderCam] += 8;
        if (kind == "wander") { says[GP_renderW] = d + 0x100; says[GP_renderH] = d + 0x104; *(int32_t*)(img + d + 0x100) = outW; *(int32_t*)(img + d + 0x104) = outH; }
        if (foreign) foreignWas = *(int32_t*)(img + foreign);
        if (kind == "exchanged") { std::swap(says[GP_entryInternalW], says[GP_entryOutputW]); std::swap(says[GP_entryInternalH], says[GP_entryOutputH]); }
        if (kind == "minus") for (int k = 0; k < 4; ++k) says[GP_entryInternalW + k] = (uint32_t)(k * 4 - 4);
        if (kind == "three") says[GP_index] = says[GP_camMode] = says[GP_resetFlag] = says[GP_outputW];
        if (kind == "inside") { says[GP_internalW] = at[GP_table] + 8; says[GP_internalH] = at[GP_table] + 12; }
        if (kind == "shifted") { says[GP_camW] += 0x18; says[GP_camH] += 0x18; }
        if (kind == "onetaa") says[GP_taaFn] = kText + 0x300000 + 3 * 0x100; // another function of the same class
        if (kind == "odd") { says[GP_internalW] = d + 0x200; says[GP_internalH] = d + 0x204; }
        uint32_t pos = kText + 0x10000; int nSite = 0;
        for (const Print& f : kPrints) {
            bool camera = false, size = false, taa = false, site = false; uint32_t to = pos;
            for (const Give& g : f.gives) {
                if (g.place == kNoGive) break;
                camera |= g.place == GP_camHolders; size |= g.place <= GP_index; taa |= g.place >= GP_taaSlot;
                if (g.kind == kSite) { site = true; to = says[g.place] - g.at - g.add; if (kind == "onetaa" && nSite++) to = 0; } // only the first one is left
            }
            if (!to) continue;
            if (((kind == "nocam" || kind == "nocamsmall") && camera) || (kind == "nosize" && size) || ((kind == "notaa" || kind == "nojit") && taa)) continue;
            Pattern p; if (!Parse(f.bytes, &p)) return false;
            for (int i = 0; i < p.n; ++i) if (p.m[i]) img[to + i] = p.b[i];
            for (const Give& g : f.gives) {
                if (g.place == kNoGive) break;
                const uint32_t v = says[g.place] - g.add;
                if (g.kind == kRel32) { const uint32_t r = v - (to + g.end); memcpy(img + to + g.at, &r, 4); }
                else if (g.kind == kRva32 || g.kind == kNum32) memcpy(img + to + g.at, &v, 4);
                else if (g.kind == kNum8) img[to + g.at] = (uint8_t)v;
            }
            if (kind == "twice" && !site) { // in front of every fingerprint for the internal size the same code once more, working with another value: then it is in the game twice
                bool internal = false; for (const Give& g : f.gives) { if (g.place == kNoGive) break; internal |= g.place == GP_internalW || g.place == GP_internalH; }
                const uint32_t copy = to - 0xC000; if (internal) memcpy(img + copy, img + to, p.n);
                if (internal) for (const Give& g : f.gives) { if (g.place == kNoGive) break; if (g.kind != kRel32) continue;
                    const uint32_t r = says[g.place] - g.add + (g.place == GP_internalW || g.place == GP_internalH ? 0x40 : 0) - (copy + g.end); memcpy(img + copy + g.at, &r, 4); }
            }
            if (kind == "half" && camera) { later.push_back({ to, std::vector<uint8_t>(img + to, img + to + p.n) }); for (int i = 0; i < p.n; ++i) img[to + i] = (uint8_t)Next(); }
            if (!site) pos += 0x200;
        }
        const uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 }; const uint64_t fn = (uint64_t)&TaaFrame; // the function itself: goes to TaaFrame
        memcpy(img + at[GP_taaFn], jmp, 6); memcpy(img + at[GP_taaFn] + 6, &fn, 8);

        // the engine's own data: native size, one camera
        I(GP_index) = 2;
        for (int i = 0; i < 6; ++i) { I(GP_index) = i; E(GP_entryInternalW) = E(GP_entryOutputW) = i == 2 ? outW : 640; E(GP_entryInternalH) = E(GP_entryOutputH) = i == 2 ? outH : 360; }
        I(GP_index) = 2; I(GP_camMode) = 3; E(GP_entryInternalW) = ownW; E(GP_entryInternalH) = ownH; Copy(); // the start-up code copies the sizes once as well
        for (int i = 0; i < 12; ++i) if (i % 5 != 1) *(uint8_t**)(img + at[GP_camHolders] + i * 8) = img + kData + 0x1000000 + i * 0x400; // 1, 6 and 11 are empty
        *(uint8_t**)(img + kData + 0x1000000 + 3 * 0x400 + at[GP_holderCam]) = kind == "badcam" ? (uint8_t*)0x10 : cam; *(uint8_t**)(img + at[GP_flags]) = flags;
        if (kind == "bit") flags[at[GP_flags1024]] = 1;
        if (kind == "aaoff") { I(GP_resetRequest) = I(GP_resetFlag) = 2; cut = true; }
        if (kind == "notcam") *(uint8_t**)(img + kData + 0x1000000 + 3 * 0x400 + says[GP_holderCam]) = thing;
        *(int32_t*)(cam + at[GP_camW]) = ownW; *(int32_t*)(cam + at[GP_camH]) = ownH; *(float*)(cam + at[GP_camAspect]) = (float)ownW / (float)ownH;
        if (kind == "owncam") { *(int32_t*)(cam + at[GP_camW]) = *(int32_t*)(cam + at[GP_camH]) = 512; *(float*)(cam + at[GP_camAspect]) = 1; cam[at[GP_camOwnSize]] = 1; }
        if (kind == "nocamsmall") { *(int32_t*)(cam + at[GP_camW]) = built.w = outW / 3; *(int32_t*)(cam + at[GP_camH]) = built.h = outH / 3; }
        if (!known) dataWas.assign(img + kData, img + kData + kDataSize);
        camWas.assign(cam, cam + sizeof(cam));
        // the protection the loader gives these parts: a write that forgets about it ends the program, as in the game
        DWORD old; if (kind == "late") VirtualProtect(img + kText, kTextSize, PAGE_NOACCESS, &old);
        else if (!known && kind != "half") VirtualProtect(img + kText, kTextSize, PAGE_EXECUTE_READ, &old);
        VirtualProtect(img + Page(at[GP_taaSlot]), 0x1000, PAGE_READONLY, &old);
        char a[24]; snprintf(a, sizeof(a), "%llx", (unsigned long long)img); SetEnvironmentVariableA("RELINK_TEST_IMAGE", a);
        printf("engine '%s' ready\n", what); return true;
    }

    void Copy() { I(GP_internalW) = E(GP_entryInternalW); I(GP_internalH) = E(GP_entryInternalH); I(GP_outputW) = E(GP_entryOutputW); I(GP_outputH) = E(GP_entryOutputH); }
    // One frame: the settings go into the globals, the scene gets that size, the TAA function runs. Gives the size to draw at.
    void Frame(float* w, float* h)
    {
        if (kind == "known_late" && frame == 180) Decrypt();
        if (kind == "late" && frame == 180) { DWORD old; VirtualProtect(img + kText, kTextSize, PAGE_EXECUTE_READ, &old); }
        if (kind == "half" && frame == 60) for (const Later& l : later) memcpy(img + l.at, l.bytes.data(), l.bytes.size());
        const int copy[6] = { GP_internalW, GP_internalH, GP_outputW, GP_outputH, GP_renderW, GP_renderH }; // in an updated game the mod only writes to the table; after Copy() it would be too late to see
        if (frame && kind.compare(0, 5, "known")) for (int k = 0; k < 6; ++k) if (I(copy[k]) != copies[k]) { static int n = 0; if (!n++) printf("engine frame %d: the game's own copy of a size was CHANGED\n", frame); }
        if (wrote) ++since;
        if (frame % 150 == 149) { I(GP_resetRequest) = 2; cut = true; } // a camera cut: the game drops its history itself
        if (((kind == "scene" || kind == "known_scene") && since == 200) || ((kind == "deafset" || kind == "deafsame") && since == 100)) { // the game writes into its table itself
            if (kind == "deafset") { ownW = 1600; ownH = 900; }
            if (kind == "deafsame") { E(GP_entryOutputW) = outW = ownW = E(GP_entryInternalW); E(GP_entryOutputH) = outH = ownH = E(GP_entryInternalH); }
            E(GP_entryInternalW) = ownW; E(GP_entryInternalH) = ownH; printf("engine frame %d: the game puts %dx%d into its table\n", frame, ownW, ownH);
        }
        if (kind == "wander" && since == 30) *(int32_t*)(img + says[GP_renderW]) = *(int32_t*)(img + says[GP_renderH]) = 1024;
        if (kind == "closed" && since == 100) { closed = true; DWORD old; VirtualProtect(img + at[GP_table], 0x2000, PAGE_NOACCESS, &old); printf("engine frame %d: the table cannot be read any more\n", frame); }
        if ((kind == "minimised" || kind == "nowidth") && (since == 10 || since == 160)) { away = since == 10; E(GP_entryOutputW) = away ? 0 : outW; if (kind == "minimised") E(GP_entryOutputH) = away ? 0 : outH; printf("engine frame %d: %s\n", frame, away ? "minimised" : "back again"); }
        if (!closed) Copy(); else { I(GP_internalW) = outW; I(GP_internalH) = outH; }
        I(GP_renderW) = I(GP_internalW); I(GP_renderH) = I(GP_internalH);
        if (kind == "special" && I(GP_internalW) != outW && special < 700) { ++special; I(GP_renderW) = 1280; I(GP_renderH) = 720; }
        *w = (float)I(GP_renderW); *h = (float)I(GP_renderH);
        if (I(GP_internalW) != ownW || I(GP_outputW) != outW) wrote = true;
        if (I(GP_renderW) != lastW) { lastW = I(GP_renderW); ++sizes; printf("engine frame %d: draws at %dx%d\n", frame, I(GP_renderW), I(GP_renderH)); }
        if (kind == "liar") { *w = outW * 0.75f; *h = outH * 0.75f; }
        if (kind.compare(0, 4, "deaf") == 0) { *w = (float)outW; *h = (float)outH; }
        if ((kind != "late" && kind != "known_late") || frame > 180) {
            const uint64_t r = ((uint64_t(*)(void*, void*, void*, void*)) * (void**)(img + at[GP_taaSlot]))(self, (void*)2, (void*)3, (void*)4);
            if (r != 0x123456789Aull) { static int n = 0; if (!n++) printf("engine frame %d: the per-frame function's arguments or its result got LOST\n", frame); }
        }
        if (uint8_t& dirty = cam[at[GP_camDirty]]) { built = { *(int32_t*)(cam + at[GP_camW]), *(int32_t*)(cam + at[GP_camH]), *(float*)(cam + at[GP_camAspect]) }; dirty = 0; }
        const bool ok = built.w == I(GP_renderW) && built.h == I(GP_renderH) && fabsf(built.aspect * (float)built.h / (float)built.w - 1) < 0.01f; // the mod keeps the camera at the drawn size
        camWrong = ok ? 0 : camWrong + 1; if (camWrong > camWrongMax) camWrongMax = camWrong;
        if (*(int32_t*)(cam + at[GP_camW]) == 1024 && !cam1024++) printf("engine frame %d: the camera got the size 1024\n", frame);
        if (foreign && *(int32_t*)(img + foreign) != foreignWas && !foreignHit) { foreignHit = true; printf("engine frame %d: a value that is none of the mod's was CHANGED\n", frame); }
        for (int k = 0; k < 6; ++k) copies[k] = I(copy[k]);
        ++frame;
    }
    void Camera(UINT* w, UINT* h) { *w = (UINT)built.w; *h = (UINT)built.h; }
    // The scene's lines: every part of the picture has bright and dark places.
    void Picture(const uint8_t* px, uint32_t pitch)
    {
        ++pictures; bool ok = true;
        for (int part = 0; part < 9 && ok; ++part) {
            int lo = 255, hi = 0; const int x0 = outW * (part % 3) / 3, y0 = outH * (part / 3) / 3;
            for (int y = 0; y < 60; ++y) for (int x = 0; x < 60; ++x) { const int g = px[(size_t)(y0 + 40 + y) * pitch + (x0 + 40 + x) * 4 + 1]; lo = g < lo ? g : lo; hi = g > hi ? g : hi; }
            ok = hi - lo > 40;
        }
        if (!ok) { ++bad; printf("engine frame %d: the picture is EMPTY (%dx%d drawn)\n", frame, I(GP_renderW), I(GP_renderH)); }
    }
    void Watch() // at the end: has anything changed that is neither the game's doing nor the mod's business?
    {
        int n = 0; uint32_t first = 0; auto hit = [&](uint32_t a) { if (!n++) first = a; };
        if (!dataWas.empty()) {
            const uint32_t entry = at[GP_table] + (uint32_t)I(GP_index) * at[GP_entrySize];
            std::vector<uint32_t> may = { entry + at[GP_entryInternalW], entry + at[GP_entryInternalH] };
            if (kind == "deafsame") { may.push_back(entry + at[GP_entryOutputW]); may.push_back(entry + at[GP_entryOutputH]); }
            for (int p : { GP_renderW, GP_renderH, GP_internalW, GP_internalH, GP_outputW, GP_outputH, GP_resetRequest, GP_resetFlag }) may.push_back(at[p]);
            if (kind == "wander") { may.push_back(says[GP_renderW]); may.push_back(says[GP_renderH]); }
            for (uint32_t a = 0; a < kDataSize; a += 0x1000) if (memcmp(&dataWas[a], img + kData + a, 0x1000)) for (uint32_t b = a; b < a + 0x1000; b += 4) {
                bool ok = false; for (uint32_t m : may) ok |= m == kData + b;
                if (!ok && memcmp(&dataWas[b], img + kData + b, 4)) hit(kData + b);
            }
        }
        const uint32_t w = at[GP_camW], h = at[GP_camH], r = at[GP_camAspect], dirty = at[GP_camDirty]; const bool own = kind == "owncam";
        for (uint32_t i = 0; i < sizeof(cam); ++i) if (cam[i] != camWas[i] && i != dirty && (own || !((i >= w && i < w + 4) || (i >= h && i < h + 4) || (i >= r && i < r + 4)))) hit(i);
        for (uint32_t i = 0; i < sizeof(thing); ++i) if (thing[i]) hit(i);
        for (uint32_t i = 0; i < sizeof(self); ++i) if (self[i] && i != at[GP_taaIndex]) hit(i);
        for (uint32_t i = 0; i < sizeof(flags); ++i) if (flags[i] && !(kind == "bit" && i == at[GP_flags1024])) hit(i);
        if (n) printf("engine: %d values that are none of the mod's were CHANGED, the first at %#x\n", n, first);
    }
    void Report()
    {
        if (closed) { DWORD old; VirtualProtect(img + at[GP_table], 0x2000, PAGE_READWRITE, &old); Copy(); }
        Watch();
        if (camWrong) printf("engine: at the end the camera has a WRONG size: %dx%d, drawn at %dx%d\n", built.w, built.h, I(GP_renderW), I(GP_renderH));
        printf("engine: %d frames, %d sizes, the mod %s, camera at the wrong size for at most %d frames in a row, %d history resets, %d pictures checked, %d empty\n", frame, sizes, wrote ? I(GP_internalW) == ownW && E(GP_entryInternalW) == ownW && E(GP_entryInternalH) == ownH && I(GP_outputW) == outW && E(GP_entryOutputW) == outW && E(GP_entryOutputH) == outH ? "changed the size and put it back" : "changed the size" : "changed nothing", camWrongMax, resets, pictures, bad); // the resets that the game has not asked for itself
    }
};
static FakeEngine g_engine;
uint64_t FakeEngine::TaaFrame(void* self, void* b, void* c, void* d)
{
    FakeEngine& e = g_engine; const uint64_t fine = b == (void*)2 && c == (void*)3 && d == (void*)4 ? 0x123456789Aull : 1; if (e.kind == "aaoff" && e.frame < 300) return fine;
    *((uint8_t*)self + e.at[GP_taaIndex]) = (uint8_t)(e.frame & 63); e.cam[e.at[GP_camDirty]] = 1; // the real one sets the mark every frame too
    int left = e.I(GP_resetRequest); if (left > 0) e.I(GP_resetRequest) = --left; else left = 0; // as the game does it: 2 gives one frame with the flag
    e.I(GP_resetFlag) = left; if (left && !e.cut) ++e.resets; if (left) e.cut = false;
    return fine;
}
