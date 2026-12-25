// gamefind.h - the places in the game's exe that the mod reads or writes, and how to find them again after a game update.
#pragma once
#include <cstddef>
#include <cstdint>

// X(name, value in Steam build 26700131). RVAs (relative to the exe's base) and a few sizes / offsets inside the game's own structures.
#define GAME_PLACES(X) \
    X(renderW, 0x6c70468) X(renderH, 0x6c7046c)         /* int32: size the 3D scene is drawn at, per frame */ \
    X(internalW, 0x6c70470) X(internalH, 0x6c70474)     /* int32: wanted internal size (written by the mod) */ \
    X(outputW, 0x6c70478) X(outputH, 0x6c7047c)         /* int32 */ \
    X(table, 0x6c705f0) X(entrySize, 0x4c)              /* display settings, 6 entries */ \
    X(entryInternalW, 0x24) X(entryInternalH, 0x28)     /* in an entry (written by the mod) */ \
    X(entryOutputW, 0x2c) X(entryOutputH, 0x30) \
    X(index, 0x712f5e0)                                 /* uint32: the active entry */ \
    X(camMode, 0x711a380) X(camHolders, 0x5575460)      /* active camera = [[camHolders + camMode * 8] + holderCam] */ \
    X(holderCam, 0x60) \
    X(flags, 0x712bef0) X(flags1024, 0x65)              /* [flags] + flags1024, bit 0: a fixed size of 1024 */ \
    X(camW, 0x998) X(camH, 0x99c) X(camAspect, 0x9d0)   /* in a camera (written by the mod) */ \
    X(camOwnSize, 0x9dc) X(camDirty, 0x9de) \
    X(taaSlot, 0x620e1a0) X(taaFn, 0x21addf0)           /* class table slot and per-frame function of the game's TAA */ \
    X(taaIndex, 0x24)                                   /* in that object: jitter index */ \
    X(resetRequest, 0x6ef8814) X(resetFlag, 0x6ef8818)  /* int32: 2 = drop the TAA history (written by the mod); 1 for that one frame */

enum GamePlace {
#define X(name, value) GP_##name,
    GAME_PLACES(X)
#undef X
    kGamePlaces
};
extern const uint32_t kKnownPlaces[kGamePlaces];  // build 26700131
const char* GamePlaceName(int place);

// What was found. Each part is complete or missing.
enum : unsigned { kFoundSizes = 1, kFoundCamera = 2, kFoundTaa = 4 };

// image: the exe as the loader maps it. ptrBase: the base address that pointers inside it are based on (at run time: the image itself).
// Only reads. A place counts when fingerprints from at least two different functions of the game agree and none says something else.
// That is still no proof: hook.cpp watches how the places behave before it writes to them.
// note gets one line about what is missing (empty when nothing is).
unsigned GameFind(const uint8_t* image, size_t size, uint64_t ptrBase, uint32_t (&out)[kGamePlaces], char* note, size_t noteSize);
