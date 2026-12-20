#pragma once
#include <cstddef>

// Signature check of the third-party DLLs the mod loads. The checks run on a background thread started with the
// game (hashing ~120 MB takes a few hundred ms), so the render thread never waits for them in practice.
enum VerifyFile { kVerDlss, kVerFfxLoader, kVerFfxUpscaler, kVerXess, kVerCount };

void Verify_StartAsync();                                   // idempotent; called when the mod starts
// Waits for that file's check if it is still running. True if it may be loaded; `why` gets a short reason either
// way. A checked file stays open without write sharing for the rest of the session, so it cannot be swapped after
// the check (the loader can still read it).
bool Verify_Wait(VerifyFile f, char* why, size_t whyLen);
