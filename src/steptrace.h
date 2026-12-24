// Developer build only: what happens in the frames around a render-size change (textures created and destroyed, time in
// Present, ExecuteCommandList, Map and the create calls). Compiles to nothing in the release build.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_3.h>

enum StepBucket { kStPresent, kStExec, kStUpscaler, kStMap, kStFinish, kStCreateTex, kStCreateView, kStCreateBuf, kStCreateShader, kStBuckets };
struct StepFrame { float ms, sum[kStBuckets], mx[kStBuckets]; int cnt[kStBuckets]; };
#ifdef RELINK_DEV
void StepTrace_Last(StepFrame* f);           // the figures of the frame StepTrace_Frame() just closed
void StepTrace_HookDevice(ID3D11Device* dev);
void StepTrace_Mark(const char* what);         // a size change: log the frames that follow
void StepTrace_Frame();                        // once per game Present, before it
void StepTrace_Add(int bucket, long long ticks);
struct StepTimer {
    int b; LARGE_INTEGER t;
    explicit StepTimer(int bucket) : b(bucket) { QueryPerformanceCounter(&t); }
    ~StepTimer() { LARGE_INTEGER e; QueryPerformanceCounter(&e); StepTrace_Add(b, e.QuadPart - t.QuadPart); }
};
void StepTrace_Event(const char* what);        // RELINK_TEST_EVENTS=<present>: the order of things in the 40 frames after it -> relink_dumps\frame_events.csv
void StepTrace_WaitHooks(IDXGISwapChain* sc);  // the game's waits for its latency object belong to them
#define STEP_CAT2(a, b) a##b
#define STEP_CAT(a, b) STEP_CAT2(a, b)
#define STEP_TIME(bucket) StepTimer STEP_CAT(stepTimer_, __COUNTER__)(bucket)
#else
inline void StepTrace_HookDevice(ID3D11Device*) {}
inline void StepTrace_Mark(const char*) {}
inline void StepTrace_Frame() {}
#define STEP_TIME(bucket) ((void)0)
inline void StepTrace_Event(const char*) {}
inline void StepTrace_WaitHooks(IDXGISwapChain*) {}
#endif
