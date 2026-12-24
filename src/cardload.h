// How busy the graphics card really is, asked from Windows (the number the Task Manager shows as "3D"), all programs together.
// Automatic resolution needs it to tell a slow processor from a slow card: the time measured inside the frame holds the waiting
// for the processor too.
#pragma once
#include <d3d11.h>

void CardLoad_Run(ID3D11Device* dev, bool on);   // once per frame: asked only while `on`; the first time starts the thread
bool CardLoad_Next(float* share);                // a new answer since the last call: the part of the time the card worked (0..1)
