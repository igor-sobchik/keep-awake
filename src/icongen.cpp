// Build helper: writes res\keepawake.ico, or a zoomed preview sheet of the tray icons.
//   icongen ico <path.ico>
//   icongen preview <path.png>
#include <windows.h>
#include <objidl.h>
#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>
#include <cstdio>
#include "icons.h"

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) {
        fwprintf(stderr, L"usage: icongen ico <path.ico> | preview <path.png>\n");
        return 2;
    }
    Gdiplus::GdiplusStartupInput in;
    ULONG_PTR token = 0;
    Gdiplus::GdiplusStartup(&token, &in, nullptr);
    bool ok = false;
    if (wcscmp(argv[1], L"ico") == 0) {
        const int sizes[] = {16, 20, 24, 32, 40, 48, 64, 256};
        ok = WriteCupIco(argv[2], true, 0xFFB5651D, sizes, (int)(sizeof(sizes) / sizeof(sizes[0])));
    } else if (wcscmp(argv[1], L"preview") == 0) {
        ok = WritePreviewSheet(argv[2]);
    }
    Gdiplus::GdiplusShutdown(token);
    if (!ok) fwprintf(stderr, L"icongen failed\n");
    return ok ? 0 : 1;
}
