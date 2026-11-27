#pragma once

#include "Application.h"

bool InitializeRenderer(HINSTANCE hInstance, HWND hWnd);
void ShutdownRenderer();
void Render();
void OnWindowResized(uint32_t width, uint32_t height);
void OnMouseDrag(float deltaX, float deltaY);
void OnMouseWheel(float steps);

// The current view, to and from a camera.txt next to the executable. It is also read at startup, so the view a run
// is left in is the one the next run opens with.
void OnSaveCamera();
void OnLoadCamera();
