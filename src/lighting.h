// Developer build only: trial of the cheaper lighting versions the game already contains. See lighting.cpp.
// Compiles to nothing in the release build.
#pragma once
#include <windows.h>
#include <cstdint>

#ifdef RELINK_DEV
enum LightBits : uint32_t { kLightArea = 1, kLightAmbient = 2, kLightSun1 = 4, kLightSun2 = 8 };
void Lighting_Install(uint8_t* exeBase);      // monitor thread; game build already verified by the caller
void Lighting_Tick(const wchar_t* dir);       // monitor thread: Ctrl+Shift+1 / 2 / 3, relink_light.go
bool Lighting_Ready();                        // the hooks are in place
uint32_t Lighting_Bit(const char* name);      // "area", "ambient", "sun1", "sun2" (0: unknown)
void Lighting_Compare(int bits);              // gpuprof.cpp, once per block: these bits instead of the user's switches; -1: over
#else
inline void Lighting_Install(uint8_t*) {}
inline void Lighting_Tick(const wchar_t*) {}
#endif
