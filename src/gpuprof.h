// Developer build only: GPU time per step of the game's frame (its own named passes), plus CPU figures per frame.
// See gpuprof.cpp. Compiles to nothing in the release build.
#pragma once
#include <windows.h>
#include <d3d11.h>
#include <cstdint>

#ifdef RELINK_DEV
void GpuProf_InstallPassHook(uint8_t* exeBase);                       // game build already verified by the caller
void GpuProf_Tick(const wchar_t* dir, bool ready);                    // monitor thread: Shift+F11 / relink_prof.go / test switch
bool GpuProf_On();
// ci: index of the context in the hook's table. All of these are called on the thread that uses the context.
void GpuProf_Target(ID3D11DeviceContext* ctx, int ci);                                          // render targets changed
bool GpuProf_Work(ID3D11DeviceContext* ctx, int ci, bool compute, UINT verts, UINT inst); // before a draw / dispatch; true: leave it out (switch-off test)
void GpuProf_ListEnding(ID3D11DeviceContext* ctx, int ci);            // before FinishCommandList
void GpuProf_ListDone(int ci, ID3D11CommandList* l);                  // after it (nullptr: it failed)
void GpuProf_Exec(ID3D11DeviceContext* imm, int immCi, ID3D11CommandList* l);                   // immediate context, before ExecuteCommandList
void GpuProf_ExecDone(ID3D11DeviceContext* imm, int immCi);                                      // right after it
void GpuProf_Upscaler(ID3D11DeviceContext* imm, int immCi, bool begin);
void GpuProf_Buffer(const D3D11_BUFFER_DESC* d, bool init, long long ticks, void* caller); // any thread: a buffer was created
void GpuProf_Menu(ID3D11DeviceContext* imm, int immCi, bool begin);   // around the mod's own menu drawing
void GpuProf_Frame(ID3D11DeviceContext* imm, int immCi, int renderW, int renderH); // once per game Present, before it
#else
inline void GpuProf_InstallPassHook(uint8_t*) {}
inline void GpuProf_Tick(const wchar_t*, bool) {}
inline constexpr bool GpuProf_On() { return false; }
inline void GpuProf_Target(ID3D11DeviceContext*, int) {}
inline bool GpuProf_Work(ID3D11DeviceContext*, int, bool, UINT, UINT) { return false; }
inline void GpuProf_ListEnding(ID3D11DeviceContext*, int) {}
inline void GpuProf_ListDone(int, ID3D11CommandList*) {}
inline void GpuProf_Exec(ID3D11DeviceContext*, int, ID3D11CommandList*) {}
inline void GpuProf_ExecDone(ID3D11DeviceContext*, int) {}
inline void GpuProf_Upscaler(ID3D11DeviceContext*, int, bool) {}
inline void GpuProf_Menu(ID3D11DeviceContext*, int, bool) {}
inline void GpuProf_Frame(ID3D11DeviceContext*, int, int, int) {}
#endif
