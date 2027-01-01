// ============================================================================
//  mlbb_host.dll  -  MLBB host-side reader + ESP / minimap overlay + zoom
//
//  Injected into BlueStacks' HD-Player.exe. Reads the guest through
//  BstkVMM.dll (see vmm.hpp), walks the game structures (game.hpp) and draws
//  a transparent ImGui/D3D11 overlay window on top of the BlueStacks window.
//
//  Keys: INSERT = toggle menu (and mouse click-through), END = exit + restore FOV.
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <d3d11.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <cmath>
#include <cfloat>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <unordered_map>
#include <thread>
#include <atomic>

#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"

#include "vmm.hpp"
#include "game.hpp"
#include "room.hpp"
#include "retri.hpp"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// ---------------------------------------------------------------- globals
static ID3D11Device*           g_dev = nullptr;
static ID3D11DeviceContext*    g_ctx = nullptr;
static IDXGISwapChain*         g_swap = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static UINT                    g_resizeW = 0, g_resizeH = 0;

static HWND g_overlay = nullptr;
static const wchar_t* kOverlayClass = L"MlbbHostOverlay";

static SRWLOCK    g_lock = SRWLOCK_INIT;
static game::GameState g_state;
static SRWLOCK    g_roomLock = SRWLOCK_INIT;
static room::RoomInfo g_room;
static volatile bool g_running = true;
static bool g_menuOpen = false;
static std::string g_assetsDir;
static ImFontAtlas* g_nameAtlas = nullptr;   // atlas for player-name text

struct Settings {
    bool  esp = true;
    bool  monsters = true;
    bool  names = true;
    bool  hpBars = true;
    bool  cds = true;
    bool  minimap = true;
    bool  minions = true;
    bool  zoomOn = true;
    float zoom = 1.0f;
    float iconScale = 1.6f;   // C# HeroScale: 1.6 = exact in-game icon size
    bool  roomNames = true;   // room player names (match found / draft / loading)
    bool  roomShow = true;    // show the room names panel
    bool  retri = false;      // auto retribution on Lord / Turtle
    bool  retriHud = true;    // read retri damage from the HUD number
    int   retriDmg = 1000;    // fallback retri damage when HUD read is off
    int   retriOffset = 0;    // early fire offset in HP
};
static bool g_roomCollapsed = false;
static Settings g_set;
static retri::Templates g_retriTpl;      // loaded on the main thread (COM ready)
static bool g_retriTplOk = false;

// auto retribution status (for the menu)
static std::atomic<int> g_hudRetri{ 0 };
static std::atomic<int> g_retriLastBoss{ 0 };
static std::atomic<int> g_retriLastHp{ 0 };
static std::atomic<int> g_retriLastVal{ 0 };
static std::atomic<uint64_t> g_retriLastFireTick{ 0 };

// ---------------------------------------------------------------- colors
static const ImU32 kEnemyCol  = IM_COL32(220, 38, 38, 255);
static const ImU32 kAllyCol   = IM_COL32(37, 99, 235, 255);
static const ImU32 kSelfCol   = IM_COL32(5, 150, 105, 255);
static const ImU32 kMonsterCol= IM_COL32(245, 158, 11, 255);
static const ImU32 kDeadCol   = IM_COL32(100, 116, 139, 255);
static const ImU32 kPanelBg   = IM_COL32(10, 14, 20, 190);
static const ImU32 kPanelBdr  = IM_COL32(71, 85, 105, 150);
static const ImU32 kPillBg    = IM_COL32(10, 14, 20, 200);
static const ImU32 kTextCol   = IM_COL32(241, 245, 249, 255);
static const ImU32 kTextDim   = IM_COL32(148, 163, 184, 255);

// ---------------------------------------------------------------- render window lookup
static HWND FindRenderWindow() {
    struct Ctx { DWORD pid; HWND skip; HWND found; HWND bestTop; long bestArea; };
    Ctx ctx{ GetCurrentProcessId(), g_overlay, nullptr, nullptr, 0 };

    struct ChildCtx { Ctx* c; };
    EnumWindows([](HWND h, LPARAM lp) -> BOOL {
        Ctx* c = (Ctx*)lp;
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        if (pid != c->pid) return TRUE;
        if (h == c->skip) return TRUE;
        if (!IsWindowVisible(h)) return TRUE;
        ChildCtx cc{ c };
        EnumChildWindows(h, [](HWND ch, LPARAM lp2) -> BOOL {
            Ctx* c2 = ((ChildCtx*)lp2)->c;
            char title[128] = { 0 };
            GetWindowTextA(ch, title, sizeof(title));
            if (strcmp(title, "HD-Player") == 0 || strcmp(title, "_ctl.Window") == 0) {
                c2->found = ch;
                return FALSE;
            }
            return TRUE;
        }, (LPARAM)&cc);
        if (c->found) return FALSE;
        RECT r;
        if (GetWindowRect(h, &r)) {
            long area = (r.right - r.left) * (r.bottom - r.top);
            if (area > c->bestArea) { c->bestArea = area; c->bestTop = h; }
        }
        return TRUE;
    }, (LPARAM)&ctx);

    return ctx.found ? ctx.found : ctx.bestTop;
}

// ---------------------------------------------------------------- D3D
static std::string WideToNarrow(const wchar_t* w) {
    char buf[256] = { 0 };
    WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf) - 1, nullptr, nullptr);
    return std::string(buf);
}

static bool CreateDeviceD3D(HWND hWnd) {
    DXGI_SWAP_CHAIN_DESC sd;
    ZeroMemory(&sd, sizeof(sd));
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    const D3D_FEATURE_LEVEL fls[2] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL fl;
    HRESULT res = E_FAIL;

    // Pick the hardware GPU with the most VRAM (skip software adapters).
    // Software WARP rendering would put all ESP drawing on the CPU.
    IDXGIFactory1* fac = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac))) && fac) {
        IDXGIAdapter1* best = nullptr;
        SIZE_T bestVram = 0;
        for (UINT i = 0; ; i++) {
            IDXGIAdapter1* ad = nullptr;
            if (fac->EnumAdapters1(i, &ad) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 d{};
            if (SUCCEEDED(ad->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                if (d.DedicatedVideoMemory > bestVram) {
                    if (best) best->Release();
                    best = ad;
                    bestVram = d.DedicatedVideoMemory;
                    continue;
                }
            }
            ad->Release();
        }
        if (best) {
            DXGI_ADAPTER_DESC1 d{};
            best->GetDesc1(&d);
            res = D3D11CreateDeviceAndSwapChain(best, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                fls, 2, D3D11_SDK_VERSION, &sd, &g_swap, &g_dev, &fl, &g_ctx);
            if (SUCCEEDED(res))
                vmm::LogF("render adapter: %s (hardware, %.0f MB VRAM, feature level %x)",
                          WideToNarrow(d.Description).c_str(), d.DedicatedVideoMemory / 1048576.0, (unsigned)fl);
            best->Release();
        }
        fac->Release();
    }
    if (res != S_OK) {
        res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            fls, 2, D3D11_SDK_VERSION, &sd, &g_swap, &g_dev, &fl, &g_ctx);
        if (SUCCEEDED(res)) vmm::LogF("render adapter: default hardware (feature level %x)", (unsigned)fl);
    }
    if (res != S_OK) {
        res = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            fls, 2, D3D11_SDK_VERSION, &sd, &g_swap, &g_dev, &fl, &g_ctx);
        if (SUCCEEDED(res)) vmm::Log("render adapter: WARP SOFTWARE (no hardware GPU found)");
    }
    if (res != S_OK) return false;

    ID3D11Texture2D* back = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back) {
        g_dev->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
    return g_rtv != nullptr;
}

static void CreateRenderTarget() {
    ID3D11Texture2D* back = nullptr;
    g_swap->GetBuffer(0, IID_PPV_ARGS(&back));
    if (back) {
        g_dev->CreateRenderTargetView(back, nullptr, &g_rtv);
        back->Release();
    }
}

static void CleanupRenderTarget() {
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
}

static void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_swap) { g_swap->Release(); g_swap = nullptr; }
    if (g_ctx) { g_ctx->Release(); g_ctx = nullptr; }
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
}

// ---------------------------------------------------------------- textures (WIC -> D3D11)
struct Tex {
    ID3D11ShaderResourceView* srv = nullptr;
    int w = 0, h = 0;
};
static Tex g_texMinimap;                       // minimap_bg.png (212x206)
static Tex g_texHeroes;                        // hero_icons.jpg (12x12 cells, circle-masked)
static std::unordered_map<std::string, Tex> g_mapIcons;

static bool LoadImageRGBA(const std::wstring& path, std::vector<uint8_t>& rgba, int& w, int& h) {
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
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) {
        w = (int)uw; h = (int)uh;
        rgba.resize((size_t)w * h * 4);
        ok = SUCCEEDED(conv->CopyPixels(nullptr, (UINT)w * 4, (UINT)rgba.size(), rgba.data()));
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    fac->Release();
    return ok;
}

static Tex UploadTex(const std::vector<uint8_t>& rgba, int w, int h) {
    Tex t;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = (UINT)w; td.Height = (UINT)h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{ rgba.data(), (UINT)w * 4, 0 };
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_dev->CreateTexture2D(&td, &sd, &tex))) return t;
    D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
    srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvd.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(tex, &srvd, &t.srv);
    tex->Release();
    t.w = w; t.h = h;
    return t;
}

static void LoadAllAssets() {
    std::vector<uint8_t> rgba; int w = 0, h = 0;

    // minimap background
    if (LoadImageRGBA(std::wstring(g_assetsDir.begin(), g_assetsDir.end()) + L"\\minimap_bg.png", rgba, w, h))
        g_texMinimap = UploadTex(rgba, w, h);
    else vmm::Log("asset missing: minimap_bg.png");

    // hero portrait sheet: 12x12 cells of 64px; mask each cell to a circle (in-game round icon)
    if (LoadImageRGBA(std::wstring(g_assetsDir.begin(), g_assetsDir.end()) + L"\\hero_icons.jpg", rgba, w, h)) {
        const int cols = 12, rows = 12;
        int cw = w / cols, ch = h / rows;
        for (int row = 0; row < rows; row++) {
            for (int col = 0; col < cols; col++) {
                float cx = col * cw + cw * 0.5f, cy = row * ch + ch * 0.5f;
                float r = cw * 0.5f - 0.5f;
                for (int y = 0; y < ch; y++) {
                    for (int x = 0; x < cw; x++) {
                        float dx = (float)(col * cw + x) + 0.5f - cx;
                        float dy = (float)(row * ch + y) + 0.5f - cy;
                        float d = sqrtf(dx * dx + dy * dy);
                        float a = r - d + 0.5f;
                        if (a < 0) a = 0; if (a > 1) a = 1;
                        size_t o = ((size_t)(row * ch + y) * w + (col * cw + x)) * 4;
                        rgba[o + 3] = (uint8_t)(rgba[o + 3] * a);
                    }
                }
            }
        }
        g_texHeroes = UploadTex(rgba, w, h);
    } else vmm::Log("asset missing: hero_icons.jpg");

    static const char* kIcons[] = {
        "Map_BaseOutline", "Map_BuffAtk", "Map_BuffGold", "Map_BuffRecover", "Map_BuffWind",
        "Map_EnemyBase", "Map_EnemyTower", "Map_Lord01", "Map_Lord02", "Map_Lord03", "Map_Lord04",
        "Map_Monster01", "Map_Monster02", "Map_Monster03", "Map_Monster04", "Map_MyBase", "Map_MyTower",
        "Map_TowerOutline", "Map_Trap01", "Map_Trap02", "Map_Turtle01", "Map_Turtle02",
    };
    int loaded = 0;
    for (const char* name : kIcons) {
        std::string p = g_assetsDir + "\\mapicons\\" + name + ".png";
        std::wstring wp(p.begin(), p.end());
        if (LoadImageRGBA(wp, rgba, w, h)) {
            g_mapIcons[name] = UploadTex(rgba, w, h);
            loaded++;
        } else {
            vmm::LogF("asset missing: mapicons\\%s.png", name);
        }
    }
    vmm::LogF("assets loaded: minimap=%s heroes=%s mapicons=%d/%d",
              g_texMinimap.srv ? "ok" : "no", g_texHeroes.srv ? "ok" : "no", loaded, (int)(sizeof(kIcons) / sizeof(kIcons[0])));
}

// ---------------------------------------------------------------- WndProc
static LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_SIZE:
        if (wParam == SIZE_MINIMIZED) return 0;
        g_resizeW = (UINT)LOWORD(lParam);
        g_resizeH = (UINT)HIWORD(lParam);
        return 0;
    case WM_SYSCOMMAND:
        if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

static void SetClickThrough(bool clickThrough) {
    LONG_PTR ex = GetWindowLongPtrW(g_overlay, GWL_EXSTYLE);
    if (clickThrough) ex |= (WS_EX_TRANSPARENT | WS_EX_NOACTIVATE);
    else { ex &= ~(WS_EX_TRANSPARENT | WS_EX_NOACTIVATE); SetForegroundWindow(g_overlay); }
    SetWindowLongPtrW(g_overlay, GWL_EXSTYLE, ex);
}

// ---------------------------------------------------------------- reader thread
static std::unordered_map<uint32_t, uint64_t> s_campDeadAt;

static DWORD WINAPI ReaderThread(LPVOID) {
    game::ZoomState zs;
    game::GameState tmp;
    while (g_running) {
        tmp.status = 0;
        tmp.hasCam = false;
        tmp.camNative = 0;
        tmp.localGuid = 0;
        tmp.localCamp = 0;
        tmp.localHeroId = 0;
        tmp.gameNow = 0;
        memset(tmp.vp, 0, sizeof(tmp.vp));
        tmp.ents.clear();

        if (vmm::g_libcBase) {
            tmp.gameNow = game::ReadClock();
            game::ReadCamera(tmp);
            game::ReadEntities(tmp);
        }
        tmp.snapshotTick = GetTickCount64();

        // dead neutral camp respawn timers (per guid)
        for (auto& e : tmp.ents) {
            if (e.IsPlayer()) continue;
            if (!game::IsCampMonsterId(e.heroId)) continue;
            uint64_t nowTick = GetTickCount64();
            bool dead = e.IsDead() || e.hp <= 0;
            if (dead) {
                auto it = s_campDeadAt.find(e.guid);
                if (it == s_campDeadAt.end()) it = s_campDeadAt.emplace(e.guid, nowTick).first;
                int64_t rem = (int64_t)game::RespawnSec(e.heroId) * 1000 - (int64_t)(nowTick - it->second);
                e.respawnRemainMs = rem > 0 ? (int)rem : 0;
            } else {
                s_campDeadAt.erase(e.guid);
            }
        }

        float z = g_set.zoomOn ? g_set.zoom : 1.0f;
        game::ApplyZoom(tmp, z, zs);

        AcquireSRWLockExclusive(&g_lock);
        g_state = tmp;
        ReleaseSRWLockExclusive(&g_lock);
        Sleep(50); // 20 Hz
    }
    // restore the game FOV on exit (value write + camera rebuild nudge)
    if (zs.haveOrig) game::RestoreZoom(tmp.camNative, zs.origFov);
    return 0;
}

// Log player-name code points that no loaded font covers, so we can add a font.
static void LogMissingNameGlyphs(const room::Player& p) {
    if (!g_nameAtlas || g_nameAtlas->Fonts.empty()) return;
    // Scan the glyph list of every loaded font directly: it is filled at font
    // load time and does not depend on the atlas build (render thread).
    auto hasGlyph = [&](unsigned int c) {
        for (ImFont* f : g_nameAtlas->Fonts) {
            for (int gi = 0; gi < f->Glyphs.Size; gi++)
                if ((unsigned int)f->Glyphs[gi].Codepoint == c) return true;
        }
        return false;
    };
    const unsigned char* s = (const unsigned char*)p.name.c_str();
    size_t n = p.name.size(), i = 0;
    while (i < n) {
        unsigned int cp = 0; int extra = 0;
        unsigned char c = s[i];
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else { i++; continue; }
        if (i + 1 + (size_t)extra > n) break;
        for (int k = 1; k <= extra; k++) cp = (cp << 6) | (s[i + k] & 0x3F);
        i += 1 + (size_t)extra;
        if (cp < 0x20 || cp == 0x7F) continue;
        if (!hasGlyph(cp))
            vmm::LogF("room: missing glyph U+%04X (uid=%u name=%s)", cp, p.uid, p.name.c_str());
    }
}

// ---------------------------------------------------------------- room names thread
// Reads the room/player list from the lobby message while we are NOT in a match
// (match found, draft, loading). Once the match starts it stops scanning and
// keeps the names. Read-only: no writes to the game.
static DWORD WINAPI RoomThread(LPVOID) {
    std::vector<room::Region> regs, order;
    uint64_t hotRegion = 0;        // region that held the room last time: scan it first
    int missStreak = 0;
    bool logged = false;
    while (g_running) {
        if (!vmm::g_pVM || !vmm::g_libcBase || vmm::g_adb.empty() || vmm::g_adbSerial.empty()) { Sleep(500); continue; }
        if (!g_set.roomNames) { Sleep(500); continue; }   // off: no heap reads
        uint32_t localGuid = 0, gameNow = 0;
        AcquireSRWLockShared(&g_lock);
        localGuid = g_state.localGuid;
        gameNow = g_state.gameNow;
        ReleaseSRWLockShared(&g_lock);
        // Battle is live only when both the local player and the battle clock exist.
        // The clock stays 0 during match found / draft / loading, so we keep scanning there.
        if (localGuid != 0 && gameNow != 0) { Sleep(400); continue; }   // live match: keep current names

        if (regs.empty()) room::FetchRegions(regs);   // startup maps text: no ADB call
        if (regs.empty()) { Sleep(500); continue; }
        order = regs;
        if (hotRegion != 0) {
            for (size_t i = 1; i < order.size(); i++) {
                if (order[i].s == hotRegion) { room::Region r = order[i]; order.erase(order.begin() + i); order.insert(order.begin(), r); break; }
            }
        }
        room::RoomInfo found;
        int how = 0;
        uint64_t hit = 0;
        bool ok = room::ScanHeap(order, found, how, &g_running, &hit);
        if (ok) {
            if (hit) hotRegion = hit;
            found.tick = GetTickCount64();
            bool changed = false;
            {
                AcquireSRWLockExclusive(&g_roomLock);
                changed = (g_room.players.size() != found.players.size());
                if (!changed) {
                    for (size_t i = 0; i < found.players.size(); i++)
                        if (g_room.players[i].uid != found.players[i].uid) { changed = true; break; }
                }
                g_room = found;
                ReleaseSRWLockExclusive(&g_roomLock);
            }
            missStreak = 0;
            if (!logged || changed) {
                vmm::LogF("room: %zu players (%s)", found.players.size(), how == 1 ? "plain" : "lz4");
                for (auto& p : found.players)
                    vmm::LogF("  uid=%u camp=%d name=%s", p.uid, p.camp, p.name.c_str());
                for (auto& p : found.players) LogMissingNameGlyphs(p);
                logged = true;
            }
            Sleep(found.players.size() >= 10 ? 4000 : 1500);   // full room: slow poll
        } else {
            if (++missStreak >= 3) {
                logged = false;
                AcquireSRWLockExclusive(&g_roomLock);
                g_room.players.clear();
                ReleaseSRWLockExclusive(&g_roomLock);
            }
            Sleep(150);   // no room yet: scan again right away
        }
    }
    return 0;
}

// ---------------------------------------------------------------- auto retribution thread
// Reads Lord (2002) / Turtle (2003) HP straight from game memory at a fast rate
// (read-only) and presses the PC key K with SendInput when HP <= retri + offset.
// The retri damage number is read from the HUD (digit templates in
// assets\retri), or uses the menu value when HUD reading is off. No guest
// process, no guest writes: only a normal PC key press to the focused window.
static DWORD WINAPI RetriThread(LPVOID) {
    timeBeginPeriod(1);
    const retri::Templates& tpl = g_retriTpl;
    const bool tplOk = g_retriTplOk;
    int hudVal = 0, pending = 0, hits = 0;
    uint64_t lastHudTry = 0;
    HWND rw = nullptr;
    uint64_t lastWndFind = 0;
    struct Fired { int bossId; int hp; uint64_t tick; };
    Fired fired[4] = {};
    int nfired = 0;
    uint64_t lastGlobalFire = 0;
    uint64_t lastWarn = 0;
    auto resetFired = [&](int bossId) {
        for (int i = 0; i < nfired; i++) if (fired[i].bossId == bossId) {
            fired[i] = fired[nfired - 1];
            nfired--;
            return;
        }
    };

    while (g_running) {
        if (!g_set.retri) { nfired = 0; Sleep(80); continue; }

        struct BossRef { uint64_t addr; int id; };
        BossRef bosses[4];
        int nb = 0;
        int status = 0;
        uint32_t gameNow = 0;
        AcquireSRWLockShared(&g_lock);
        status = g_state.status;
        gameNow = g_state.gameNow;
        if (status == 2 && gameNow != 0) {
            for (auto& e : g_state.ents) {
                if (nb >= 4) break;
                if ((e.heroId != 2002 && e.heroId != 2003) || !e.addr) continue;
                bool dup = false;
                for (int i = 0; i < nb; i++) if (bosses[i].addr == e.addr) { dup = true; break; }
                if (!dup) { bosses[nb].addr = e.addr; bosses[nb].id = e.heroId; nb++; }
            }
        }
        ReleaseSRWLockShared(&g_lock);
        if (status != 2 || gameNow == 0) { nfired = 0; Sleep(50); continue; }

        // HUD retri damage: read the number from the screen every 100 ms
        if (g_set.retriHud && tplOk) {
            uint64_t nowT = GetTickCount64();
            if (nowT - lastHudTry >= 100) {
                lastHudTry = nowT;
                if (!rw || !IsWindow(rw) || nowT - lastWndFind > 1000) {
                    rw = FindRenderWindow();
                    lastWndFind = nowT;
                }
                if (rw) {
                    RECT wr;
                    if (GetWindowRect(rw, &wr)) {
                        int W = wr.right - wr.left, H = wr.bottom - wr.top;
                        if (W >= 640 && H >= 360) {
                            float kx = (float)W / 1920.0f, ky = (float)H / 1080.0f;
                            int gx = wr.left + (int)(retri::ROI_X * kx);
                            int gy = wr.top + (int)(retri::ROI_Y * ky);
                            int gw = (int)(retri::ROI_W * kx); if (gw < 40) gw = 40;
                            int gh = (int)(retri::ROI_H * ky); if (gh < 16) gh = 16;
                            std::vector<uint8_t> green;
                            if (retri::GrabGreen(gx, gy, gw, gh, green)) {
                                int v = retri::ReadDmg(green, gw, gh, tpl);
                                if (v > 0) {
                                    if (v == pending) hits++; else { pending = v; hits = 1; }
                                    if (hits >= 2 && v != hudVal) {
                                        hudVal = v;
                                        g_hudRetri.store(v);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        int retriVal = (g_set.retriHud && hudVal > 0) ? hudVal : g_set.retriDmg;
        if (retriVal <= 0) { Sleep(5); continue; }
        int threshold = retriVal + g_set.retriOffset;

        bool hot = false;
        for (int i = 0; i < nb; i++) {
            int32_t hp = 0;
            uint8_t dead = 1;
            if (!vmm::ReadT(bosses[i].addr + game::SE_HP, hp)) continue;
            if (!vmm::ReadT(bosses[i].addr + game::SE_DEAD, dead)) continue;
            if (dead || hp <= 0) { resetFired(bosses[i].id); continue; }
            if (hp > threshold) {
                resetFired(bosses[i].id);
                if (hp <= threshold + 8000) hot = true;
                continue;
            }
            hot = true;
            uint64_t nowT = GetTickCount64();
            Fired* fr = nullptr;
            for (int k = 0; k < nfired; k++) if (fired[k].bossId == bosses[i].id) fr = &fired[k];
            // Press at the threshold crossing. If the game ignored the press (out
            // of range / hero busy), retry fast while the boss is still alive and
            // in range of the threshold: every 120 ms (was 500 ms).
            bool need = !fr || hp < fr->hp || (nowT - fr->tick >= 120);
            if (!need) continue;
            // only press the key while BlueStacks (this process) is the focused window
            HWND fg = GetForegroundWindow();
            DWORD fpid = 0;
            if (fg) GetWindowThreadProcessId(fg, &fpid);
            if (fpid != GetCurrentProcessId()) {
                if (nowT - lastWarn >= 1000) {
                    lastWarn = nowT;
                    vmm::Log("retri: skip fire, BlueStacks is not the focused window");
                }
                continue;
            }
            if (nowT - lastGlobalFire < 100) continue;
            retri::PressRetriKey();
            lastGlobalFire = GetTickCount64();
            if (!fr && nfired < 4) {
                fired[nfired].bossId = bosses[i].id;
                fr = &fired[nfired];
                nfired++;
            }
            if (fr) { fr->hp = hp; fr->tick = lastGlobalFire; }
            g_retriLastFireTick.store(lastGlobalFire);
            g_retriLastBoss.store(bosses[i].id);
            g_retriLastHp.store(hp);
            g_retriLastVal.store(retriVal);
            vmm::LogF("retri: FIRED %s HP=%d retri=%d offset=%d",
                      bosses[i].id == 2002 ? "Lord" : "Turtle", hp, retriVal, g_set.retriOffset);
        }
        Sleep(nb > 0 ? (hot ? 1 : 4) : 20);
    }
    timeEndPeriod(1);
    return 0;
}

// ---------------------------------------------------------------- drawing helpers
static void DrawHpBar(ImDrawList* dl, float x0, float y0, float w, float h, float frac, ImU32 fill) {
    dl->AddRectFilled(ImVec2(x0 - 1.5f, y0 - 1.5f), ImVec2(x0 + w + 1.5f, y0 + h + 1.5f), IM_COL32(6, 10, 16, 230), 2.5f);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + w, y0 + h), IM_COL32(30, 41, 59, 230), 2.0f);
    if (frac > 0.0f) dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + w * frac, y0 + h), fill, 2.0f);
}

static void DrawNamePill(ImDrawList* dl, float cx, float bottomY, const char* text, ImU32 accent) {
    ImVec2 ts = ImGui::CalcTextSize(text);
    float px = 5.0f, py = 2.0f;
    ImVec2 tl(cx - ts.x * 0.5f - px, bottomY - ts.y - py * 2);
    ImVec2 br(cx + ts.x * 0.5f + px, bottomY);
    dl->AddRectFilled(tl, br, kPillBg, 4.0f);
    dl->AddRect(tl, br, accent | IM_COL32(0, 0, 0, 160), 4.0f);
    dl->AddText(ImVec2(tl.x + px, tl.y + py), kTextCol, text);
}

// ---------------------------------------------------------------- minimap overlay
// Faithful port of the C# MapCanvas overlay mode: the real in-game minimap sprite
// (minimap_bg.png) drawn at the exact screen rect of the in-game minimap, with
// hero portraits, tower/base/monster icons, creep dots and respawn timers.
static void DrawMinimap(const game::GameState& st, const ImVec2& ds) {
    if (!g_set.minimap || st.status != 2) return;
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    ImFont* font = ImGui::GetFont();

    // Overlay-mode fit (C#): 1920x1080 design screen -> map sprite rect.
    float kfx = ds.x / 1920.0f, kfy = ds.y / 1080.0f;
    float mapX = -9.71f * kfx, mapY = -7.94f * kfy;
    float mapW = 357.67f * kfx, mapH = 347.34f * kfy;
    float hs = g_set.iconScale / 1.6f;
    if (hs < 0.3f) hs = 0.3f; if (hs > 3.0f) hs = 3.0f;
    float iconK = (mapW / 212.0f) * hs;   // screen px per minimap design px (matches C# MapCanvas)
    bool flip = st.localCamp == 2;
    const double inv = 0.7071067811865475;

    auto W2M = [&](float wx, float wz) -> ImVec2 {
        double x = wx, z = wz;
        if (flip) { x = -x; z = -z; }
        double u = (x - z) * inv;
        double v = -(x + z) * inv;
        double dx = 104.56 + 2.776 * u;   // 212x206 minimap art design pixels
        double dy = 104.65 + 2.771 * v;
        return ImVec2(mapX + mapW * (float)(dx / 212.0), mapY + mapH * (float)(dy / 206.0));
    };

    dl->PushClipRect(ImVec2(mapX, mapY), ImVec2(mapX + mapW, mapY + mapH), true);
    if (g_texMinimap.srv)
        dl->AddImage((ImTextureID)(intptr_t)g_texMinimap.srv, ImVec2(mapX, mapY), ImVec2(mapX + mapW, mapY + mapH));

    auto drawIcon = [&](const char* name, ImVec2 c, float dwDesign, float dhDesign) {
        auto it = g_mapIcons.find(name);
        if (it == g_mapIcons.end() || !it->second.srv) return;
        const Tex& t = it->second;
        float maxW = dwDesign * iconK, maxH = dhDesign * iconK;
        float s = maxW / (float)t.w < maxH / (float)t.h ? maxW / (float)t.w : maxH / (float)t.h;
        float w = t.w * s, h = t.h * s;
        dl->AddImage((ImTextureID)(intptr_t)t.srv, ImVec2(c.x - w * 0.5f, c.y - h * 0.5f), ImVec2(c.x + w * 0.5f, c.y + h * 0.5f));
    };

    auto drawTimer = [&](ImVec2 p, const game::Entity& e, float dyDesign) {
        if (e.respawnRemainMs <= 0) return;
        int s = (e.respawnRemainMs + 999) / 1000;
        char txt[16];
        if (s >= 60) snprintf(txt, sizeof(txt), "%d:%02d", s / 60, s % 60);
        else snprintf(txt, sizeof(txt), "%d", s);
        float size = 8.5f * iconK > 7.0f * kfx ? 8.5f * iconK : 7.0f * kfx;
        ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0.0f, txt);
        ImVec2 c(p.x, p.y + dyDesign * iconK);
        dl->AddText(font, size, ImVec2(c.x - ts.x * 0.5f + 1.2f, c.y - ts.y * 0.5f + 1.2f), IM_COL32(8, 10, 14, 255), txt);
        dl->AddText(font, size, ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), IM_COL32(255, 224, 96, 255), txt);
    };

    auto drawStructure = [&](const game::Entity& e) {
        ImVec2 p = W2M(e.x, e.z);
        bool ally = e.camp == st.localCamp;
        bool dead = e.IsDead() || e.hp <= 0;
        if (e.entityType == 3)
            drawIcon(dead ? "Map_BaseOutline" : (ally ? "Map_MyBase" : "Map_EnemyBase"), p, 24.0f, 24.0f);
        else
            drawIcon(dead ? "Map_TowerOutline" : (ally ? "Map_MyTower" : "Map_EnemyTower"), p, 15.0f, 17.3f);
    };

    auto drawMonster = [&](const game::Entity& e) {
        if (fabsf(e.x) < 0.05f && fabsf(e.z) < 0.05f) return; // unspawned placeholder
        ImVec2 p = W2M(e.x, e.z);
        bool dead = e.IsDead() || e.hp <= 0;
        if (e.heroId == 2003) {
            drawIcon(dead ? "Map_Turtle02" : "Map_Turtle01", p, 20.8f, 16.7f);
            if (dead) drawTimer(p, e, 12.4f);
            return;
        }
        if (e.heroId == 2002 || e.IsBoss()) {
            bool big = !dead && e.hpMax >= 60000;
            const char* icon = dead ? "Map_Lord02" : (big ? "Map_Lord04" : (e.hpMax >= 45000 ? "Map_Lord03" : "Map_Lord01"));
            if (big) {
                drawIcon(icon, p, 26.6f, 29.0f);
                if (dead) drawTimer(p, e, 18.5f);
            } else {
                drawIcon(icon, p, 19.1f, 24.1f);
                if (dead) drawTimer(p, e, 16.0f);
            }
            return;
        }
        if (dead) return;
        if (e.heroId == 2012 || (e.heroId >= 2080 && e.heroId <= 2088)) return;
        const char* name = game::MonsterIconName(e.heroId);
        if (!name) name = "Map_Monster03";
        float bw;
        switch (e.heroId) {
        case 2004: case 2005: bw = 13.3f; break;
        case 2011: bw = 8.3f; break;
        case 2050: case 2051: case 2052: case 2053: bw = 7.1f; break;
        default: bw = 8.3f; break;
        }
        float bh = (e.heroId == 2004 || e.heroId == 2005) ? 14.8f : bw;
        drawIcon(name, p, bw, bh);
    };

    auto drawCreep = [&](ImVec2 p, bool ally) {
        float ro = 2.4f * iconK, ri = 1.7f * iconK;
        dl->AddCircleFilled(p, ro, ally ? IM_COL32(18, 62, 105, 255) : IM_COL32(92, 22, 24, 255), 12);
        dl->AddCircleFilled(p, ri, ally ? IM_COL32(90, 224, 255, 255) : IM_COL32(255, 82, 82, 255), 12);
    };

    auto drawHero = [&](const game::Entity& e, bool enemy) {
        ImVec2 p = W2M(e.x, e.z);
        bool dead = e.IsDead() || e.hp <= 0;
        if (dead) return;
        int hid = game::ResolveHeroId(e.heroId, e.showSkin);
        bool hasIcon = hid > 0 && g_texHeroes.srv != nullptr;
        float r = (hasIcon ? 8.5f : 7.6f) * iconK;

        ImU32 fill, stroke;
        if (e.IsSelf())      { fill = IM_COL32(5, 150, 105, 255);  stroke = IM_COL32(110, 240, 130, 255); }
        else if (enemy)      { fill = IM_COL32(220, 38, 38, 255);  stroke = IM_COL32(255, 90, 120, 255); }
        else                 { fill = IM_COL32(37, 99, 235, 255);  stroke = IM_COL32(90, 200, 240, 255); }
        float pen = (e.IsSelf() ? 2.8f : 2.6f) * kfx;

        if (e.IsSelf())
            dl->AddCircle(p, r + 2.4f * iconK, IM_COL32(255, 255, 255, 120), 24, 1.2f * kfx);

        if (hasIcon) {
            int col = hid % 12, row = hid / 12;
            float u0 = col / 12.0f, v0 = row / 12.0f, u1 = (col + 1) / 12.0f, v1 = (row + 1) / 12.0f;
            dl->AddImage((ImTextureID)(intptr_t)g_texHeroes.srv,
                         ImVec2(p.x - r, p.y - r), ImVec2(p.x + r, p.y + r),
                         ImVec2(u0, v0), ImVec2(u1, v1));
            dl->AddCircle(p, r, stroke, 24, pen);
        } else {
            dl->AddCircleFilled(p, r, fill, 24);
            dl->AddCircle(p, r, stroke, 24, pen);
            // short label inside marker (fallback when no portrait is known)
            const char* nm = game::HeroName(e.heroId, e.showSkin);
            char tag[8]; snprintf(tag, sizeof(tag), "%.4s", nm);
            float fs = 4.5f * iconK > 5.0f ? 4.5f * iconK : 5.0f;
            ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, tag);
            dl->AddText(font, fs, ImVec2(p.x - ts.x * 0.5f, p.y - ts.y * 0.5f), IM_COL32(241, 245, 249, 255), tag);
        }

        // hp bar under the marker
        if (e.hpMax > 0) {
            float bw = 19.0f * iconK;
            float bh = 2.6f * iconK > 2.5f * kfx ? 2.6f * iconK : 2.5f * kfx;
            float bx = p.x - bw * 0.5f, by = p.y + r + 2.2f * iconK;
            dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), IM_COL32(17, 24, 39, 255));
            dl->AddRect(ImVec2(bx, by), ImVec2(bx + bw, by + bh), IM_COL32(55, 65, 81, 255), 0.0f, 0, kfx > 1.0f ? kfx : 1.0f);
            float frac = (float)e.hp / (float)e.hpMax;
            if (frac < 0) frac = 0; if (frac > 1) frac = 1;
            if (frac > 0) {
                ImU32 hb = e.IsSelf() ? IM_COL32(52, 211, 153, 255)
                         : (enemy ? IM_COL32(239, 68, 68, 255) : IM_COL32(34, 197, 94, 255));
                dl->AddRectFilled(ImVec2(bx + 0.5f, by + 0.5f), ImVec2(bx + 0.5f + (bw - 1.0f) * frac, by + bh - 0.5f), hb);
            }
        }

        // level badge
        if (e.level > 0 && iconK > 0.9f) {
            char lvl[8]; snprintf(lvl, sizeof(lvl), "L%d", e.level);
            float fs = 5.2f * iconK > 7.0f ? 5.2f * iconK : 7.0f;
            dl->AddText(font, fs, ImVec2(p.x + r + 0.5f * iconK, p.y - r - 2.2f * iconK - fs),
                        enemy ? IM_COL32(254, 202, 202, 255) : IM_COL32(191, 219, 254, 255), lvl);
        }
    };

    // pass 1: structures, summons, soldiers, neutral monsters
    for (auto& e : st.ents) {
        if (e.IsPlayer()) continue;
        if (e.IsTower() || (e.IsBuilding() && (e.entityType == 3 || e.entityType == 4))) {
            drawStructure(e);
            continue;
        }
        bool boss = e.IsBoss() || e.heroId == 2002 || e.heroId == 2003;
        bool camp = game::IsCampMonsterId(e.heroId);
        bool dead = e.IsDead() || e.hp <= 0;
        if (!boss && dead) {
            if (camp && (fabsf(e.x) >= 0.05f || fabsf(e.z) >= 0.05f))
                drawTimer(W2M(e.x, e.z), e, 0.0f);
            continue;
        }
        if (fabsf(e.x) < 0.05f && fabsf(e.z) < 0.05f) continue;
        if (e.IsWildMonster() || e.camp < 0 || boss) {
            drawMonster(e);
        } else if (e.IsSoldier()) {
            if (g_set.minions) drawCreep(W2M(e.x, e.z), e.camp == st.localCamp);
        } else if (e.entityType == 6) {
            if (g_set.minions)
                drawIcon(e.camp == st.localCamp ? "Map_Trap01" : "Map_Trap02", W2M(e.x, e.z), 16.0f, 12.0f);
        }
    }

    // pass 2: heroes (allies, then enemies, self last)
    const game::Entity* self = nullptr;
    for (auto& e : st.ents) {
        if (!e.IsPlayer()) continue;
        if (e.IsSelf() || e.guid == st.localGuid) { self = &e; continue; }
        if (e.camp == st.localCamp) drawHero(e, false);
    }
    for (auto& e : st.ents) {
        if (!e.IsPlayer()) continue;
        if (e.IsSelf() || e.guid == st.localGuid) continue;
        if (e.camp != st.localCamp) drawHero(e, true);
    }
    if (self) drawHero(*self, false);

    dl->PopClipRect();
}

// ---------------------------------------------------------------- UI style
static const ImVec4 kAccent  = ImVec4(0.506f, 0.549f, 0.973f, 1.0f);  // indigo
static const ImVec4 kAccentD = ImVec4(0.72f, 0.75f, 1.0f, 1.0f);

static void ApplyTheme() {
    ImGui::StyleColorsDark();
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = 10.0f;
    s.ChildRounding = 8.0f;
    s.FrameRounding = 6.0f;
    s.GrabRounding = 6.0f;
    s.PopupRounding = 8.0f;
    s.ScrollbarRounding = 8.0f;
    s.WindowBorderSize = 1.0f;
    s.FrameBorderSize = 0.0f;
    s.WindowPadding = ImVec2(16, 14);
    s.FramePadding = ImVec2(10, 6);
    s.ItemSpacing = ImVec2(10, 5);
    s.ItemInnerSpacing = ImVec2(8, 5);
    s.GrabMinSize = 12.0f;
    ImVec4* c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.051f, 0.067f, 0.098f, 0.96f);
    c[ImGuiCol_Border] = ImVec4(0.18f, 0.23f, 0.32f, 0.90f);
    c[ImGuiCol_TitleBg] = ImVec4(0.06f, 0.08f, 0.12f, 1.0f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.07f, 0.09f, 0.14f, 1.0f);
    c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.06f, 0.08f, 0.12f, 1.0f);
    c[ImGuiCol_Text] = ImVec4(0.93f, 0.95f, 0.97f, 1.0f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.50f, 0.56f, 0.66f, 1.0f);
    c[ImGuiCol_FrameBg] = ImVec4(0.11f, 0.14f, 0.20f, 1.0f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.15f, 0.19f, 0.28f, 1.0f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.18f, 0.23f, 0.33f, 1.0f);
    c[ImGuiCol_SliderGrab] = kAccent;
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.64f, 0.67f, 1.0f, 1.0f);
    c[ImGuiCol_Button] = ImVec4(0.14f, 0.18f, 0.26f, 1.0f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.22f, 0.27f, 0.40f, 1.0f);
    c[ImGuiCol_ButtonActive] = kAccent;
    c[ImGuiCol_Separator] = ImVec4(0.18f, 0.23f, 0.32f, 0.70f);
    c[ImGuiCol_CheckMark] = kAccent;
}

// Section label + divider.
static void Section(const char* name) {
    ImGui::Spacing();
    ImGui::TextColored(kAccentD, "%s", name);
    ImGui::Separator();
    ImGui::Spacing();
}

// Clean toggle row: label on the left, pill switch on the right.
static bool ToggleSwitch(const char* label, bool* v) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;
    float h = 24.0f;
    ImGui::InvisibleButton(label, ImVec2(w, h));
    bool hover = ImGui::IsItemHovered();
    bool clicked = ImGui::IsItemClicked();
    if (clicked) *v = !*v;
    float sw = 36.0f, sh = 18.0f;
    ImVec2 tc(p.x + w - sw, p.y + (h - sh) * 0.5f);
    ImU32 track = *v ? IM_COL32(129, 140, 248, 255) : IM_COL32(42, 52, 70, 255);
    if (hover) track = *v ? IM_COL32(165, 174, 255, 255) : IM_COL32(58, 70, 92, 255);
    dl->AddRectFilled(tc, ImVec2(tc.x + sw, tc.y + sh), track, sh * 0.5f);
    float kx = *v ? tc.x + sw - sh * 0.5f : tc.x + sh * 0.5f;
    dl->AddCircleFilled(ImVec2(kx, tc.y + sh * 0.5f), sh * 0.5f - 2.5f, IM_COL32(248, 250, 252, 255), 24);
    dl->AddText(ImVec2(p.x + 2.0f, p.y + (h - ImGui::GetTextLineHeight()) * 0.5f),
                hover ? IM_COL32(248, 250, 252, 255) : IM_COL32(215, 222, 232, 255), label);
    return clicked;
}

static void SliderRow(const char* label, const char* id, float* v, float lo, float hi) {
    ImGui::Spacing();
    ImGui::TextDisabled("%s", label);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderFloat(id, v, lo, hi, "%.2f");
}

// ---------------------------------------------------------------- room names panel
static void DrawRoomPanel() {
    if (!g_set.roomNames || !g_set.roomShow) return;
    std::vector<room::Player> players;
    AcquireSRWLockShared(&g_roomLock);
    players = g_room.players;
    ReleaseSRWLockShared(&g_roomLock);
    if (players.empty()) return;

    int n1 = 0, n2 = 0;
    for (auto& p : players) { if (p.camp == 2) n2++; else n1++; }

    ImGui::SetNextWindowPos(ImVec2(396, 24), ImGuiCond_FirstUseEver);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14, 10));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.047f, 0.063f, 0.094f, 0.90f));
    if (ImGui::Begin("##roompanel", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing)) {
        if (ImGui::SmallButton(g_roomCollapsed ? "+" : "-")) g_roomCollapsed = !g_roomCollapsed;
        ImGui::SameLine(0, 4);
        if (ImGui::SmallButton("x")) g_set.roomShow = false;
        ImGui::SameLine(0, 10);
        ImGui::TextColored(kAccentD, "ROOM NAMES");
        ImGui::SameLine(0, 8);
        ImGui::TextDisabled("%d", (int)players.size());

        if (!g_roomCollapsed) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(0.38f, 0.65f, 0.98f, 1.0f), "YOUR TEAM");
            ImGui::SameLine(0, 8);
            ImGui::TextDisabled("%d", n1);
            for (auto& p : players) if (p.camp != 2) {
                ImGui::Bullet(); ImGui::SameLine(0, 6);
                ImGui::TextUnformatted(p.name.c_str());
            }
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(0.97f, 0.44f, 0.44f, 1.0f), "ENEMY TEAM");
            ImGui::SameLine(0, 8);
            ImGui::TextDisabled("%d", n2);
            for (auto& p : players) if (p.camp == 2) {
                ImGui::Bullet(); ImGui::SameLine(0, 6);
                ImGui::TextUnformatted(p.name.c_str());
            }
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

// ---------------------------------------------------------------- overlay frame
static void DrawOverlayFrame(const game::GameState& st, const ImVec2& ds) {
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    float kx = ds.x / 1920.0f, ky = ds.y / 1080.0f;

    // -------- ESP
    if (g_set.esp && st.HasCamera()) {
        // local player position for distance
        const game::Entity* self = nullptr;
        for (auto& e : st.ents) if (e.IsSelf()) { self = &e; break; }

        auto drawEntity = [&](const game::Entity& e, bool isHero) {
            if (e.IsDead() || e.hp <= 0) return;
            if (!isHero && fabsf(e.x) < 0.05f && fabsf(e.z) < 0.05f) return; // unspawned placeholder
            float worldH = 2.6f;
            if (isHero) worldH = 2.4f;
            else if (e.heroId == 2002) worldH = 4.6f;
            else if (e.heroId == 2003) worldH = 3.6f;
            float aspect = isHero ? 0.62f : (e.heroId == 2002 ? 0.85f : (e.heroId == 2003 ? 0.95f : 0.68f));

            float fx, fy, hx, hy;
            if (!st.TryProject(e.x, e.y, e.z, fx, fy)) return;
            if (!st.TryProject(e.x, e.y + worldH, e.z, hx, hy)) return;
            fx *= kx; fy *= ky; hx *= kx; hy *= ky;

            float bh = fy - hy;
            if (bh < 6.0f) return;
            float bw = bh * aspect;
            if (bw < 8.0f) bw = 8.0f;
            float boxL = fx - bw * 0.5f, boxR = fx + bw * 0.5f;
            float boxT = hy, boxB = hy + bh;
            if (boxR <= 0 || boxL >= ds.x || boxB <= 0 || boxT >= ds.y) return;

            ImU32 col;
            if (isHero) col = (e.camp == st.localCamp) ? kAllyCol : kEnemyCol;
            else if (e.IsTargetMonster()) col = kMonsterCol;
            else col = (e.camp == st.localCamp) ? kAllyCol : kEnemyCol;

            // subtle dark outline + accent stroke
            dl->AddRect(ImVec2(boxL, boxT), ImVec2(boxR, boxB), IM_COL32(0, 0, 0, 180), 3.0f, 0, 3.6f);
            dl->AddRect(ImVec2(boxL, boxT), ImVec2(boxR, boxB), col, 3.0f, 0, 1.6f);

            // name pill
            char name[96];
            const char* base;
            if (isHero) base = game::HeroName(e.heroId, e.showSkin);
            else if (e.IsTargetMonster()) base = game::MonsterName(e.heroId);
            else if (e.IsTower()) base = "Tower";
            else base = "Structure";
            if (isHero) {
                float dist = 0.0f;
                if (self) {
                    float dx = e.x - self->x, dz = e.z - self->z;
                    dist = sqrtf(dx * dx + dz * dz);
                }
                snprintf(name, sizeof(name), "%s Lv%d  %.0fm", base, e.level, dist);
            } else {
                snprintf(name, sizeof(name), "%s", base);
            }
            if (g_set.names) DrawNamePill(dl, fx, boxT - 4.0f, name, col);

            // hp bar under the box
            if (g_set.hpBars && e.hpMax > 0) {
                float frac = (float)e.hp / (float)e.hpMax;
                if (frac < 0) frac = 0; if (frac > 1) frac = 1;
                float barW = bw > 46.0f * kx ? bw : 46.0f * kx;
                float barH = 4.5f * ky > 4.0f ? 4.5f * ky : 4.0f;
                DrawHpBar(dl, fx - barW * 0.5f, boxB + 3.0f * ky, barW, barH, frac, col);
            }

            // enemy ULTIMATE cooldown only (slot 3): one big chip under the HP bar
            if (isHero && g_set.cds && e.cdCount > 0) {
                ImFont* cdf = ImGui::GetFont();
                uint64_t elapsed = GetTickCount64() - st.snapshotTick;
                const game::CdSlot* ult = nullptr;
                long long rem = 0;
                for (int i = 0; i < e.cdCount; i++) {
                    const game::CdSlot& c = e.cds[i];
                    if (c.slot != 3 || c.remainMs == 0) continue;
                    long long r = (long long)c.remainMs - (long long)elapsed;
                    if (r <= 0) continue;
                    ult = &c;
                    rem = r;
                    break;
                }
                if (ult) {
                    float fs = 17.0f * ky;
                    if (fs < 13.0f) fs = 13.0f;
                    int secs = (int)((rem + 999) / 1000);
                    char txt[24];
                    snprintf(txt, sizeof(txt), "ULT %ds", secs);
                    ImVec2 ts = cdf->CalcTextSizeA(fs, FLT_MAX, 0.0f, txt);
                    float rnd = 5.0f * ky;
                    float w = ts.x + 18.0f * ky;
                    float h = ts.y + 8.0f * ky;
                    float x0 = fx - w * 0.5f;
                    float y = boxB + 3.0f * ky;
                    if (g_set.hpBars && e.hpMax > 0) {
                        float barH = 4.5f * ky > 4.0f ? 4.5f * ky : 4.0f;
                        y += barH + 4.0f * ky;
                    }
                    uint32_t tot = ult->totalMs ? ult->totalMs : ult->remainMs;
                    float fill = tot > 0 ? (float)rem / (float)tot : 0.0f;
                    if (fill < 0.0f) fill = 0.0f;
                    if (fill > 1.0f) fill = 1.0f;
                    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + w, y + h), IM_COL32(8, 12, 18, 235), rnd);
                    if (fill > 0.0f)
                        dl->AddRectFilled(ImVec2(x0, y), ImVec2(x0 + w * fill, y + h), IM_COL32(217, 119, 6, 175), rnd);
                    float bw = 1.5f * ky > 1.0f ? 1.5f * ky : 1.0f;
                    dl->AddRect(ImVec2(x0, y), ImVec2(x0 + w, y + h), IM_COL32(253, 224, 71, 240), rnd, 0, bw);
                    ImVec2 tp(x0 + (w - ts.x) * 0.5f, y + (h - ts.y) * 0.5f);
                    dl->AddText(cdf, fs, ImVec2(tp.x + 1.5f, tp.y + 1.5f), IM_COL32(0, 0, 0, 230), txt);
                    dl->AddText(cdf, fs, tp, IM_COL32(255, 250, 230, 255), txt);
                }
            }
        };

        // pass 0: neutral objectives; pass 1: enemies on top (no allies, no towers)
        for (auto& e : st.ents) {
            if (g_set.monsters && e.IsTargetMonster()) drawEntity(e, false);
        }
        for (auto& e : st.ents) {
            if (!e.IsPlayer() || e.IsSelf() || e.guid == st.localGuid) continue;
            if (e.camp == st.localCamp) continue; // enemies only
            drawEntity(e, true);
        }
    }

    // -------- minimap (over the real in-game minimap)
    DrawMinimap(st, ds);

    // -------- room player names (match found / draft / loading)
    DrawRoomPanel();
}

// ---------------------------------------------------------------- menu
static void DrawMenu(const game::GameState& st) {
    ImGui::SetNextWindowPos(ImVec2(24, 24), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(340, 0), ImVec2(340, 4000));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16, 12));
    if (!ImGui::Begin("MLBB HOST", nullptr,
                      ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        ImGui::PopStyleVar();
        return;
    }
    ImGui::TextColored(kAccentD, "MLBB HOST");
    ImGui::SameLine(0, 12);
    ImGui::TextDisabled("INSERT menu  /  END exit");

    Section("VISUALS");
    ToggleSwitch("ESP boxes", &g_set.esp);
    ToggleSwitch("Show monsters (buff / Lord / Turtle)", &g_set.monsters);
    ToggleSwitch("Names + distance", &g_set.names);
    ToggleSwitch("HP bars", &g_set.hpBars);
    ToggleSwitch("Enemy ultimate cooldown (skill 3)", &g_set.cds);

    Section("MINIMAP");
    ToggleSwitch("Minimap overlay", &g_set.minimap);
    ToggleSwitch("Minions + traps", &g_set.minions);
    SliderRow("Icon size", "##iconscale", &g_set.iconScale, 0.5f, 3.0f);

    Section("ROOM NAMES");
    ToggleSwitch("Scan room names (lobby / loading)", &g_set.roomNames);
    ToggleSwitch("Show room names panel", &g_set.roomShow);

    Section("AUTO RETRIBUTION");
    ToggleSwitch("Auto Retribution (Lord / Turtle)", &g_set.retri);
    ToggleSwitch("Read retri damage from HUD", &g_set.retriHud);
    ImGui::Spacing();
    ImGui::TextDisabled("Retri damage (fallback)");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##retridmg", &g_set.retriDmg, 0, 5000, "%d");
    ImGui::TextDisabled("Early offset (HP)");
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::SliderInt("##retrioff", &g_set.retriOffset, -2000, 2000, "%d");
    {
        int hv = g_hudRetri.load();
        int rv = (g_set.retriHud && hv > 0) ? hv : g_set.retriDmg;
        ImGui::TextDisabled("Retri used: %d   |   HUD: %s", rv, hv > 0 ? "ok" : "--");
    }
    {
        uint64_t ft = g_retriLastFireTick.load();
        if (ft) {
            int bid = g_retriLastBoss.load();
            ImGui::TextDisabled("Last fire: %s HP %d  %.1fs ago",
                                bid == 2002 ? "Lord" : "Turtle", g_retriLastHp.load(),
                                (GetTickCount64() - ft) / 1000.0);
        }
    }
    ImGui::TextDisabled("Key K, sent only while BlueStacks is focused.");

    Section("ZOOM");
    ToggleSwitch("Zoom", &g_set.zoomOn);
    SliderRow("Zoom factor", "##zoom", &g_set.zoom, 1.0f, 1.5f);
    ImGui::TextDisabled("FOV %.1f  ->  %.1f", st.fov, st.fov * g_set.zoom);

    Section("STATUS");
    {
        ImVec4 sc = st.status == 2 ? ImVec4(0.20f, 0.83f, 0.60f, 1.0f)
                  : (st.status == 1 ? ImVec4(0.96f, 0.62f, 0.04f, 1.0f)
                                    : ImVec4(0.58f, 0.64f, 0.72f, 1.0f));
        ImGui::TextColored(sc, "*");
        ImGui::SameLine(0, 6);
        ImGui::Text("Game: %s", st.status == 2 ? "in match" : (st.status == 1 ? "lobby (no BattleManager)" : "not found"));
        int nroom = 0;
        {
            AcquireSRWLockShared(&g_roomLock);
            nroom = (int)g_room.players.size();
            ReleaseSRWLockShared(&g_roomLock);
        }
        ImGui::TextDisabled("Entities %d   |   Room players %d   |   %.0f FPS",
                            (int)st.ents.size(), nroom, ImGui::GetIO().Framerate);
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

// ---------------------------------------------------------------- main worker
static DWORD WINAPI MainThread(LPVOID param) {
    HMODULE hSelf = (HMODULE)param;
    char path[MAX_PATH];
    GetModuleFileNameA(hSelf, path, MAX_PATH);
    std::string p(path);
    size_t slash = p.find_last_of("\\/");
    std::string dir = (slash == std::string::npos) ? "." : p.substr(0, slash);

    g_assetsDir = dir + "\\assets";
    vmm::LogInit(dir);
    vmm::Log("==== mlbb_host starting ====");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    if (!vmm::InitVMM(dir)) { vmm::Log("VMM init failed - abort"); return 0; }

    // libcsharp base via ADB (retry while the game is starting)
    // One ADB / su call per try, at most one every 5 s while the game loads.
    for (int i = 0; i < 30 && !vmm::g_libcBase; i++) {
        if (vmm::PickDevice()) vmm::g_libcBase = vmm::FindLibcsharpBase();
        if (!vmm::g_libcBase) Sleep(5000);
    }
    if (!vmm::g_libcBase) { vmm::Log("libcsharp base not found - abort"); return 0; }
    vmm::LogF("libcsharp.so base = 0x%llx", (unsigned long long)vmm::g_libcBase);

    // overlay window
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hSelf;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = kOverlayClass;
    RegisterClassExW(&wc);

    g_overlay = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
        kOverlayClass, L"mlbb_host", WS_POPUP, 0, 0, 640, 480,
        nullptr, nullptr, hSelf, nullptr);
    if (!g_overlay) { vmm::Log("overlay window creation failed"); return 0; }

    MARGINS margins = { -1 };
    DwmExtendFrameIntoClientArea(g_overlay, &margins);
    SetLayeredWindowAttributes(g_overlay, RGB(0, 0, 0), 255, LWA_ALPHA);

    if (!CreateDeviceD3D(g_overlay)) { vmm::Log("D3D11 init failed"); DestroyWindow(g_overlay); return 0; }
    LoadAllAssets();
    g_retriTplOk = g_retriTpl.Load(g_assetsDir + "\\retri");
    if (!g_retriTplOk) vmm::Log("retri: templates missing in assets\\retri - HUD read disabled");
    else vmm::Log("retri: HUD templates loaded");
    ShowWindow(g_overlay, SW_SHOW);
    UpdateWindow(g_overlay);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // Font with fallbacks so player names in other scripts (Cyrillic, Greek, CJK,
    // symbols, fullwidth) draw as real glyphs instead of '?'.
    {
        // All BMP code points (scripts + symbols) plus math letters and emoji.
        // Fonts only supply the glyphs they have; unifont.otf is the catch-all.
        static const ImWchar allBmpRanges[] = {
            0x0020, 0xFFFD,
            0x1D400, 0x1D7FF,   // math letters (𝗗𝗨𝗞𝗘)
            0x1F100, 0x1F1FF,   // circled/squared letters (🅐), flags
            0x1F300, 0x1FAFF,   // emoji (drawn monochrome)
            0
        };
        static ImVector<ImWchar> glyphRanges;
        ImFontGlyphRangesBuilder b;
        b.AddRanges(allBmpRanges);
        b.BuildRanges(&glyphRanges);
        // Bundled fallback fonts live in assets\fonts; Windows fonts are the second source.
        std::string fontDirs[2] = { g_assetsDir + "\\fonts\\", "C:\\Windows\\Fonts\\" };
        bool haveBase = false;
        auto addFont = [&](const char* file) -> bool {
            std::string path;
            for (int i = 0; i < 2 && path.empty(); i++) {
                std::string p = fontDirs[i] + file;
                if (GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES) path = p;
            }
            if (path.empty()) return false;
            ImFontConfig cfg;
            cfg.MergeMode = haveBase;
            if (io.Fonts->AddFontFromFileTTF(path.c_str(), 16.0f, &cfg, glyphRanges.Data)) { haveBase = true; return true; }
            return false;
        };
        addFont("segoeui.ttf");
        addFont("seguisym.ttf");
        addFont("msyh.ttc");
        addFont("malgun.ttf");
        addFont("YuGothR.ttc");
        addFont("LeelawUI.ttf");
        // bundled wide-coverage fallbacks
        addFont("DejaVuSans.ttf");
        addFont("FreeSans.ttf");
        addFont("FreeSerif.ttf");
        addFont("NotoSans.ttf");
        addFont("NotoSansMath-Regular.ttf");
        addFont("NotoSansSymbols.ttf");
        addFont("NotoSansSymbols2-Regular.ttf");
        addFont("NotoSansArabic.ttf");
        addFont("NotoSansHebrew.ttf");
        addFont("NotoSansDevanagari.ttf");
        addFont("NotoSansThai.ttf");
        addFont("NotoSansKhmer.ttf");
        addFont("NotoSansBalinese.ttf");
        addFont("NotoSansSundanese.ttf");
        addFont("NotoSansTaiLe.ttf");
        addFont("NotoEmoji.ttf");
        if (!addFont("unifont.otf")) vmm::Log("font: unifont.otf not loaded");
        g_nameAtlas = io.Fonts;
    }
    ApplyTheme();
    ImGui_ImplWin32_Init(g_overlay);
    ImGui_ImplDX11_Init(g_dev, g_ctx);

    g_running = true;
    HANDLE hReader = CreateThread(nullptr, 0, ReaderThread, nullptr, 0, nullptr);
    HANDLE hRoom = CreateThread(nullptr, 0, RoomThread, nullptr, 0, nullptr);
    HANDLE hRetri = CreateThread(nullptr, 0, RetriThread, nullptr, 0, nullptr);

    HWND renderWnd = nullptr;
    DWORD lastFind = 0;
    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;

        // keep the overlay glued to the BlueStacks render window
        DWORD now = GetTickCount();
        if (!renderWnd || !IsWindow(renderWnd) || now - lastFind > 1000) {
            renderWnd = FindRenderWindow();
            lastFind = now;
        }
        if (renderWnd) {
            RECT wr, orc;
            GetWindowRect(renderWnd, &wr);
            GetWindowRect(g_overlay, &orc);
            if (wr.left != orc.left || wr.top != orc.top ||
                (wr.right - wr.left) != (orc.right - orc.left) ||
                (wr.bottom - wr.top) != (orc.bottom - orc.top)) {
                MoveWindow(g_overlay, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, FALSE);
            }
        }

        if (GetAsyncKeyState(VK_INSERT) & 1) {
            g_menuOpen = !g_menuOpen;
            SetClickThrough(!g_menuOpen);
        }
        if (GetAsyncKeyState(VK_END) & 1) {
            done = true;
            break;
        }

        if (g_resizeW != 0 && g_resizeH != 0) {
            CleanupRenderTarget();
            g_swap->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
            g_resizeW = g_resizeH = 0;
            CreateRenderTarget();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        game::GameState snap;
        AcquireSRWLockShared(&g_lock);
        snap = g_state;
        ReleaseSRWLockShared(&g_lock);

        io.MouseDrawCursor = g_menuOpen;
        if (g_menuOpen) DrawMenu(snap);
        DrawOverlayFrame(snap, io.DisplaySize);

        ImGui::Render();
        const float clear[4] = { 0, 0, 0, 0 };
        g_ctx->OMSetRenderTargets(1, &g_rtv, nullptr);
        g_ctx->ClearRenderTargetView(g_rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        g_swap->Present(1, 0);
    }

    g_running = false;
    if (hRetri) { WaitForSingleObject(hRetri, 5000); CloseHandle(hRetri); }
    if (hRoom) { WaitForSingleObject(hRoom, 5000); CloseHandle(hRoom); }
    if (hReader) { WaitForSingleObject(hReader, 5000); CloseHandle(hReader); }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    DestroyWindow(g_overlay);
    UnregisterClassW(kOverlayClass, hSelf);
    CoUninitialize();
    vmm::Log("==== mlbb_host stopped ====");
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
        CreateThread(nullptr, 0, MainThread, (LPVOID)hModule, 0, nullptr);
    }
    return TRUE;
}
