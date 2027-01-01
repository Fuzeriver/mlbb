// ============================================================================
//  retri.hpp  -  host-side helpers for Auto Retribution:
//    * read the Retribution damage number from the HUD (screen digit OCR,
//      templates retri_0..9.png, same method as the old PC auto_retri tool)
//    * press a key on the PC with SendInput (goes to the focused BlueStacks
//      window exactly like a real key press; nothing is sent into the guest)
//  No guest process, no guest writes, no ADB here.
// ============================================================================
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#include <vector>
#include <string>
#include <cmath>
#include <cstdint>
#include <algorithm>

namespace retri {

// HUD region of the Retribution damage number (1920x1080 design coords).
static const int ROI_X = 1235, ROI_Y = 895, ROI_W = 110, ROI_H = 31;

// ---------------------------------------------------------------- PNG gray load
inline bool LoadGrayPng(const std::wstring& path, int& w, int& h, std::vector<uint8_t>& gray) {
    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac)))) return false;
    bool ok = false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    UINT uw = 0, uh = 0;
    if (SUCCEEDED(fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) &&
        SUCCEEDED(frame->GetSize(&uw, &uh)) &&
        SUCCEEDED(fac->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat8bppGray, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
        w = (int)uw; h = (int)uh;
        gray.resize((size_t)w * h);
        ok = SUCCEEDED(conv->CopyPixels(nullptr, (UINT)w, (UINT)gray.size(), gray.data()));
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    fac->Release();
    return ok;
}

// ---------------------------------------------------------------- templates
struct Templates {
    int n = 0;
    char ch[16];
    std::vector<float> vec[16];   // each 24*16 = 384, zero-mean unit

    static void ZeroMeanUnit(const float* src, float* dst, int len) {
        double mean = 0;
        for (int i = 0; i < len; i++) mean += src[i];
        mean /= len;
        double norm = 0;
        for (int i = 0; i < len; i++) { double v = src[i] - mean; dst[i] = (float)v; norm += v * v; }
        norm = sqrt(norm);
        if (norm > 1e-6) for (int i = 0; i < len; i++) dst[i] = (float)(dst[i] / norm);
    }

    bool Load(const std::string& dir) {
        n = 0;
        for (int d = 0; d <= 9; d++) {
            char name[32];
            snprintf(name, sizeof(name), "\\retri_%d.png", d);
            std::string p = dir + name;
            std::wstring wp(p.begin(), p.end());
            int w = 0, h = 0;
            std::vector<uint8_t> g;
            if (!LoadGrayPng(wp, w, h, g)) continue;
            if (w != 16 || h != 24) continue;
            float raw[384];
            for (int i = 0; i < 384; i++) raw[i] = (float)g[i];
            vec[n].resize(384);
            ZeroMeanUnit(raw, vec[n].data(), 384);
            ch[n] = (char)('0' + d);
            n++;
        }
        return n == 10;
    }
};

// ---------------------------------------------------------------- screen grab
// Grab a screen rectangle (physical pixels) and return its green channel.
inline bool GrabGreen(int x, int y, int w, int h, std::vector<uint8_t>& green) {
    if (w <= 0 || h <= 0 || w > 600 || h > 400) return false;
    HDC screen = GetDC(nullptr);
    if (!screen) return false;
    HDC mem = CreateCompatibleDC(screen);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;   // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        if (dib) DeleteObject(dib);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        return false;
    }
    HGDIOBJ old = SelectObject(mem, dib);
    BOOL ok = BitBlt(mem, 0, 0, w, h, screen, x, y, SRCCOPY | CAPTUREBLT);
    bool out = false;
    if (ok) {
        green.resize((size_t)w * h);
        const uint8_t* p = (const uint8_t*)bits;
        for (int i = 0; i < w * h; i++) green[i] = p[(size_t)i * 4 + 1];   // BGRA -> G
        out = true;
    }
    SelectObject(mem, old);
    DeleteObject(dib);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    return out;
}

// ---------------------------------------------------------------- glyph tools
inline void NormGlyph(const uint8_t* g, int W, int x, int y, int w, int h, float* canvas) {
    // canvas: 16x24 (row-major), values 0..255 after contrast stretch
    for (int i = 0; i < 384; i++) canvas[i] = 0.0f;
    double scale = (std::min)(14.0 / (w > 0 ? w : 1), 22.0 / (h > 0 ? h : 1));
    int nw = (std::max)(1, (int)lround(w * scale));
    int nh = (std::max)(1, (int)lround(h * scale));
    float tmp[16 * 24];
    float mn = 1e9f, mx = -1e9f;
    for (int dy = 0; dy < nh; dy++) {
        double sy = (dy + 0.5) * ((double)h / nh) - 0.5;
        if (sy < 0) sy = 0;
        if (sy > h - 1) sy = h - 1;
        int y0 = (int)sy, y1 = (std::min)(h - 1, y0 + 1);
        double fy = sy - y0;
        for (int dx = 0; dx < nw; dx++) {
            double sx = (dx + 0.5) * ((double)w / nw) - 0.5;
            if (sx < 0) sx = 0;
            if (sx > w - 1) sx = w - 1;
            int x0 = (int)sx, x1 = (std::min)(w - 1, x0 + 1);
            double fx = sx - x0;
            double v00 = g[(size_t)(y + y0) * W + (x + x0)];
            double v01 = g[(size_t)(y + y0) * W + (x + x1)];
            double v10 = g[(size_t)(y + y1) * W + (x + x0)];
            double v11 = g[(size_t)(y + y1) * W + (x + x1)];
            float v = (float)((v00 * (1 - fx) + v01 * fx) * (1 - fy) + (v10 * (1 - fx) + v11 * fx) * fy);
            tmp[dy * nw + dx] = (float)floor(v + 0.5);
            if (tmp[dy * nw + dx] < mn) mn = tmp[dy * nw + dx];
            if (tmp[dy * nw + dx] > mx) mx = tmp[dy * nw + dx];
        }
    }
    int ox = (16 - nw) / 2, oy = (24 - nh) / 2;
    for (int dy = 0; dy < nh; dy++) {
        for (int dx = 0; dx < nw; dx++) {
            float v = tmp[dy * nw + dx];
            if (mx > mn) v = (v - mn) * (255.0f / (mx - mn));
            int cx = ox + dx, cy = oy + dy;
            if (cx >= 0 && cx < 16 && cy >= 0 && cy < 24) canvas[cy * 16 + cx] = v;
        }
    }
}

inline float CanvasMean(const float* c, int r0, int r1, int c0, int c1) {
    double s = 0; int n = 0;
    for (int r = r0; r < r1; r++) for (int k = c0; k < c1; k++) { s += c[r * 16 + k]; n++; }
    return n ? (float)(s / n) : 0.0f;
}

// Same 0/2/3/5/6/7/8/9 fix-up as the old PC tool, using quadrant brightness.
inline char Disambiguate(const float* vn, char ch) {
    if (ch == '2' || ch == '7') {
        float botRight = CanvasMean(vn, 18, 23, 8, 15);
        return botRight >= 55.0f ? '2' : '7';
    }
    if (ch != '0' && ch != '3' && ch != '5' && ch != '6' && ch != '8' && ch != '9') return ch;
    float tl = CanvasMean(vn, 4, 11, 1, 6);
    float tr = CanvasMean(vn, 4, 11, 10, 15);
    float ct = CanvasMean(vn, 9, 15, 5, 11);
    float bl = CanvasMean(vn, 13, 19, 1, 6);
    if ((ch == '0' || ch == '8') && ct < 65.0f) return '0';
    if (ch == '5' || ch == '6' || ch == '8' || ch == '9' || ch == '3') {
        if (ct < 60.0f && tl > 110.0f && tr > 110.0f && bl > 110.0f) return '0';
        if (tr < 128.0f) return bl >= 115.0f ? '6' : '5';
        if (bl >= 132.0f && tl >= 132.0f) return '8';
        if (tl < 130.0f && bl < 115.0f) return '3';
        if (bl < 132.0f) return '9';
    }
    return ch;
}

struct Box { int x, y, w, h; };

inline void SplitWide(const uint8_t* g, int W, const std::vector<uint8_t>& mask, int x, int y, int w, int h, int maxW, std::vector<Box>& out) {
    if (w <= maxW || w < 10) { out.push_back({ x, y, w, h }); return; }
    int cut = -1, best = 0x7fffffff;
    const int margin = 3;
    if (w <= margin * 2 + 1) { out.push_back({ x, y, w, h }); return; }
    for (int c = margin; c < w - margin; c++) {
        int sum = 0;
        for (int r = 0; r < h; r++) sum += g[(size_t)(y + r) * W + (x + c)];
        if (sum < best) { best = sum; cut = c; }
    }
    if (cut < 0) { out.push_back({ x, y, w, h }); return; }
    const int seg[2][2] = { { x, cut }, { x + cut, w - cut } };
    for (int s = 0; s < 2; s++) {
        int sx = seg[s][0], sw = seg[s][1];
        if (sw < 3) continue;
        int minx = 1 << 20, miny = 1 << 20, maxx = -1, maxy = -1, cnt = 0;
        for (int r = 0; r < h; r++) {
            for (int c = 0; c < sw; c++) {
                if (mask[(size_t)(y + r) * W + (sx + c)]) {
                    cnt++;
                    if (sx + c < minx) minx = sx + c;
                    if (sx + c > maxx) maxx = sx + c;
                    if (y + r < miny) miny = y + r;
                    if (y + r > maxy) maxy = y + r;
                }
            }
        }
        if (cnt < 10) continue;
        int nw = maxx - minx + 1, nh = maxy - miny + 1;
        if (nh >= 10 && nw >= 2) SplitWide(g, W, mask, minx, miny, nw, nh, maxW, out);
    }
}

// Read the Retribution damage number from a green-channel HUD crop.
// Returns -1 when the digits are not clear enough (same rules as the old tool).
inline int ReadDmg(const std::vector<uint8_t>& g, int W, int H, const Templates& tpl, float* outConf = nullptr) {
    if (outConf) *outConf = 0.0f;
    if (W <= 0 || H <= 0 || tpl.n == 0) return -1;
    int mx = 0;
    for (int i = 0; i < W * H; i++) if (g[i] > mx) mx = g[i];
    if (mx < 120) return -1;
    int th = (int)(mx * 0.52f);
    if (th < 100) th = 100;
    std::vector<uint8_t> mask((size_t)W * H, 0);
    for (int i = 0; i < W * H; i++) mask[i] = g[i] > th ? 1 : 0;

    // connected components (8-connected)
    std::vector<int> lab((size_t)W * H, 0);
    std::vector<Box> boxes;
    std::vector<int> stack;
    stack.reserve(256);
    int cur = 0;
    for (int sy = 0; sy < H; sy++) {
        for (int sx = 0; sx < W; sx++) {
            size_t si = (size_t)sy * W + sx;
            if (!mask[si] || lab[si]) continue;
            cur++;
            int minx = sx, maxx = sx, miny = sy, maxy = sy, area = 0;
            stack.clear();
            stack.push_back(sy * W + sx);
            lab[si] = cur;
            while (!stack.empty()) {
                int p = stack.back(); stack.pop_back();
                int px = p % W, py = p / W;
                area++;
                if (px < minx) minx = px;
                if (px > maxx) maxx = px;
                if (py < miny) miny = py;
                if (py > maxy) maxy = py;
                for (int dy = -1; dy <= 1; dy++) {
                    for (int dx = -1; dx <= 1; dx++) {
                        if (!dx && !dy) continue;
                        int nx = px + dx, ny = py + dy;
                        if (nx < 0 || nx >= W || ny < 0 || ny >= H) continue;
                        size_t ni = (size_t)ny * W + nx;
                        if (mask[ni] && !lab[ni]) { lab[ni] = cur; stack.push_back(ny * W + nx); }
                    }
                }
            }
            int bw = maxx - minx + 1, bh = maxy - miny + 1;
            if (bh < 10 || bw < 2 || area < 12) continue;
            if (bh > 24 || bw > 48) return -1;
            if (bw > 18) SplitWide(g.data(), W, mask, minx, miny, bw, bh, 18, boxes);
            else boxes.push_back({ minx, miny, bw, bh });
        }
    }
    if (boxes.empty()) return -1;

    int ys[64];
    int nb = (int)boxes.size();
    if (nb > 64) return -1;
    for (int i = 0; i < nb; i++) ys[i] = boxes[i].y;
    std::sort(ys, ys + nb);
    float medY = (float)((nb & 1) ? ys[nb / 2] : (ys[nb / 2 - 1] + ys[nb / 2]) * 0.5);
    std::vector<Box> keep;
    for (auto& b : boxes) if (fabsf((float)b.y - medY) <= 4.0f) keep.push_back(b);
    if (keep.empty()) return -1;
    std::sort(keep.begin(), keep.end(), [](const Box& a, const Box& b) { return a.x < b.x; });

    std::string digits;
    float worst = 1.0f;
    for (auto& b : keep) {
        float canvas[384];
        NormGlyph(g.data(), W, b.x, b.y, b.w, b.h, canvas);
        float q[384];
        Templates::ZeroMeanUnit(canvas, q, 384);
        int bestIdx = -1;
        float best = -2.0f, bestOther = -2.0f;
        for (int t = 0; t < tpl.n; t++) {
            float dot = 0;
            for (int i = 0; i < 384; i++) dot += q[i] * tpl.vec[t][i];
            if (dot > best) { bestOther = best; best = dot; bestIdx = t; }
            else if (dot > bestOther) bestOther = dot;
        }
        if (bestIdx < 0) return -1;
        if (best < 0.80f) { if (outConf) *outConf = best; return -1; }
        if (best - bestOther < 0.06f) { if (outConf) *outConf = best; return -1; }
        char c = Disambiguate(canvas, tpl.ch[bestIdx]);
        if (c < '0' || c > '9') return -1;
        if (best < worst) worst = best;
        digits.push_back(c);
    }
    if (outConf) *outConf = worst;
    if (digits.size() < 3 || digits.size() > 5) return -1;
    int val = 0;
    for (char c : digits) val = val * 10 + (c - '0');
    if (val < 600 || val > 15000 || (val % 10) != 0) return -1;
    return val;
}

// ---------------------------------------------------------------- key press
// Tap the key on the PC (scancode K, BlueStacks maps it to Retribution).
// An instant tap: key down and key up go out together, no hold.
// The key goes to the focused window exactly like a manual key press.
inline void PressRetriKey() {
    static WORD sc = 0;
    if (!sc) sc = (WORD)MapVirtualKeyW('K', 0);
    if (!sc) sc = 0x25;
    INPUT in[2];
    ZeroMemory(in, sizeof(in));
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = 'K';
    in[0].ki.wScan = sc;
    in[0].ki.dwFlags = KEYEVENTF_SCANCODE;
    in[1].type = INPUT_KEYBOARD;
    in[1].ki.wVk = 'K';
    in[1].ki.wScan = sc;
    in[1].ki.dwFlags = KEYEVENTF_SCANCODE | KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

} // namespace retri
