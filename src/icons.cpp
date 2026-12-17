#include "icons.h"
#include <objidl.h>
#include <algorithm>
#include <vector>
#include <cstdio>
using std::max;
using std::min;
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")

using namespace Gdiplus;

namespace {

// Draws the cup in a 32x32 unit space scaled to `size` pixels.
void DrawCup(Graphics& g, int size, bool on, uint32_t argb) {
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    const float k = size / 32.0f;
    g.ScaleTransform(k, k);

    // Stroke about 1.25 px at 16 px, growing with the size.
    const float strokePx = max(1.25f, size / 13.0f);
    const float w = strokePx / k;
    Color c(argb);

    Pen pen(c, w);
    pen.SetLineJoin(LineJoinRound);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);

    // Mug body: straight top, straight sides, rounded bottom.
    GraphicsPath body;
    body.AddLine(4.5f, 12.0f, 22.5f, 12.0f);
    body.AddLine(22.5f, 12.0f, 22.5f, 18.0f);
    body.AddBezier(22.5f, 18.0f, 22.5f, 23.5f, 18.5f, 26.5f, 13.5f, 26.5f);
    body.AddBezier(13.5f, 26.5f, 8.5f, 26.5f, 4.5f, 23.5f, 4.5f, 18.0f);
    body.CloseFigure();

    if (on) {
        SolidBrush brush(c);
        g.FillPath(&brush, &body);
    }
    g.DrawPath(&pen, &body);

    // Handle: right half of an ellipse that starts and ends on the body edge.
    g.DrawArc(&pen, 17.5f, 13.5f, 10.0f, 8.5f, -90.0f, 180.0f);

    // Saucer.
    g.DrawLine(&pen, 2.5f, 30.0f, 24.5f, 30.0f);

    if (on) {
        // Three wisps of steam.
        Pen steam(c, w * 0.85f);
        steam.SetStartCap(LineCapRound);
        steam.SetEndCap(LineCapRound);
        const float xs[] = {8.5f, 13.5f, 18.5f};
        for (int i = 0; i < 3; ++i) {
            float x = xs[i];
            float top = (i == 1) ? 1.5f : 3.0f;
            g.DrawBezier(&steam, x, 9.0f, x - 2.4f, 7.0f, x + 2.4f, (9.0f + top) / 2.0f - 1.0f, x, top);
        }
    }
}

Bitmap* RenderCup(int size, bool on, uint32_t argb) {
    auto* bmp = new Bitmap(size, size, PixelFormat32bppARGB);
    Graphics g(bmp);
    g.Clear(Color(0, 0, 0, 0));
    DrawCup(g, size, on, argb);
    return bmp;
}

bool PngEncoderClsid(CLSID* out) {
    UINT num = 0, bytes = 0;
    if (GetImageEncodersSize(&num, &bytes) != Ok || bytes == 0) return false;
    std::vector<BYTE> buf(bytes);
    auto* enc = reinterpret_cast<ImageCodecInfo*>(buf.data());
    if (GetImageEncoders(num, bytes, enc) != Ok) return false;
    for (UINT i = 0; i < num; ++i) {
        if (wcscmp(enc[i].MimeType, L"image/png") == 0) {
            *out = enc[i].Clsid;
            return true;
        }
    }
    return false;
}

bool PngBytes(Bitmap& bmp, std::vector<BYTE>& out) {
    CLSID png;
    if (!PngEncoderClsid(&png)) return false;
    IStream* stream = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return false;
    bool ok = bmp.Save(stream, &png, nullptr) == Ok;
    if (ok) {
        HGLOBAL hg = nullptr;
        GetHGlobalFromStream(stream, &hg);
        STATSTG st{};
        stream->Stat(&st, STATFLAG_NONAME);
        size_t n = (size_t)st.cbSize.QuadPart;
        void* p = GlobalLock(hg);
        out.assign((BYTE*)p, (BYTE*)p + n);
        GlobalUnlock(hg);
    }
    stream->Release();
    return ok;
}

}  // namespace

HICON CreateCupIcon(int size, bool on, uint32_t argb) {
    Bitmap* bmp = RenderCup(size, on, argb);
    BitmapData bd{};
    Rect r(0, 0, size, size);
    if (bmp->LockBits(&r, ImageLockModeRead, PixelFormat32bppARGB, &bd) != Ok) {
        delete bmp;
        return nullptr;
    }

    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size;  // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    HDC dc = GetDC(nullptr);
    void* bits = nullptr;
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color) {
        bmp->UnlockBits(&bd);
        delete bmp;
        return nullptr;
    }
    for (int y = 0; y < size; ++y) {
        memcpy((BYTE*)bits + (size_t)y * size * 4, (BYTE*)bd.Scan0 + (ptrdiff_t)y * bd.Stride, (size_t)size * 4);
    }
    bmp->UnlockBits(&bd);
    delete bmp;

    // All-zero AND mask: the alpha channel decides transparency.
    std::vector<BYTE> maskBits((size_t)((size + 15) / 16 * 2) * size, 0);
    HBITMAP mask = CreateBitmap(size, size, 1, 1, maskBits.data());

    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

bool WriteCupIco(const wchar_t* path, bool on, uint32_t argb, const int* sizes, int count) {
    std::vector<std::vector<BYTE>> images;
    for (int i = 0; i < count; ++i) {
        Bitmap* bmp = RenderCup(sizes[i], on, argb);
        std::vector<BYTE> png;
        bool ok = PngBytes(*bmp, png);
        delete bmp;
        if (!ok) return false;
        images.push_back(std::move(png));
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"wb") != 0 || !f) return false;
    auto u16 = [&](unsigned v) { fputc(v & 0xFF, f); fputc((v >> 8) & 0xFF, f); };
    auto u32 = [&](unsigned v) { u16(v & 0xFFFF); u16(v >> 16); };
    u16(0); u16(1); u16((unsigned)count);
    unsigned offset = 6 + 16u * count;
    for (int i = 0; i < count; ++i) {
        int s = sizes[i];
        fputc(s >= 256 ? 0 : s, f);
        fputc(s >= 256 ? 0 : s, f);
        fputc(0, f); fputc(0, f);
        u16(1); u16(32);
        u32((unsigned)images[i].size());
        u32(offset);
        offset += (unsigned)images[i].size();
    }
    for (auto& img : images) fwrite(img.data(), 1, img.size(), f);
    fclose(f);
    return true;
}

bool WritePreviewSheet(const wchar_t* path) {
    const int sizes[] = {16, 20, 24, 32, 48};
    const int zoom = 4;
    const int cell = 48 * zoom + 16;
    const int cols = 5, rows = 4;  // dark off, dark on, light off, light on
    Bitmap sheet(cols * cell, rows * cell, PixelFormat32bppARGB);
    Graphics g(&sheet);
    g.SetInterpolationMode(InterpolationModeNearestNeighbor);
    g.SetPixelOffsetMode(PixelOffsetModeHalf);
    for (int row = 0; row < rows; ++row) {
        bool light = row >= 2;
        bool on = row % 2 == 1;
        SolidBrush bg(light ? Color(255, 243, 243, 243) : Color(255, 32, 32, 32));
        g.FillRectangle(&bg, 0, row * cell, cols * cell, cell);
        uint32_t fg = light ? 0xFF1A1A1A : 0xFFFFFFFF;
        for (int col = 0; col < cols; ++col) {
            int s = sizes[col];
            Bitmap* bmp = RenderCup(s, on, fg);
            g.DrawImage(bmp, col * cell + 8, row * cell + 8, s * zoom, s * zoom);
            delete bmp;
        }
    }
    CLSID png;
    if (!PngEncoderClsid(&png)) return false;
    return sheet.Save(path, &png, nullptr) == Ok;
}
