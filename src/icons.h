// Coffee-cup icons drawn with GDI+ at any size: outline when off, filled with steam when on.
// The caller owns GdiplusStartup/GdiplusShutdown.
#pragma once
#include <windows.h>
#include <cstdint>

// argb = 0xAARRGGBB colour of the cup.
HICON CreateCupIcon(int size, bool on, uint32_t argb);

// Multi-size .ico (PNG-compressed entries) for the exe resource.
bool WriteCupIco(const wchar_t* path, bool on, uint32_t argb, const int* sizes, int count);

// Preview sheet: both states at tray sizes, on a dark and a light taskbar, zoomed.
bool WritePreviewSheet(const wchar_t* path);
