// relink_hook latency: frame rate limiter, NVIDIA Reflex (low-latency mode through NVAPI) and AMD Anti-Lag 2 (its
// DirectX 11 SDK), all driven from the end of the game's Present, which is the start of its next frame.
#pragma once
#include <windows.h>

enum ReflexMode { kReflexOff = 0, kReflexOn = 1, kReflexBoost = 2 };

void Latency_OnPresentDone();                    // overlay: after the game's Present returned (outermost call only)
void Latency_OnPresentStart();                   // overlay: before the game's Present (outermost call only): Reflex markers
void Latency_OnRenderSubmit();                   // hook: ExecuteCommandList on the immediate context (first one per frame counts)
void Latency_OnInputRead();                      // overlay: the game read DirectInput / XInput (first read per frame counts)
void Latency_GetStatus(char* buf, size_t n);     // one-line status for the menu
bool Latency_ReflexAvailable();                  // NVIDIA GPU and the driver accepted Reflex
bool Latency_AntiLag2Available();                // AMD GPU and the driver offers Anti-Lag 2
int  Latency_DriverMaxFps();                     // NVIDIA's "Max Frame Rate" driver setting for this program (read only), 0 = none
float Latency_FrameMs();                         // average time between Presents (CPU side), ms; 0 until measured
