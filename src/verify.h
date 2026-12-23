#pragma once
#include <cstddef>

// Signature check of the third-party DLLs the mod loads. The checks run on a background thread started with the
// game (hashing ~120 MB takes a few hundred ms), so the render thread never waits for them in practice.
enum VerifyFile { kVerDlss, kVerFfxLoader, kVerFfxUpscaler, kVerXess,
                  kVerXefg, kVerXell, kVerDlssg, kVerFsrFg, // frame generation (framegen.cpp): an extra download, checked only when it is on
                  kVerCount };

void Verify_StartAsync();                                   // idempotent; called when the mod starts
// Waits for that file's check if it is still running. True if it may be loaded; `why` gets a short reason either
// way. A checked file stays open without write sharing for the rest of the session, so it cannot be swapped after
// the check (the loader can still read it).
bool Verify_Wait(VerifyFile f, char* why, size_t whyLen);
// True if the file is not there at all (not damaged, not wrongly signed, not locked). Looked up once per session and
// answered at once, without waiting for the checks.
bool Verify_Missing(VerifyFile f);
