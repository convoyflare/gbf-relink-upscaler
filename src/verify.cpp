// Signature check for the third-party DLLs the mod loads (nvngx_dlss.dll, amd_fidelityfx_*_dx12.dll, libxess.dll, libxess_fg.dll, libxell.dll,
// nvngx_dlssg.dll): each must carry a valid Authenticode signature whose signer organisation is the expected vendor.
// Offline only: no revocation fetch, nothing goes over the network. Each file is kept open without write sharing from its check to the end of
// the session, so it cannot be replaced between the check and the load. Under Wine the Windows root certificates are
// not available, so the check is skipped there (and logged).
#include <windows.h>
#include <softpub.h>
#include <wintrust.h>
#include <wincrypt.h>
#include <cstdio>
#include "verify.h"
#include "overlay.h"
#include "framegen.h"

#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

namespace {
struct Entry {
    const wchar_t* file; const wchar_t* org;
    HANDLE h = INVALID_HANDLE_VALUE; // held for the session
    bool ok = false, tried = false; char why[160] = "not checked";
};
Entry g_ent[kVerCount] = {
    { L"nvngx_dlss.dll", L"NVIDIA Corporation" },
    { L"amd_fidelityfx_loader_dx12.dll", L"Advanced Micro Devices" },
    { L"amd_fidelityfx_upscaler_dx12.dll", L"Advanced Micro Devices" },
    { L"libxess.dll", L"Intel Corporation" },
    { L"libxess_fg.dll", L"Intel Corporation" },
    { L"libxell.dll", L"Intel Corporation" },
    { L"nvngx_dlssg.dll", L"NVIDIA Corporation" },
    { L"amd_fidelityfx_framegeneration_dx12.dll", L"Advanced Micro Devices" },
};
HANDLE g_done = nullptr;              // manual-reset event: all checks finished
volatile LONG g_started = 0;

void Check(Entry& e)
{
    e.tried = true;
    if (Verify_Missing((VerifyFile)(&e - g_ent))) { strcpy_s(e.why, "not found next to the mod"); return; }
    wchar_t path[MAX_PATH]; swprintf_s(path, L"%s\\%s", g_dir, e.file);
    e.h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (e.h == INVALID_HANDLE_VALUE) { _snprintf_s(e.why, _TRUNCATE, "could not be opened (error %lu)", GetLastError()); return; }
    if (Hook_WineVersion()) { e.ok = true; _snprintf_s(e.why, _TRUNCATE, "present (signature check skipped under Wine)"); return; }

    WINTRUST_FILE_INFO fi{}; fi.cbStruct = sizeof(fi); fi.pcwszFilePath = path; fi.hFile = e.h;
    WINTRUST_DATA wd{}; wd.cbStruct = sizeof(wd);
    wd.dwUIChoice = WTD_UI_NONE; wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_FILE; wd.pFile = &fi;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE; // never goes online
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    const ULONGLONG t0 = GetTickCount64();
    const LONG st = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);
    if (st != ERROR_SUCCESS) _snprintf_s(e.why, _TRUNCATE, "has no valid signature (0x%08lX)", (unsigned long)st);
    else if (CRYPT_PROVIDER_DATA* pd = WTHelperProvDataFromStateData(wd.hWVTStateData)) {
        CRYPT_PROVIDER_SGNR* sg = WTHelperGetProvSignerFromChain(pd, 0, FALSE, 0);
        PCCERT_CONTEXT cert = sg && sg->csCertChain ? sg->pasCertChain[0].pCert : nullptr;
        wchar_t name[256] = L"";
        if (cert) CertGetNameStringW(cert, CERT_NAME_ATTR_TYPE, 0, (void*)szOID_ORGANIZATION_NAME, name, 256);
        e.ok = _wcsicmp(name, e.org) == 0;
        if (e.ok) _snprintf_s(e.why, _TRUNCATE, "signed by %ls (checked in %llu ms)", name, GetTickCount64() - t0);
        else _snprintf_s(e.why, _TRUNCATE, "is signed by '%ls', expected '%ls'", name, e.org);
    } else _snprintf_s(e.why, _TRUNCATE, "signature data unavailable");
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);
}

DWORD WINAPI CheckAll(LPVOID)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // the game is loading meanwhile
    for (auto& e : g_ent) {
        const int at = (int)(&e - g_ent);
        if (at < kVerXefg || FrameGen_Kind() == (at == kVerDlssg ? kFgDlss : at == kVerFsrFg ? kFgFsr : kFgXe)) Check(e); // frame generation's: only the ones in use, see Verify_Wait
    }
    SetEvent(g_done);
    return 0;
}
} // namespace

void Verify_StartAsync()
{
    if (InterlockedCompareExchange(&g_started, 1, 0) != 0) return;
    g_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE t = CreateThread(nullptr, 0, CheckAll, nullptr, 0, nullptr);
    if (t) CloseHandle(t); else CheckAll(nullptr);
}

bool Verify_Missing(VerifyFile f)
{
    struct Look {
        bool gone[kVerCount];
        Look() {
            for (int i = 0; i < kVerCount; ++i) {
                wchar_t path[MAX_PATH]; swprintf_s(path, L"%s\\%s", g_dir, g_ent[i].file);
                gone[i] = GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES && GetLastError() == ERROR_FILE_NOT_FOUND;
            }
        }
    };
    static const Look look;
    return look.gone[f];
}

bool Verify_Wait(VerifyFile f, char* why, size_t whyLen)
{
    Verify_StartAsync();
    if (g_done) WaitForSingleObject(g_done, INFINITE);
    Entry& e = g_ent[f];
    if (!e.tried) Check(e);           // frame generation, switched on while the game runs
    _snprintf_s(why, whyLen, _TRUNCATE, "%ls %s", e.file, e.why);
    return e.ok;
}
