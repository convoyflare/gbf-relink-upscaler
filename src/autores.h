// Automatic resolution (DLSS, FSR and XeSS): picks the render scale that holds a target frame rate, plus the whole-frame
// GPU timer it needs. The decision logic is in autores_ctl.h.
#pragma once
#include <d3d11.h>
#include <cstddef>

void   AutoRes_OnFrameEnd(ID3D11DeviceContext* imm);    // start of Present: the frame's GPU work is all submitted
void   AutoRes_OnFrameStart(ID3D11DeviceContext* imm);  // after Present and the frame limiter: the next frame begins
void   AutoRes_OnUpscaler(ID3D11DeviceContext* imm);          // right before the upscaler's work
double AutoRes_Scale();                                 // render scale picked (1.0 until started)
float  AutoRes_GpuFrameMs();                            // GPU time of a whole frame, ms, smoothed (0 until measured)
float  AutoRes_TargetFps();                             // the frame rate it aims for (0 while off)
void   AutoRes_Status(char* buf, size_t n);             // one line for the menu

// Developer benchmark (hook.cpp, Shift+F9): frame statistics between Begin and End.
struct AutoResStats { int frames; double avgMs, p99Ms, maxMs, avgGpuMs; int gpuFrames; };
void AutoRes_StatsBegin();
void AutoRes_StatsEnd(AutoResStats* out);
