// fcfix.dll - loaded into focom.exe by FCLauncher.
//
//  * Widescreen (hor+): widens the engine's stage cameras and squeezes the 2D layer; see
//    the "Widescreen" and "Game code" sections. Settings: [Widescreen] in fclauncher.ini.
//  * Headless testing (FCFIX_HEADLESS=1, set by FCLauncher --headless): keeps the game
//    running on a hidden desktop, mutes it, feeds scripted input (FCFIX_INPUT) and saves
//    screenshots (FCFIX_SHOT_FRAMES).
//  * Diagnostics in fcfix.log: display modes, surfaces, transforms, draw statistics.
//
// Hooks are plain vtable / import-table patches, so no third-party hooking library is needed.
// Game-code addresses are for focom.exe 1.1 only and are checked before patching.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define DIRECT3D_VERSION 0x0700
#include <windows.h>
#include <mmsystem.h>
#define DIRECTINPUT_VERSION 0x0700
#include <ddraw.h>
#include <d3d.h>
#include <dinput.h>
#include <dsound.h>
#include <dxgi1_5.h>
#include <d3d11.h>
#include <wincodec.h>

#include <intrin.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

// ---------------------------------------------------------------------------------------
// Logging

CRITICAL_SECTION g_logLock;
FILE* g_log = nullptr;

void Log(const char* fmt, ...) {
    if (!g_log) return;
    EnterCriticalSection(&g_logLock);
    DWORD t = GetTickCount();
    fprintf(g_log, "[%7lu.%03lu] ", t / 1000 % 10000000, t % 1000);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputs("\n", g_log);
    fflush(g_log);
    LeaveCriticalSection(&g_logLock);
}

std::string Narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_ACP, 0, w.c_str(), -1, &s[0], n, nullptr, nullptr);
    return s;
}

// Display state shared by several hooks; see the "Display" section.
bool g_manageWindow = false;       // fcfix owns the game window (dgVoodoo runs windowed)
bool g_freeCursor = false;         // non-exclusive mouse; game cursor follows the Windows one
bool g_pauseInBackground = true;   // freeze the game while its window isn't in front
volatile bool g_paused = false;    // currently frozen
volatile DWORD g_testBlurUntil;    // headless tests: pretend to be in the background until then
void MaybePauseInBackground();     // called from the game's message loop
bool g_audioLog = false;           // FCFIX_AUDIO_LOG=1: log sounds and music streaming
void ReportMusicStreams();
void PauseMusic(bool pause);       // stop/restart the game's looping music buffers
void PinGameThread(const char* what);  // keep a game thread on the game's core mask
void HookDgVoodoo(HMODULE ddraw);
void RequestWindowMode();          // re-apply fcfix's window mode soon (after the game/dgVoodoo resize it)

// Rate limiter: true for the first `limit` calls with this key.
bool Budget(const char* key, int limit) {
    static std::map<const char*, int> counts;
    return ++counts[key] <= limit;
}

// ---------------------------------------------------------------------------------------
// Patching helpers

void PatchPointer(void** slot, void* value) {
    DWORD old;
    VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
    *slot = value;
    VirtualProtect(slot, sizeof(void*), old, &old);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
}

// Replaces vtable entry `index` of `obj` (once per vtable) and returns the original.
template <typename Fn>
void HookVtable(void* obj, int index, Fn hook, Fn& original) {
    void** vtbl = *reinterpret_cast<void***>(obj);
    if (vtbl[index] == reinterpret_cast<void*>(hook)) return;  // already hooked
    original = reinterpret_cast<Fn>(vtbl[index]);
    PatchPointer(&vtbl[index], reinterpret_cast<void*>(hook));
}

// Patches `module`'s import of `dll!func`. Returns the original or nullptr.
void* HookImportIn(HMODULE module, const char* dll, const char* func, void* hook) {
    auto base = reinterpret_cast<BYTE*>(module);
    if (!base) return nullptr;
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    DWORD imageSize = nt->OptionalHeader.SizeOfImage;
    auto inImage = [&](DWORD rva) { return rva && rva < imageSize; };
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!inImage(dir.VirtualAddress)) return nullptr;
    // Bounded walk: packed modules can have unusual import tables.
    int descriptors = 0;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name && descriptors < 256; ++imp, ++descriptors) {
        if (!inImage(imp->Name) || !inImage(imp->FirstThunk)) break;
        if (_stricmp(reinterpret_cast<char*>(base + imp->Name), dll) != 0) continue;
        if (!inImage(imp->OriginalFirstThunk)) return nullptr;  // no name table to match against
        auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto addrs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (int n = 0; names->u1.AddressOfData && n < 4096; ++names, ++addrs, ++n) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (!inImage((DWORD)names->u1.AddressOfData)) break;
            auto byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (strcmp(reinterpret_cast<char*>(byName->Name), func) != 0) continue;
            void* original = reinterpret_cast<void*>(addrs->u1.Function);
            PatchPointer(reinterpret_cast<void**>(&addrs->u1.Function), hook);
            return original;
        }
    }
    return nullptr;
}

// Patches the game's (main module's) import of `dll!func`.
void* HookImport(const char* dll, const char* func, void* hook) {
    return HookImportIn(GetModuleHandleW(nullptr), dll, func, hook);
}

// ---------------------------------------------------------------------------------------
// Direct3D 7 device

using SetTransform_t = HRESULT(WINAPI*)(IDirect3DDevice7*, D3DTRANSFORMSTATETYPE, LPD3DMATRIX);
using SetViewport_t = HRESULT(WINAPI*)(IDirect3DDevice7*, LPD3DVIEWPORT7);
using EndScene_t = HRESULT(WINAPI*)(IDirect3DDevice7*);
using DrawPrimitive_t = HRESULT(WINAPI*)(IDirect3DDevice7*, D3DPRIMITIVETYPE, DWORD, LPVOID, DWORD, DWORD);
using DrawIndexedPrimitive_t = HRESULT(WINAPI*)(IDirect3DDevice7*, D3DPRIMITIVETYPE, DWORD, LPVOID, DWORD, LPWORD, DWORD, DWORD);
using DrawPrimitiveStrided_t = HRESULT(WINAPI*)(IDirect3DDevice7*, D3DPRIMITIVETYPE, DWORD, LPD3DDRAWPRIMITIVESTRIDEDDATA, DWORD, DWORD);
using DrawIndexedPrimitiveStrided_t = HRESULT(WINAPI*)(IDirect3DDevice7*, D3DPRIMITIVETYPE, DWORD, LPD3DDRAWPRIMITIVESTRIDEDDATA, DWORD, LPWORD, DWORD, DWORD);
using DrawPrimitiveVB_t = HRESULT(WINAPI*)(IDirect3DDevice7*, D3DPRIMITIVETYPE, LPDIRECT3DVERTEXBUFFER7, DWORD, DWORD, DWORD);
using DrawIndexedPrimitiveVB_t = HRESULT(WINAPI*)(IDirect3DDevice7*, D3DPRIMITIVETYPE, LPDIRECT3DVERTEXBUFFER7, DWORD, DWORD, LPWORD, DWORD, DWORD);

SetTransform_t oSetTransform;
SetViewport_t oSetViewport;
using ClipStatus_t = HRESULT(WINAPI*)(IDirect3DDevice7*, LPD3DCLIPSTATUS);
ClipStatus_t oSetClipStatus, oGetClipStatus;
EndScene_t oEndScene;
DrawPrimitive_t oDrawPrimitive;
DrawIndexedPrimitive_t oDrawIndexedPrimitive;
DrawPrimitiveStrided_t oDrawPrimitiveStrided;
DrawIndexedPrimitiveStrided_t oDrawIndexedPrimitiveStrided;
DrawPrimitiveVB_t oDrawPrimitiveVB;
DrawIndexedPrimitiveVB_t oDrawIndexedPrimitiveVB;

// Per-interval draw statistics, keyed by "call kind | FVF".
std::map<unsigned long long, unsigned> g_drawStats;
unsigned g_frames = 0;
D3DMATRIX g_lastProj = {};  // the game's own (unmodified) matrices
D3DMATRIX g_lastWorld = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
D3DMATRIX g_lastView = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
D3DVIEWPORT7 g_lastVp = {};
volatile LONG g_drawLogRequest = 0;  // "drawlog" test step: log every draw of the next frame
bool g_drawLogActive = false;
unsigned g_drawLogIndex = 0;

void CountDraw(int kind, DWORD fvf, DWORD verts) {
    g_drawStats[((unsigned long long)kind << 32) | fvf] += verts;
}

const char* kDrawKind[] = {"DP", "DIP", "DPStrided", "DIPStrided", "DPVB", "DIPVB"};

// ---- Widescreen ----------------------------------------------------------------------
// The game keeps rendering 640x480 (or its own mode); dgVoodoo stretches that frame to the
// wide display, so every pixel ends up 1/k wider than tall, k = (4/3) / aspect.
//  * 3D: the stage camera's horizontal FOV is widened by 1/k inside the engine, so its
//    culling and mouse picking see the wider view too; the projection's vertical scale
//    (which the engine derives from the horizontal FOV) is put back to the original.
//  * 2D (HUD, menus, cursor): orthographic projections are squeezed by k about the centre,
//    so they show as a centred 4:3 panel with correct proportions.
float g_wideScale = 1.0f;  // k; 1 = off
bool g_wideHud = true;     // squeeze the 2D layer now (false: stretch it across the screen)
bool g_inWideCamera = false;  // set while a widened camera builds its projection

// ---- Compact HUD ([Widescreen] Hud=compact) ----
// Menus: the 2D layer is squeezed into a centred 4:3 picture (as Hud=center).
// Missions: the world fills the screen and the HUD band (the bottom 168 rows of the game's
// 640x480 screen, plus the MAP/SCORE tabs) is cut into blocks that are drawn at their true
// shape, scaled by HudScale and pinned to the bottom corners. Every 2D / HUD-3D draw is
// drawn once per "pass": the pass's viewport is the block's new place on screen (it clips
// everything else away) and the projection maps the block's old area onto it. Works on any
// draw, including the HUD frame, which is one mesh in an unreadable vertex buffer. The free
// cursor maps the Windows cursor back to the block's old area, so the game's own hit tests
// keep working; the cursor sprite is moved to sit under the Windows cursor.
enum HudMode { kHudCenter, kHudCompact };
HudMode g_hudMode = kHudCompact;
float g_hudScale = 0.75f;
bool g_missionMode = false;  // the previous frame drew the world: this frame uses the mission layout
bool g_worldSeen = false;    // this frame has drawn the world so far
bool g_hudSeen = false;      // this frame has drawn the mission HUD's panel texture
// The mission HUD's panel art (radar, middle column, command bar, unit list): content hashes
// of its 256x256 texture (Imperial, Rebel), as in the texture dump's file names. Its
// presence = mission layout (menus can have a 3D background too).
bool IsHudPanelTexture(unsigned long long h) { return h == 0x8a5e25cd709d3119ull || h == 0xe27364efb598b728ull; }
enum ProjKind { kProjFlat, kProjWorld, kProjHud3D };
ProjKind g_projKind = kProjFlat;  // what the current projection draws
D3DMATRIX g_devProj = {};         // the projection actually set on the device
DWORD g_screenW = 640, g_screenH = 480;  // the game's render target

struct HudPass {
    float sx0, sy0, sx1, sy1;  // source area, 0..1 of the game screen
    float dx0, dy0, dx1, dy1;  // where it is drawn
};
// The engine draws (and clips, culls and picks) the world only above its HUD band. That
// area is stretched to the full screen height, and the world camera's vertical view is
// enlarged by the same factor (WorldVStretch) so nothing looks squashed.
// HUD blocks: the band plus the strip above it (MAP/SCORE tabs, command tooltips).
std::vector<HudPass> g_worldPasses;  // 3D world draws
std::vector<HudPass> g_hudPasses;    // 2D / HUD 3D: [0] world area for unknown boxes, [1] for known ones, then the blocks
const size_t kWorldAreaPasses = 2;
const float kBandTop = 312.0f / 480, kTabTop = 294.0f / 480;
// Mission overlays (objectives, pause frame, slide-in panels): a 3D panel drawn with an
// identity view in a world stage, plus its 2D text and buttons above the HUD band. While one
// is up, they are drawn as in the menus: the game's screen above the band as a centred 4:3
// picture at its true shape. (2D of unknown extent only down to the tab strip: below that
// is the HUD's, which the blocks draw.)
HudPass g_overlayPass, g_overlayPassTop;
bool g_overlaySeen = false;    // this frame drew an overlay panel so far
bool g_overlayActive = false;  // an overlay is up (seen this frame or the last)
float WorldVStretch();

void BuildHudLayout() {
    const float k = g_wideScale, s = g_hudScale, e = WorldVStretch();
    g_overlayPass = {0, 0, 1, kBandTop, 0.5f - k / 2, 0, 0.5f + k / 2, kBandTop};
    g_overlayPassTop = {0, 0, 1, kTabTop, 0.5f - k / 2, 0, 0.5f + k / 2, kTabTop};
    g_worldPasses.clear();
    g_hudPasses.clear();
    g_worldPasses.push_back({0, 0, 1, e > 1 ? kBandTop : 1, 0, 0, 1, 1});
    // A draw of unknown extent may reach into the strip: there it belongs to the blocks.
    g_hudPasses.push_back({0, 0, 1, kTabTop, 0, 0, 1, kTabTop * e});
    // A draw of known extent is placed by its centre (a unit's label low in the view).
    g_hudPasses.push_back({0, 0, 1, kBandTop, 0, 0, 1, kBandTop * e});
    const float split = 274.0f / 640, blockH = (1 - kTabTop) * s;
    const float lw = split * s * k, rw = (1 - split) * s * k;
    g_hudPasses.push_back({0, kTabTop, split, 1, 0, 1 - blockH, lw, 1});      // MAP tab, radar, middle column
    g_hudPasses.push_back({split, kTabTop, 1, 1, 1 - rw, 1 - blockH, 1, 1});  // tooltips, SCORE tab, command bar, unit list
}

bool CompactHudActive() { return g_hudMode == kHudCompact && g_wideScale != 1.0f; }
bool g_worldStretch = true;  // FCFIX_WORLD_STRETCH=0: compact HUD blocks only (test switch)
float WorldVStretch() { return CompactHudActive() && g_worldStretch ? 1 / kBandTop : 1.0f; }

// Where the game cursor must be for a Windows cursor at (u, v) (0..1 of the picture).
// Sets *dead when it is over the freed part of the HUD band, where the game would still
// see its HUD: the cursor is parked on a harmless HUD spot and clicks are dropped.
bool g_cursorDead = false;
void HudMapCursor(float& u, float& v, bool* dead) {
    *dead = false;
    if (!CompactHudActive()) return;
    if (!g_missionMode) {
        u = std::max(0.0f, std::min(1.0f, 0.5f + (u - 0.5f) / g_wideScale));
        return;
    }
    for (size_t i = kWorldAreaPasses; i < g_hudPasses.size(); ++i) {
        const HudPass& p = g_hudPasses[i];
        if (u >= p.dx0 && u < p.dx1 && v >= p.dy0 && v < p.dy1) {
            u = p.sx0 + (u - p.dx0) / (p.dx1 - p.dx0) * (p.sx1 - p.sx0);
            v = p.sy0 + (v - p.dy0) / (p.dy1 - p.dy0) * (p.sy1 - p.sy0);
            return;
        }
    }
    // An overlay is drawn as the centred 4:3 picture (as the menus).
    if (g_overlayActive) {
        u = std::max(0.0f, std::min(1.0f, 0.5f + (u - 0.5f) / g_wideScale));
        return;
    }
    // The world: the engine's view ends at the band. The bottom screen edge still means the
    // bottom of the game screen, so pushing the mouse down there scrolls as before.
    if (WorldVStretch() > 1) v = v >= 1 - 2.0f / 480 ? 1.0f : v * kBandTop;
}

// Projection that draws pixel (x, y) of viewport V at (Ax*x + Bx, Ay*y + By) inside
// viewport Vn (clip-space post-transform, so it works for 2D and 3D projections alike).
D3DMATRIX RemapProjection(const D3DMATRIX& P, const D3DVIEWPORT7& V, const D3DVIEWPORT7& Vn, float Ax, float Bx,
                          float Ay, float By) {
    float ax = Ax * V.dwWidth / Vn.dwWidth;
    float bx = 2 * (Ax * V.dwX + Ax * V.dwWidth / 2.0f + Bx - Vn.dwX) / Vn.dwWidth - 1;
    float ay = Ay * V.dwHeight / Vn.dwHeight;
    float by = 1 - 2 * (Ay * V.dwY + Ay * V.dwHeight / 2.0f + By - Vn.dwY) / Vn.dwHeight;
    D3DMATRIX r = P;
    r._11 = P._11 * ax + P._14 * bx;
    r._21 = P._21 * ax + P._24 * bx;
    r._31 = P._31 * ax + P._34 * bx;
    r._41 = P._41 * ax + P._44 * bx;
    r._12 = P._12 * ay + P._14 * by;
    r._22 = P._22 * ay + P._24 * by;
    r._32 = P._32 * ay + P._34 * by;
    r._42 = P._42 * ay + P._44 * by;
    return r;
}

struct Box {
    float x0, y0, x1, y1;  // game screen pixels
    bool known;
};

// The game cursor (0..1) and the Windows cursor it should be drawn under, for the sprite move.
float g_gameCursorU = -1, g_gameCursorV, g_osCursorU, g_osCursorV;

// A 3D draw in one of the world stages (thick depth slices), whichever camera it uses.
bool IsWorldDraw() { return g_projKind != kProjFlat && g_lastVp.dvMaxZ - g_lastVp.dvMinZ > 0.1f; }
extern bool g_measuring;
extern bool g_widenNear;
bool IdentityView();

template <class F>
HRESULT DrawHudPasses(IDirect3DDevice7* d, const Box& b, F draw) {
    const D3DVIEWPORT7 V = g_lastVp;
    const float W = (float)g_screenW, H = (float)g_screenH;
    const D3DMATRIX P0 = g_devProj;  // what the device has; restored at the end
    D3DMATRIX P = P0;
    // A mission overlay's 3D panel (objectives, pause frame, slide-in panels) in a widened
    // stage: the game's original projection, drawn into the centred 4:3 picture (parked
    // panels stay outside it).
    // (The sky also has an identity view, in the far slice from ~0.98.)
    static int overlayTest = [] { char s[8]; return GetEnvironmentVariableA("FCFIX_OVERLAY", s, sizeof(s)) ? atoi(s) : 1; }();
    const bool overlay3D = overlayTest && g_widenNear && g_projKind == kProjWorld && V.dvMinZ < 0.5f && IdentityView();
    const bool world = IsWorldDraw() && !overlay3D;
    if (overlay3D) {
        P._11 /= g_wideScale, P._21 /= g_wideScale, P._31 /= g_wideScale, P._41 /= g_wideScale;
        if (!g_overlaySeen && !g_overlayActive && Budget("overlay", 20)) Log("Compact HUD: overlay panel up");
        g_overlaySeen = g_overlayActive = overlayTest != 2;  // (FCFIX_OVERLAY=2 test: 2D as before)
    }
    if (world && WorldVStretch() > 1) {
        // The taller world view: scale clip-space y (the pass then stretches it back).
        const float e = WorldVStretch();
        P._12 /= e, P._22 /= e, P._32 /= e, P._42 /= e;
    }
    if (world && g_measuring) {
        // The game measures this draw's screen box (clip-status extents) for hover and
        // picking. Measure it in the game's own screen (taller view, no stretch) with an
        // invisible copy, then draw it for real and put the measurement back.
        DWORD blend, src, dst, zwrite;
        d->GetRenderState(D3DRENDERSTATE_ALPHABLENDENABLE, &blend);
        d->GetRenderState(D3DRENDERSTATE_SRCBLEND, &src);
        d->GetRenderState(D3DRENDERSTATE_DESTBLEND, &dst);
        d->GetRenderState(D3DRENDERSTATE_ZWRITEENABLE, &zwrite);
        d->SetRenderState(D3DRENDERSTATE_ALPHABLENDENABLE, TRUE);
        d->SetRenderState(D3DRENDERSTATE_SRCBLEND, D3DBLEND_ZERO);
        d->SetRenderState(D3DRENDERSTATE_DESTBLEND, D3DBLEND_ONE);
        d->SetRenderState(D3DRENDERSTATE_ZWRITEENABLE, FALSE);
        oSetTransform(d, D3DTRANSFORMSTATE_PROJECTION, &P);
        HRESULT hr = draw();
        d->SetRenderState(D3DRENDERSTATE_ALPHABLENDENABLE, blend);
        d->SetRenderState(D3DRENDERSTATE_SRCBLEND, src);
        d->SetRenderState(D3DRENDERSTATE_DESTBLEND, dst);
        d->SetRenderState(D3DRENDERSTATE_ZWRITEENABLE, zwrite);
        D3DCLIPSTATUS cs = {};
        oGetClipStatus(d, &cs);
        g_measuring = false;  // (no recursion into this branch)
        DrawHudPasses(d, b, draw);
        g_measuring = true;
        oSetClipStatus(d, &cs);
        oSetTransform(d, D3DTRANSFORMSTATE_PROJECTION, const_cast<D3DMATRIX*>(&P0));
        return hr;
    }
    // The cursor sprite: small, centred on the game cursor. Draw it under the Windows cursor.
    if (b.known && g_projKind == kProjFlat && g_gameCursorU >= 0 && b.x1 - b.x0 < 64 && b.y1 - b.y0 < 64 &&
        fabsf((b.x0 + b.x1) / 2 - g_gameCursorU * W) < 3 && fabsf((b.y0 + b.y1) / 2 - g_gameCursorV * H) < 3) {
        D3DVIEWPORT7 full = V;
        full.dwX = 0, full.dwY = 0, full.dwWidth = g_screenW, full.dwHeight = g_screenH;
        D3DMATRIX m = RemapProjection(P, V, full, 1, (g_osCursorU - g_gameCursorU) * W, 1, (g_osCursorV - g_gameCursorV) * H);
        oSetViewport(d, &full);
        oSetTransform(d, D3DTRANSFORMSTATE_PROJECTION, &m);
        HRESULT hr = draw();
        oSetViewport(d, const_cast<D3DVIEWPORT7*>(&V));
        oSetTransform(d, D3DTRANSFORMSTATE_PROJECTION, const_cast<D3DMATRIX*>(&P0));
        return hr;
    }
    HRESULT hr = D3D_OK;
    bool changed = false;
    const bool useBox = b.known && !world;  // (the box was measured without the taller view)
    // Which passes: the world's; a known 2D box goes to the one block (or the world area)
    // holding its centre; anything else to the world area above the strip and all blocks.
    std::vector<const HudPass*> passes;
    if (overlay3D) {
        passes.push_back(&g_overlayPass);
    } else if (world) {
        for (const HudPass& p : g_worldPasses) passes.push_back(&p);
    } else if (useBox) {
        // Centre in a block: every block the box touches (the band's backdrop spans both).
        float cu = (b.x0 + b.x1) / 2 / W, cv = (b.y0 + b.y1) / 2 / H;
        bool inBlock = false;
        for (size_t i = kWorldAreaPasses; i < g_hudPasses.size(); ++i) {
            const HudPass& p = g_hudPasses[i];
            if (cu >= p.sx0 && cu < p.sx1 && cv >= p.sy0 && cv < p.sy1) inBlock = true;
        }
        if (inBlock) {
            for (size_t i = kWorldAreaPasses; i < g_hudPasses.size(); ++i) passes.push_back(&g_hudPasses[i]);
        } else {
            passes.push_back(g_overlayActive && V.dvMinZ < 0.5f ? &g_overlayPass : &g_hudPasses[1]);
        }
    } else {
        // (The sky is in a thin far slice, ~0.99: it stays with the world.)
        passes.push_back(g_overlayActive && V.dvMinZ < 0.5f ? &g_overlayPassTop : &g_hudPasses[0]);
        for (size_t i = kWorldAreaPasses; i < g_hudPasses.size(); ++i) passes.push_back(&g_hudPasses[i]);
    }
    for (const HudPass* pp : passes) {
        const HudPass& p = *pp;
        float sx0 = p.sx0 * W, sy0 = p.sy0 * H, sx1 = p.sx1 * W, sy1 = p.sy1 * H;
        // What of this draw can land in the pass: its box (if known) within its viewport.
        float cx0 = std::max(sx0, (float)V.dwX), cy0 = std::max(sy0, (float)V.dwY);
        float cx1 = std::min(sx1, (float)(V.dwX + V.dwWidth)), cy1 = std::min(sy1, (float)(V.dwY + V.dwHeight));
        if (useBox) cx0 = std::max(cx0, b.x0), cy0 = std::max(cy0, b.y0), cx1 = std::min(cx1, b.x1), cy1 = std::min(cy1, b.y1);
        if (cx1 <= cx0 || cy1 <= cy0) continue;
        float Ax = (p.dx1 - p.dx0) / (p.sx1 - p.sx0), Bx = p.dx0 * W - Ax * sx0;
        float Ay = (p.dy1 - p.dy0) / (p.sy1 - p.sy0), By = p.dy0 * H - Ay * sy0;
        // Clip to where that part ends up (whole pixels).
        LONG x0 = (LONG)floorf(Ax * cx0 + Bx + 0.5f), x1 = (LONG)floorf(Ax * cx1 + Bx + 0.5f);
        LONG y0 = (LONG)floorf(Ay * cy0 + By + 0.5f), y1 = (LONG)floorf(Ay * cy1 + By + 0.5f);
        x0 = std::max(0L, x0), y0 = std::max(0L, y0), x1 = std::min((LONG)g_screenW, x1), y1 = std::min((LONG)g_screenH, y1);
        if (x1 <= x0 || y1 <= y0) continue;
        D3DVIEWPORT7 vn = V;
        vn.dwX = x0, vn.dwY = y0, vn.dwWidth = x1 - x0, vn.dwHeight = y1 - y0;
        D3DMATRIX m = RemapProjection(P, V, vn, Ax, Bx, Ay, By);
        oSetViewport(d, &vn);
        oSetTransform(d, D3DTRANSFORMSTATE_PROJECTION, &m);
        changed = true;
        HRESULT r = draw();
        if (FAILED(r)) hr = r;
    }
    if (changed) {
        oSetViewport(d, const_cast<D3DVIEWPORT7*>(&V));
        oSetTransform(d, D3DTRANSFORMSTATE_PROJECTION, const_cast<D3DMATRIX*>(&P0));
    }
    return hr;
}

BYTE* g_curStageCamera = nullptr;              // the stage camera whose setup is running
bool g_widenNear = true;                      // widen the near world stage (FCFIX_WIDEN_NEAR=0: old behaviour)
std::map<BYTE*, float> g_stageMinZ, g_stageMaxZ;

// HUD 3D panels (pause frame, slide-in panels) are drawn with an identity view, world objects
// with the camera's.
bool IdentityView() {
    // Compare values, not bytes: the game's identity has -0.0 entries.
    const float* m = &g_lastView._11;
    for (int i = 0; i < 16; ++i)
        if (fabsf(m[i] - (i % 5 == 0 ? 1.0f : 0.0f)) > 1e-5f) return false;
    return true;
}

HRESULT WINAPI hSetTransform(IDirect3DDevice7* dev, D3DTRANSFORMSTATETYPE state, LPD3DMATRIX m) {
    D3DMATRIX wide;
    if (m && state == D3DTRANSFORMSTATE_PROJECTION) {
        bool perspective = m->_34 != 0.0f && m->_44 == 0.0f;
        g_projKind = !perspective ? kProjFlat : g_inWideCamera ? kProjWorld : kProjHud3D;
        if (g_projKind == kProjWorld) g_worldSeen = true;
        if (perspective) {
            static std::set<std::string> seenProj;
            char key[160];
            snprintf(key, sizeof(key), "%s %.4f %.4f %.4f %.4f %.4f %.4f", g_inWideCamera ? "world" : "other", m->_11, m->_22,
                     m->_31, m->_32, m->_33, m->_43);
            if (seenProj.size() < 30 && seenProj.insert(key).second)
                Log("perspective projection (%s): _11 %.4f _22 %.4f _31 %.4f _32 %.4f _33 %.4f _43 %.4f, from %p",
                    g_inWideCamera ? "world camera" : "other", m->_11, m->_22, m->_31, m->_32, m->_33, m->_43, _ReturnAddress());
        }
        g_devProj = *m;  // replaced below when we change it
    }
    if (m && state == D3DTRANSFORMSTATE_PROJECTION && g_wideScale != 1.0f) {
        bool perspective = m->_34 != 0.0f && m->_44 == 0.0f;
        bool ortho = m->_34 == 0.0f && m->_44 == 1.0f;
        wide = *m;
        const char* what = nullptr;
        if (perspective && g_inWideCamera) {
            // Engine already used the widened FOV for x; undo the matching loss in y. (The
            // compact HUD's taller world view is applied per draw, in DrawHudPasses.)
            const float vy = g_wideScale;
            wide._22 /= vy;
            wide._12 /= vy;
            wide._32 /= vy;
            what = "3D camera, y restored";
        } else if (perspective && g_wideHud) {
            // A 3D view we didn't widen (the HUD's 3D panels): with a centred HUD, squeeze it
            // like the 2D layer; with a stretched HUD it is stretched like the 2D layer.
            wide._11 *= g_wideScale;
            wide._21 *= g_wideScale;
            wide._31 *= g_wideScale;
            wide._41 *= g_wideScale;
            what = "3D other, x squeezed";
        } else if (ortho && g_wideHud) {
            wide._11 *= g_wideScale;
            wide._21 *= g_wideScale;
            wide._31 *= g_wideScale;
            wide._41 *= g_wideScale;
            what = "2D, x squeezed";
        }
        if (what) {
            g_devProj = wide;
            HRESULT hr = oSetTransform(dev, state, &wide);
            if (memcmp(m, &g_lastProj, sizeof(*m)) != 0 && Budget("proj", 40))
                Log("SetTransform PROJECTION (%s) _11 %.4f->%.4f _22 %.4f->%.4f", what, m->_11, wide._11, m->_22, wide._22);
            g_lastProj = *m;
            return hr;
        }
    }
    if (m) {
        if (state == D3DTRANSFORMSTATE_PROJECTION) {
            if (memcmp(m, &g_lastProj, sizeof(*m)) != 0 && Budget("proj", 40)) {
                Log("SetTransform PROJECTION  [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f] [%.4f %.4f %.4f %.4f]",
                    m->_11, m->_12, m->_13, m->_14, m->_21, m->_22, m->_23, m->_24, m->_31, m->_32, m->_33, m->_34,
                    m->_41, m->_42, m->_43, m->_44);
                if (m->_22 != 0) Log("  -> x/y scale ratio %.4f (4:3 view = 0.75)", m->_11 / m->_22);
            }
            g_lastProj = *m;
        }
        if (state == D3DTRANSFORMSTATE_WORLD) g_lastWorld = *m;
        if (state == D3DTRANSFORMSTATE_VIEW) {
            g_lastView = *m;
        }
        if (state != D3DTRANSFORMSTATE_PROJECTION &&
            Budget(state == D3DTRANSFORMSTATE_VIEW ? "view" : state == D3DTRANSFORMSTATE_WORLD ? "world" : "xform", 3)) {
            Log("SetTransform state=%d  diag %.3f %.3f %.3f %.3f", (int)state, m->_11, m->_22, m->_33, m->_44);
        }
    }
    return oSetTransform(dev, state, m);
}

// Which depth slice each stage camera renders into (learned from its SetViewport call).
// (g_curStageCamera and g_stageIdentityView are declared above hSetTransform)

// The world stages (far and near) own thick depth slices; the HUD's 3D panels thin ones.
bool IsThickSlice(float minZ, float maxZ) { return maxZ - minZ > 0.1f; }
bool IsWorldStage(BYTE* camera) {
    auto lo = g_stageMinZ.find(camera), hi = g_stageMaxZ.find(camera);
    return lo != g_stageMinZ.end() && hi != g_stageMaxZ.end() && IsThickSlice(lo->second, hi->second);
}

HRESULT WINAPI hSetViewport(IDirect3DDevice7* dev, LPD3DVIEWPORT7 vp) {
    if (vp && g_curStageCamera) g_stageMinZ[g_curStageCamera] = vp->dvMinZ, g_stageMaxZ[g_curStageCamera] = vp->dvMaxZ;
    if (vp && memcmp(vp, &g_lastVp, sizeof(*vp)) != 0) {
        if (Budget("vp", 40))
            Log("SetViewport x=%lu y=%lu w=%lu h=%lu z=%.2f..%.2f", vp->dwX, vp->dwY, vp->dwWidth, vp->dwHeight, vp->dvMinZ, vp->dvMaxZ);
        g_lastVp = *vp;
    }
    return oSetViewport(dev, vp);
}

HRESULT WINAPI hEndScene(IDirect3DDevice7* dev) {
    ++g_frames;
    return oEndScene(dev);
}

void LogDrawCall(const char* kind, DWORD fvf, const BYTE* verts, DWORD count, DWORD prims);
IDirect3DDevice7* g_logDev = nullptr;  // the device the draw log reads state from
void LogDrawVB(const char* kind, LPDIRECT3DVERTEXBUFFER7 vb, DWORD start, DWORD n, DWORD prims);
DWORD PrimCount(D3DPRIMITIVETYPE t, DWORD n);
Box BoxOf(DWORD fvf, const BYTE* verts, DWORD count);
Box BoxOfVB(LPDIRECT3DVERTEXBUFFER7 vb, DWORD start, DWORD n);

// Mission frame with the compact HUD: every draw goes through the layout passes.
// FCFIX_TEST_PASSES (bisecting): 0 = none, 1 = not for world draws.
int g_testPasses = 2;
unsigned g_clipDraws[3];  // draws by projection kind since the last SetClipStatus (diagnostics)
// The game measures each unit part's screen box for hover and picking by drawing it between
// SetClipStatus and GetClipStatus (clip-status extents). Those draws must stay untouched.
bool g_measuring = false;
bool UseHudPasses() {
    ++g_clipDraws[g_projKind];
    if (!g_missionMode || !CompactHudActive() || g_testPasses == 0) return false;
    return g_testPasses > 1 || g_projKind != kProjWorld;
}

HRESULT WINAPI hDrawPrimitive(IDirect3DDevice7* d, D3DPRIMITIVETYPE t, DWORD fvf, LPVOID v, DWORD n, DWORD f) {
    CountDraw(0, fvf, n);
    if (g_drawLogActive) g_logDev = d, LogDrawCall("DP", fvf, static_cast<const BYTE*>(v), n, PrimCount(t, n));
    if (UseHudPasses())
        return DrawHudPasses(d, BoxOf(fvf, static_cast<const BYTE*>(v), n), [&] { return oDrawPrimitive(d, t, fvf, v, n, f); });
    return oDrawPrimitive(d, t, fvf, v, n, f);
}
HRESULT WINAPI hDrawIndexedPrimitive(IDirect3DDevice7* d, D3DPRIMITIVETYPE t, DWORD fvf, LPVOID v, DWORD n, LPWORD i, DWORD ni, DWORD f) {
    CountDraw(1, fvf, n);
    if (g_drawLogActive) g_logDev = d, LogDrawCall("DIP", fvf, static_cast<const BYTE*>(v), n, ni / 3);
    if (UseHudPasses())
        return DrawHudPasses(d, BoxOf(fvf, static_cast<const BYTE*>(v), n), [&] { return oDrawIndexedPrimitive(d, t, fvf, v, n, i, ni, f); });
    return oDrawIndexedPrimitive(d, t, fvf, v, n, i, ni, f);
}
HRESULT WINAPI hDrawPrimitiveStrided(IDirect3DDevice7* d, D3DPRIMITIVETYPE t, DWORD fvf, LPD3DDRAWPRIMITIVESTRIDEDDATA s, DWORD n, DWORD f) {
    CountDraw(2, fvf, n);
    if (UseHudPasses()) return DrawHudPasses(d, Box{0, 0, 0, 0, false}, [&] { return oDrawPrimitiveStrided(d, t, fvf, s, n, f); });
    return oDrawPrimitiveStrided(d, t, fvf, s, n, f);
}
HRESULT WINAPI hDrawIndexedPrimitiveStrided(IDirect3DDevice7* d, D3DPRIMITIVETYPE t, DWORD fvf, LPD3DDRAWPRIMITIVESTRIDEDDATA s, DWORD n, LPWORD i, DWORD ni, DWORD f) {
    CountDraw(3, fvf, n);
    if (UseHudPasses())
        return DrawHudPasses(d, Box{0, 0, 0, 0, false}, [&] { return oDrawIndexedPrimitiveStrided(d, t, fvf, s, n, i, ni, f); });
    return oDrawIndexedPrimitiveStrided(d, t, fvf, s, n, i, ni, f);
}
// ---- Unexplored terrain ([Display] RevealTerrain, FCFIX_REVEAL_TERRAIN) ----
// The game darkens terrain nobody has explored to pure black, two ways:
//  - near terrain chunks (no vertex colours) lit with an all-black material;
//  - terrain with vertex colours (lit with the vertex colour as diffuse AND ambient
//    material) whose colours are black there.
// fcfix lets the scene's ambient light reach both: the ambient material comes from the
// material instead (ambient x 2*RevealTerrain; 0.5 = what fully seen terrain gets), so
// unexplored land shows, ambient-lit only, while seen terrain looks as before (the sun
// part still follows the vertex colours). Units and fog-of-war rules stay the game's.
float g_revealTerrain = 0.5f;
using SetTexture_t = HRESULT(WINAPI*)(IDirect3DDevice7*, DWORD, LPDIRECTDRAWSURFACE7);
extern SetTexture_t oSetTexture;
HRESULT RawSetTexture(IDirect3DDevice7* d, DWORD stage, IDirectDrawSurface7* t) {
    return oSetTexture ? oSetTexture(d, stage, t) : d->SetTexture(stage, t);  // no replacement lookup
}
// Far unexplored chunks are drawn untextured; they get the ground texture that the seen
// terrain uses most (vertices drawn, this frame so far, else the last frame that had any).
// Whatever texture happened to be bound was often a unit's or a track mark's.
struct TerrainVote { IDirectDrawSurface7* tex; unsigned weight; };
TerrainVote g_terrainVotes[8];
int g_terrainVoteCount = 0;
unsigned g_terrainVoteFrame = 0;
IDirectDrawSurface7* g_groundTex = nullptr;  // AddRef'd: winner of the last finished frame
IDirectDrawSurface7* LeadingVote() {
    IDirectDrawSurface7* best = nullptr;
    unsigned w = 0;
    for (int i = 0; i < g_terrainVoteCount; ++i)
        if (g_terrainVotes[i].weight > w) best = g_terrainVotes[i].tex, w = g_terrainVotes[i].weight;
    return best;
}
void StartTerrainVoteFrame() {
    if (g_terrainVoteFrame == g_frames) return;
    if (IDirectDrawSurface7* best = LeadingVote(); best && best != g_groundTex) {
        best->AddRef();
        if (g_groundTex) g_groundTex->Release();
        g_groundTex = best;
    }
    g_terrainVoteCount = 0;
    g_terrainVoteFrame = g_frames;
}
void VoteTerrainTexture(IDirectDrawSurface7* t, unsigned weight) {
    StartTerrainVoteFrame();
    for (int i = 0; i < g_terrainVoteCount; ++i)
        if (g_terrainVotes[i].tex == t) { g_terrainVotes[i].weight += weight; return; }
    if (g_terrainVoteCount < 8) g_terrainVotes[g_terrainVoteCount++] = {t, weight};
}
IDirectDrawSurface7* GroundTexture() {
    StartTerrainVoteFrame();
    IDirectDrawSurface7* t = LeadingVote();
    return t ? t : g_groundTex;
}
struct RevealTerrainScope {
    IDirect3DDevice7* d = nullptr;
    D3DMATERIAL7 saved = {};
    DWORD savedAmbSrc = 0, savedOp = 0, savedArg1 = 0, savedArg2 = 0;
    bool restoreAmbSrc = false, restoreOp = false;
    IDirectDrawSurface7* savedTex = nullptr;  // AddRef'd by GetTexture
    bool restoreTex = false;
    RevealTerrainScope(IDirect3DDevice7* dev, DWORD fvf, DWORD verts) {
        if (g_revealTerrain <= 0 || g_projKind != kProjWorld || !(fvf & D3DFVF_NORMAL)) return;
        DWORD lighting = 0, diffSrc = 0, ambSrc = 0;
        dev->GetRenderState(D3DRENDERSTATE_LIGHTING, &lighting);
        if (!lighting) return;
        dev->GetRenderState(D3DRENDERSTATE_DIFFUSEMATERIALSOURCE, &diffSrc);
        dev->GetRenderState(D3DRENDERSTATE_AMBIENTMATERIALSOURCE, &ambSrc);
        D3DMATERIAL7 m;
        if (FAILED(dev->GetMaterial(&m))) return;
        const float amb = 2 * g_revealTerrain;
        static int logged = 0;
        if (!(fvf & D3DFVF_DIFFUSE)) {
            // Unexplored near chunk: black material.
            if (diffSrc != D3DMCS_MATERIAL) return;
            const float sum = m.diffuse.r + m.diffuse.g + m.diffuse.b + m.ambient.r + m.ambient.g + m.ambient.b + m.emissive.r +
                              m.emissive.g + m.emissive.b;
            if (sum > 1e-4f) return;
            saved = m;
            m.ambient.r = m.ambient.g = m.ambient.b = amb;
            m.ambient.a = 1.0f;
            if (SUCCEEDED(dev->SetMaterial(&m))) d = dev;
            if (!(logged & 1)) logged |= 1, Log("Reveal terrain: unexplored chunks lit by ambient x %.2f", amb);
            // Far unexplored chunks are drawn with texturing off (flat colour). They have
            // texture coordinates: texture them with the seen terrain's main ground texture.
            DWORD op = 0;
            dev->GetTextureStageState(0, D3DTSS_COLOROP, &op);
            IDirectDrawSurface7* ground = nullptr;
            if (d && op == D3DTOP_DISABLE && D3DFVF_TEXCOUNT_MASK & fvf && (ground = GroundTexture()) != nullptr) {
                dev->GetTexture(0, &savedTex);
                if (savedTex != ground) RawSetTexture(dev, 0, ground), restoreTex = true;
                dev->GetTextureStageState(0, D3DTSS_COLORARG1, &savedArg1);
                dev->GetTextureStageState(0, D3DTSS_COLORARG2, &savedArg2);
                savedOp = op, restoreOp = true;
                dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
                dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
                dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
                if (!(logged & 4)) logged |= 4, Log("Reveal terrain: untextured unexplored chunks textured");
            }
        } else {
            // Vertex-coloured terrain: ambient from the material, not the (black) colours.
            if (diffSrc != D3DMCS_COLOR1 || ambSrc != D3DMCS_COLOR1) return;
            DWORD op = 0;
            dev->GetTextureStageState(0, D3DTSS_COLOROP, &op);
            IDirectDrawSurface7* tex = nullptr;
            if (op != D3DTOP_DISABLE && D3DFVF_TEXCOUNT_MASK & fvf && SUCCEEDED(dev->GetTexture(0, &tex)) && tex) {
                VoteTerrainTexture(tex, verts);
                tex->Release();
            }
            saved = m;
            m.ambient.r = m.ambient.g = m.ambient.b = amb;
            m.ambient.a = 1.0f;
            if (FAILED(dev->SetMaterial(&m))) return;
            d = dev;
            savedAmbSrc = ambSrc, restoreAmbSrc = true;
            dev->SetRenderState(D3DRENDERSTATE_AMBIENTMATERIALSOURCE, D3DMCS_MATERIAL);
            if (!(logged & 2)) logged |= 2, Log("Reveal terrain: vertex-coloured terrain gets ambient x %.2f", amb);
        }
    }
    ~RevealTerrainScope() {
        if (restoreTex) RawSetTexture(d, 0, savedTex);
        if (savedTex) savedTex->Release();
        if (!d) return;
        d->SetMaterial(&saved);
        if (restoreAmbSrc) d->SetRenderState(D3DRENDERSTATE_AMBIENTMATERIALSOURCE, savedAmbSrc);
        if (restoreOp) {
            d->SetTextureStageState(0, D3DTSS_COLOROP, savedOp);
            d->SetTextureStageState(0, D3DTSS_COLORARG1, savedArg1);
            d->SetTextureStageState(0, D3DTSS_COLORARG2, savedArg2);
        }
    }
};

HRESULT WINAPI hDrawPrimitiveVB(IDirect3DDevice7* d, D3DPRIMITIVETYPE t, LPDIRECT3DVERTEXBUFFER7 vb, DWORD start, DWORD n, DWORD f) {
    D3DVERTEXBUFFERDESC desc = {sizeof(desc)};
    if (vb) vb->GetVertexBufferDesc(&desc);
    CountDraw(4, desc.dwFVF, n);
    RevealTerrainScope reveal(d, desc.dwFVF, n);
    if (g_drawLogActive) g_logDev = d, LogDrawVB("DPVB", vb, start, n, PrimCount(t, n));
    if (UseHudPasses()) return DrawHudPasses(d, BoxOfVB(vb, start, n), [&] { return oDrawPrimitiveVB(d, t, vb, start, n, f); });
    return oDrawPrimitiveVB(d, t, vb, start, n, f);
}
HRESULT WINAPI hDrawIndexedPrimitiveVB(IDirect3DDevice7* d, D3DPRIMITIVETYPE t, LPDIRECT3DVERTEXBUFFER7 vb, DWORD start, DWORD n, LPWORD i, DWORD ni, DWORD f) {
    D3DVERTEXBUFFERDESC desc = {sizeof(desc)};
    if (vb) vb->GetVertexBufferDesc(&desc);
    CountDraw(5, desc.dwFVF, n);
    RevealTerrainScope reveal(d, desc.dwFVF, n);
    if (g_drawLogActive) g_logDev = d, LogDrawVB("DIPVB", vb, start, n, ni / 3);
    if (UseHudPasses())
        return DrawHudPasses(d, BoxOfVB(vb, start, n), [&] { return oDrawIndexedPrimitiveVB(d, t, vb, start, n, i, ni, f); });
    return oDrawIndexedPrimitiveVB(d, t, vb, start, n, i, ni, f);
}

// Diagnostics: which device state the game reads back (counted, callers logged once).
using GetTransform_t = HRESULT(WINAPI*)(IDirect3DDevice7*, D3DTRANSFORMSTATETYPE, LPD3DMATRIX);
using GetViewport_t = HRESULT(WINAPI*)(IDirect3DDevice7*, LPD3DVIEWPORT7);
using SphereVis_t = HRESULT(WINAPI*)(IDirect3DDevice7*, LPD3DVECTOR, LPD3DVALUE, DWORD, DWORD, LPDWORD);
GetTransform_t oGetTransform;
GetViewport_t oGetViewport;
SphereVis_t oSphereVis;
void NoteQuery(const char* what, void* ret) {
    static std::set<std::pair<std::string, void*>> seen;
    if (seen.size() < 40 && seen.insert({what, ret}).second) Log("device query: %s from %p", what, ret);
}
HRESULT WINAPI hGetTransform(IDirect3DDevice7* d, D3DTRANSFORMSTATETYPE s, LPD3DMATRIX m) {
    NoteQuery(s == D3DTRANSFORMSTATE_PROJECTION ? "GetTransform(PROJECTION)" : "GetTransform(other)", _ReturnAddress());
    return oGetTransform(d, s, m);
}
HRESULT WINAPI hGetViewport(IDirect3DDevice7* d, LPD3DVIEWPORT7 v) {
    NoteQuery("GetViewport", _ReturnAddress());
    return oGetViewport(d, v);
}
HRESULT WINAPI hSetClipStatus(IDirect3DDevice7* d, LPD3DCLIPSTATUS c) {
    NoteQuery("SetClipStatus", _ReturnAddress());
    memset(g_clipDraws, 0, sizeof(g_clipDraws));
    g_measuring = true;
    return oSetClipStatus(d, c);
}
HRESULT WINAPI hGetClipStatus(IDirect3DDevice7* d, LPD3DCLIPSTATUS c) {
    NoteQuery("GetClipStatus", _ReturnAddress());
    g_measuring = false;
    HRESULT hr = oGetClipStatus(d, c);
    if (c && Budget("clipstatus", 30))
        Log("GetClipStatus: flags 0x%lx x %.1f..%.1f y %.1f..%.1f after %u flat / %u world / %u hud3d draws (missionMode %d)",
            c->dwFlags, c->minx, c->maxx, c->miny, c->maxy, g_clipDraws[0], g_clipDraws[1], g_clipDraws[2], g_missionMode);
    return hr;
}
HRESULT WINAPI hSphereVis(IDirect3DDevice7* d, LPD3DVECTOR c, LPD3DVALUE r, DWORD n, DWORD f, LPDWORD res) {
    NoteQuery("ComputeSphereVisibility", _ReturnAddress());
    return oSphereVis(d, c, r, n, f, res);
}

void HookDeviceActivity(IDirect3DDevice7* dev);  // below, with the surface hooks

void HookDevice(IDirect3DDevice7* dev) {
    HookDeviceActivity(dev);
    HookVtable(dev, 6, hEndScene, oEndScene);
    HookVtable(dev, 11, hSetTransform, oSetTransform);
    HookVtable(dev, 12, hGetTransform, oGetTransform);
    HookVtable(dev, 13, hSetViewport, oSetViewport);
    HookVtable(dev, 15, hGetViewport, oGetViewport);
    HookVtable(dev, 27, hSetClipStatus, oSetClipStatus);
    HookVtable(dev, 28, hGetClipStatus, oGetClipStatus);
    HookVtable(dev, 33, hSphereVis, oSphereVis);
    HookVtable(dev, 25, hDrawPrimitive, oDrawPrimitive);
    HookVtable(dev, 26, hDrawIndexedPrimitive, oDrawIndexedPrimitive);
    HookVtable(dev, 29, hDrawPrimitiveStrided, oDrawPrimitiveStrided);
    HookVtable(dev, 30, hDrawIndexedPrimitiveStrided, oDrawIndexedPrimitiveStrided);
    HookVtable(dev, 31, hDrawPrimitiveVB, oDrawPrimitiveVB);
    HookVtable(dev, 32, hDrawIndexedPrimitiveVB, oDrawIndexedPrimitiveVB);
    Log("Hooked IDirect3DDevice7 %p", dev);
}

// ---------------------------------------------------------------------------------------
// Surfaces: count 2D activity (Flip / Blt / BltFast / Lock) and log it every few seconds.

using Flip_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, LPDIRECTDRAWSURFACE7, DWORD);
using Blt_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, LPRECT, LPDIRECTDRAWSURFACE7, LPRECT, DWORD, LPDDBLTFX);
using BltFast_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, DWORD, DWORD, LPDIRECTDRAWSURFACE7, LPRECT, DWORD);
using Lock_t = HRESULT(WINAPI*)(IDirectDrawSurface7*, LPRECT, LPDDSURFACEDESC2, DWORD, HANDLE);
using BeginScene_t = HRESULT(WINAPI*)(IDirect3DDevice7*);
Flip_t oFlip;
Blt_t oBlt;
BltFast_t oBltFast;
Lock_t oLock;
BeginScene_t oBeginScene;

volatile LONG g_flips, g_blts, g_bltFasts, g_locks, g_scenes;
volatile LONG g_texLoads, g_texSwaps;  // texture Loads and replaced binds (see "Textures")
DWORD g_lastReport;

// Frame timing between Flips (the game presents once per frame).
LARGE_INTEGER g_qpcFreq, g_lastFlipQpc;
double g_frameMsSum, g_frameMsMax;
unsigned g_frameCount;
std::vector<float> g_frameMs;

// Camera smoothness diagnostics: frames in which the game moved its camera (copied the master
// camera into the stages). The camera itself is NOT in the view matrix (that stays fixed).
bool g_cameraCopiedThisFrame = false;
unsigned g_cameraCopyFrames = 0;

void NoteFrame() {
    if (g_cameraCopiedThisFrame) ++g_cameraCopyFrames, g_cameraCopiedThisFrame = false;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
    if (g_lastFlipQpc.QuadPart && !g_paused) {
        double ms = (now.QuadPart - g_lastFlipQpc.QuadPart) * 1000.0 / g_qpcFreq.QuadPart;
        g_frameMsSum += ms;
        if (ms > g_frameMsMax) g_frameMsMax = ms;
        ++g_frameCount;
        if (g_frameMs.size() < 20000) g_frameMs.push_back((float)ms);
    }
    g_lastFlipQpc = now;
}

void ReportFrameTimes() {
    if (!g_frameCount) return;
    std::vector<float> v = g_frameMs;
    std::sort(v.begin(), v.end());
    float p99 = v[std::min(v.size() - 1, (size_t)(v.size() * 0.99))];
    Log("frames (3s): %u, avg %.1f fps (%.2f ms), 99%% under %.2f ms, worst %.2f ms; camera moved in %u",
        g_frameCount, 1000.0 * g_frameCount / g_frameMsSum, g_frameMsSum / g_frameCount, p99, g_frameMsMax, g_cameraCopyFrames);
    g_cameraCopyFrames = 0;
    g_frameMsSum = g_frameMsMax = 0;
    g_frameCount = 0;
    g_frameMs.clear();
}

void ReportActivity() {
    DWORD now = GetTickCount();
    if (now - g_lastReport < 3000) return;
    g_lastReport = now;
    ReportFrameTimes();
    Log("activity (3s): flips=%ld blts=%ld bltfast=%ld locks=%ld beginscene=%ld endscene-total=%u",
        InterlockedExchange(&g_flips, 0), InterlockedExchange(&g_blts, 0), InterlockedExchange(&g_bltFasts, 0),
        InterlockedExchange(&g_locks, 0), InterlockedExchange(&g_scenes, 0), g_frames);
    for (auto& [k, v] : g_drawStats) {
        DWORD fvf = (DWORD)k;
        DWORD pos = fvf & D3DFVF_POSITION_MASK;
        Log("    %-10s fvf=0x%03lx %s verts=%u", kDrawKind[(int)(k >> 32)], fvf,
            pos == D3DFVF_XYZRHW ? "XYZRHW(pre-transformed)" : pos == D3DFVF_XYZ ? "XYZ(D3D transforms)" : "other", v);
    }
    g_drawStats.clear();
    LONG loads = InterlockedExchange(&g_texLoads, 0), swaps = InterlockedExchange(&g_texSwaps, 0);
    if (loads || swaps) Log("    textures: %ld loads, %ld replaced binds", loads, swaps);
}

// ---- screenshots (headless testing): FCFIX_SHOT_FRAMES="300,900" ----------------------

std::set<unsigned> g_shotFrames;
wchar_t g_dir[MAX_PATH];  // folder fcfix.dll is in

int MaskShift(DWORD m) {
    int s = 0;
    while (m && !(m & 1)) m >>= 1, ++s;
    return s;
}
int MaskBits(DWORD m) {
    int b = 0;
    for (; m; m &= m - 1) ++b;
    return b;
}
BYTE Channel(DWORD px, DWORD mask) {
    if (!mask) return 0;
    DWORD v = (px & mask) >> MaskShift(mask);
    int bits = MaskBits(mask);
    return (BYTE)(bits >= 8 ? v >> (bits - 8) : (v * 255) / ((1u << bits) - 1));
}

bool WriteBmp24(const wchar_t* path, DWORD w, DWORD h, const std::vector<BYTE>& pixels);

void SaveBackBuffer(IDirectDrawSurface7* primary, unsigned frame) {
    DDSCAPS2 caps = {};
    caps.dwCaps = DDSCAPS_BACKBUFFER;
    IDirectDrawSurface7* back = nullptr;
    if (FAILED(primary->GetAttachedSurface(&caps, &back)) || !back) {
        Log("screenshot frame %u: no back buffer", frame);
        return;
    }
    DDSURFACEDESC2 sd = {sizeof(sd)};
    HRESULT hr = back->Lock(nullptr, &sd, DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR, nullptr);
    if (FAILED(hr)) {
        Log("screenshot frame %u: Lock failed 0x%08lx", frame, hr);
        back->Release();
        return;
    }
    const DWORD w = sd.dwWidth, h = sd.dwHeight, bpp = sd.ddpfPixelFormat.dwRGBBitCount;
    const DWORD rm = sd.ddpfPixelFormat.dwRBitMask, gm = sd.ddpfPixelFormat.dwGBitMask, bm = sd.ddpfPixelFormat.dwBBitMask;
    const DWORD rowBytes = (w * 3 + 3) & ~3u;
    std::vector<BYTE> pixels(rowBytes * h);
    for (DWORD y = 0; y < h; ++y) {
        const BYTE* src = static_cast<const BYTE*>(sd.lpSurface) + y * sd.lPitch;
        BYTE* dst = &pixels[(h - 1 - y) * rowBytes];  // BMP rows are bottom-up
        for (DWORD x = 0; x < w; ++x) {
            DWORD px = bpp == 16 ? reinterpret_cast<const WORD*>(src)[x] : reinterpret_cast<const DWORD*>(src)[x];
            dst[x * 3 + 0] = Channel(px, bm);
            dst[x * 3 + 1] = Channel(px, gm);
            dst[x * 3 + 2] = Channel(px, rm);
        }
    }
    back->Unlock(nullptr);
    back->Release();

    wchar_t path[MAX_PATH];
    swprintf(path, MAX_PATH, L"%sfcfix_shot_%u.bmp", g_dir, frame);
    if (WriteBmp24(path, w, h, pixels)) Log("screenshot frame %u: saved %lux%lu (%lu bpp)", frame, w, h, bpp);
}

// Writes bottom-up 24-bit rows ((w * 3 + 3) & ~3 bytes each) as a .bmp file.
bool WriteBmp24(const wchar_t* path, DWORD w, DWORD h, const std::vector<BYTE>& pixels) {
    BITMAPFILEHEADER fh = {};
    BITMAPINFOHEADER ih = {sizeof(ih)};
    ih.biWidth = (LONG)w;
    ih.biHeight = (LONG)h;
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    ih.biSizeImage = (DWORD)pixels.size();
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + ih.biSizeImage;
    if (FILE* f = _wfopen(path, L"wb")) {
        fwrite(&fh, sizeof(fh), 1, f);
        fwrite(&ih, sizeof(ih), 1, f);
        fwrite(pixels.data(), 1, pixels.size(), f);
        fclose(f);
        return true;
    }
    return false;
}

bool g_clearNextScene = true;  // set by Flip: the next BeginScene starts a new frame
std::set<DWORD> g_shotTimes;  // ms since the game window was set up ("t8000" entries)
DWORD g_windowSetupTick;      // set when the game window is known

HRESULT WINAPI hFlip(IDirectDrawSurface7* s, LPDIRECTDRAWSURFACE7 o, DWORD f) {
    InterlockedIncrement(&g_flips);
    NoteFrame();
    g_clearNextScene = true;
    // Mission layout while the world and the mission HUD are drawn; back to the menu layout
    // after a few frames without them (no flicker on a frame that skips the HUD).
    static int framesWithoutHud = 0;
    bool mission = g_worldSeen && g_hudSeen;
    framesWithoutHud = mission ? 0 : framesWithoutHud + 1;
    bool want = mission || (g_missionMode && framesWithoutHud < 10);
    if (g_missionMode != want) {
        g_missionMode = want;
        if (CompactHudActive()) Log("Compact HUD: %s layout", g_missionMode ? "mission" : "menu");
    }
    g_worldSeen = false;
    g_hudSeen = false;
    if (g_overlayActive && !g_overlaySeen && Budget("overlay", 20)) Log("Compact HUD: overlay panel gone");
    g_overlayActive = g_overlaySeen;
    g_overlaySeen = false;
    if (CompactHudActive()) g_wideHud = !g_missionMode;  // menus: centred 4:3
    if (g_drawLogActive) {
        g_drawLogActive = false;
        Log("drawlog: frame end (%u draws)", g_drawLogIndex);
    } else if (InterlockedExchange(&g_drawLogRequest, 0)) {
        g_drawLogActive = true;
        g_drawLogIndex = 0;
        Log("drawlog: next frame");
    }
    ReportActivity();
    if (!g_shotFrames.empty() && g_shotFrames.count(g_frames)) {
        g_shotFrames.erase(g_frames);
        SaveBackBuffer(s, g_frames);
    }
    if (!g_shotTimes.empty() && g_windowSetupTick && GetTickCount() - g_windowSetupTick >= *g_shotTimes.begin()) {
        DWORD t = *g_shotTimes.begin();
        g_shotTimes.erase(g_shotTimes.begin());
        SaveBackBuffer(s, 1000000000u + t);  // file name fcfix_shot_10000<t>.bmp; renamed by the test script
    }
    return oFlip(s, o, f);
}
HRESULT WINAPI hBlt(IDirectDrawSurface7* s, LPRECT d, LPDIRECTDRAWSURFACE7 src, LPRECT sr, DWORD f, LPDDBLTFX fx) {
    InterlockedIncrement(&g_blts);
    ReportActivity();
    return oBlt(s, d, src, sr, f, fx);
}
HRESULT WINAPI hBltFast(IDirectDrawSurface7* s, DWORD x, DWORD y, LPDIRECTDRAWSURFACE7 src, LPRECT r, DWORD f) {
    InterlockedIncrement(&g_bltFasts);
    return oBltFast(s, x, y, src, r, f);
}
HRESULT WINAPI hLock(IDirectDrawSurface7* s, LPRECT r, LPDDSURFACEDESC2 sd, DWORD f, HANDLE e) {
    InterlockedIncrement(&g_locks);
    return oLock(s, r, sd, f, e);
}
HRESULT WINAPI hBeginScene(IDirect3DDevice7* d) {
    InterlockedIncrement(&g_scenes);
    ReportActivity();
    HRESULT hr = oBeginScene(d);
    if (SUCCEEDED(hr) && g_clearNextScene) {
        IDirectDrawSurface7* rt = nullptr;
        if (SUCCEEDED(d->GetRenderTarget(&rt)) && rt) {
            DDSURFACEDESC2 sd = {sizeof(sd)};
            if (SUCCEEDED(rt->GetSurfaceDesc(&sd)) && sd.dwWidth && sd.dwHeight) g_screenW = sd.dwWidth, g_screenH = sd.dwHeight;
            rt->Release();
        }
    }
    // With the 2D layer squeezed into the middle, the game's full-screen menus no longer
    // cover the sides, and it never clears them itself. Clear once per frame.
    if (SUCCEEDED(hr) && g_clearNextScene && g_wideScale != 1.0f && g_wideHud) {
        d->Clear(0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
        g_clearNextScene = false;
    }
    return hr;
}

// ---------------------------------------------------------------------------------------
// Textures: dump and replace.
//
// The game fills system-memory textures (Lock/Unlock) and copies them to the card with
// IDirect3DDevice7::Load. At each Load fcfix hashes the source's top mip level and
// remembers it for the card texture. SetTexture then swaps in a replacement made from
// textures\<W>x<H>_<hash>.png when there is one (any size; mipmaps are built here).
// With dumping on, each new texture is saved to textures\dump\ under that name.
//   [Textures] Replace=true, Dump=false in fclauncher.ini; FCFIX_TEX_DUMP / FCFIX_TEX_REPLACE.

bool g_texDump = false, g_texReplace = true;
std::wstring g_texDir;                                         // ...\textures\ (with slash)
std::map<IDirectDrawSurface7*, unsigned long long> g_texHash;  // card texture -> content hash
IDirectDrawSurface7* g_curTex0 = nullptr;                      // texture bound to stage 0
std::map<unsigned long long, std::wstring> g_texFiles;         // hash -> replacement file
std::map<unsigned long long, IDirectDrawSurface7*> g_texMade;  // hash -> replacement (nullptr = failed)
std::set<unsigned long long> g_texDumped;
IWICImagingFactory* g_wic;

using Load_t = HRESULT(WINAPI*)(IDirect3DDevice7*, LPDIRECTDRAWSURFACE7, LPPOINT, LPDIRECTDRAWSURFACE7, LPRECT, DWORD);
Load_t oLoad;
SetTexture_t oSetTexture;

bool Wic() {
    if (!g_wic) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);  // the game has COM up already; harmless either way
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&g_wic));
        if (!g_wic) Log("Textures: WIC unavailable, no PNG support");
    }
    return g_wic != nullptr;
}

bool SavePng(const std::wstring& path, UINT w, UINT h, const std::vector<DWORD>& bgra) {
    if (!Wic()) return false;
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    bool ok = false;
    if (SUCCEEDED(g_wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
        SUCCEEDED(g_wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
        SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) &&
        SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(w, h))) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
        ok = SUCCEEDED(frame->SetPixelFormat(&fmt)) && fmt == GUID_WICPixelFormat32bppBGRA &&
             SUCCEEDED(frame->WritePixels(h, w * 4, w * h * 4, (BYTE*)bgra.data())) && SUCCEEDED(frame->Commit()) &&
             SUCCEEDED(enc->Commit());
    }
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    return ok;
}

bool LoadPng(const std::wstring& path, UINT& w, UINT& h, std::vector<DWORD>& bgra) {
    if (!Wic()) return false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    bool ok = false;
    if (SUCCEEDED(g_wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(g_wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(conv->GetSize(&w, &h)) && w && h && w <= 8192 && h <= 8192) {
        bgra.resize((size_t)w * h);
        ok = SUCCEEDED(conv->CopyPixels(nullptr, w * 4, w * h * 4, (BYTE*)bgra.data()));
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    return ok;
}

// Reads a texture's top level as BGRA. Returns false for formats we don't handle.
bool ReadTexture(IDirectDrawSurface7* s, UINT& w, UINT& h, std::vector<DWORD>& bgra, DDPIXELFORMAT& pf) {
    DDSURFACEDESC2 sd = {sizeof(sd)};
    if (FAILED(s->Lock(nullptr, &sd, DDLOCK_WAIT | DDLOCK_READONLY | DDLOCK_SURFACEMEMORYPTR, nullptr))) return false;
    pf = sd.ddpfPixelFormat;
    w = sd.dwWidth;
    h = sd.dwHeight;
    const DWORD bpp = pf.dwRGBBitCount;
    bool ok = (pf.dwFlags & DDPF_RGB) && (bpp == 16 || bpp == 32);
    if (ok) {
        bool alpha = (pf.dwFlags & DDPF_ALPHAPIXELS) && pf.dwRGBAlphaBitMask;
        bgra.resize((size_t)w * h);
        for (UINT y = 0; y < h; ++y) {
            const BYTE* row = static_cast<const BYTE*>(sd.lpSurface) + y * sd.lPitch;
            for (UINT x = 0; x < w; ++x) {
                DWORD px = bpp == 16 ? reinterpret_cast<const WORD*>(row)[x] : reinterpret_cast<const DWORD*>(row)[x];
                BYTE a = alpha ? Channel(px, pf.dwRGBAlphaBitMask) : 255;
                bgra[(size_t)y * w + x] = Channel(px, pf.dwBBitMask) | Channel(px, pf.dwGBitMask) << 8 |
                                          Channel(px, pf.dwRBitMask) << 16 | (DWORD)a << 24;
            }
        }
    }
    s->Unlock(nullptr);
    return ok;
}

unsigned long long HashPixels(const std::vector<DWORD>& px, UINT w, UINT h) {
    unsigned long long hv = 1469598103934665603ull ^ ((unsigned long long)w << 32 | h);
    for (DWORD v : px) {
        hv ^= v;
        hv *= 1099511628211ull;
    }
    return hv;
}

// Makes a managed 32-bit texture with a full mip chain from BGRA pixels.
IDirectDrawSurface7* MakeTexture(IDirectDrawSurface7* like, UINT w, UINT h, const std::vector<DWORD>& top) {
    IUnknown* unk = nullptr;
    IDirectDraw7* dd = nullptr;
    if (FAILED(like->GetDDInterface(reinterpret_cast<void**>(&unk))) || !unk) return nullptr;
    unk->QueryInterface(IID_IDirectDraw7, reinterpret_cast<void**>(&dd));
    unk->Release();
    if (!dd) return nullptr;
    DWORD levels = 1;
    for (UINT a = w, b = h; a > 1 || b > 1; a = std::max(1u, a / 2), b = std::max(1u, b / 2)) ++levels;
    DDSURFACEDESC2 sd = {sizeof(sd)};
    sd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT | DDSD_MIPMAPCOUNT;
    sd.dwWidth = w;
    sd.dwHeight = h;
    sd.dwMipMapCount = levels;
    sd.ddsCaps.dwCaps = DDSCAPS_TEXTURE | DDSCAPS_MIPMAP | DDSCAPS_COMPLEX;
    sd.ddsCaps.dwCaps2 = DDSCAPS2_TEXTUREMANAGE;
    sd.ddpfPixelFormat.dwSize = sizeof(DDPIXELFORMAT);
    sd.ddpfPixelFormat.dwFlags = DDPF_RGB | DDPF_ALPHAPIXELS;
    sd.ddpfPixelFormat.dwRGBBitCount = 32;
    sd.ddpfPixelFormat.dwRBitMask = 0x00FF0000;
    sd.ddpfPixelFormat.dwGBitMask = 0x0000FF00;
    sd.ddpfPixelFormat.dwBBitMask = 0x000000FF;
    sd.ddpfPixelFormat.dwRGBAlphaBitMask = 0xFF000000;
    IDirectDrawSurface7* tex = nullptr;
    HRESULT hr = dd->CreateSurface(&sd, &tex, nullptr);
    dd->Release();
    if (FAILED(hr) || !tex) {
        Log("Textures: CreateSurface %ux%u failed 0x%08lx", w, h, hr);
        return nullptr;
    }
    std::vector<DWORD> level = top, next;
    IDirectDrawSurface7* surf = tex;
    surf->AddRef();
    for (UINT lw = w, lh = h;;) {
        DDSURFACEDESC2 ld = {sizeof(ld)};
        if (SUCCEEDED(surf->Lock(nullptr, &ld, DDLOCK_WAIT | DDLOCK_WRITEONLY | DDLOCK_SURFACEMEMORYPTR, nullptr))) {
            for (UINT y = 0; y < lh; ++y) memcpy(static_cast<BYTE*>(ld.lpSurface) + y * ld.lPitch, &level[(size_t)y * lw], lw * 4);
            surf->Unlock(nullptr);
        }
        DDSCAPS2 caps = {DDSCAPS_TEXTURE | DDSCAPS_MIPMAP};
        IDirectDrawSurface7* child = nullptr;
        if (lw == 1 && lh == 1 || FAILED(surf->GetAttachedSurface(&caps, &child)) || !child) break;
        surf->Release();
        surf = child;
        // Box filter, alpha-weighted so cut-out edges don't pick up the colour of transparent texels.
        UINT nw = std::max(1u, lw / 2), nh = std::max(1u, lh / 2);
        next.assign((size_t)nw * nh, 0);
        for (UINT y = 0; y < nh; ++y)
            for (UINT x = 0; x < nw; ++x) {
                unsigned sum[4] = {}, aw = 0;
                for (UINT dy = 0; dy < 2; ++dy)
                    for (UINT dx = 0; dx < 2; ++dx) {
                        DWORD p = level[(size_t)std::min(lh - 1, y * 2 + dy) * lw + std::min(lw - 1, x * 2 + dx)];
                        unsigned a = p >> 24;
                        for (int c = 0; c < 3; ++c) sum[c] += ((p >> (c * 8)) & 255) * (a + 1);
                        sum[3] += a;
                        aw += a + 1;
                    }
                DWORD out = (DWORD)((sum[3] + 2) / 4) << 24;
                for (int c = 0; c < 3; ++c) out |= (DWORD)((sum[c] + aw / 2) / aw) << (c * 8);
                next[(size_t)y * nw + x] = out;
            }
        level.swap(next);
        lw = nw;
        lh = nh;
    }
    surf->Release();
    return tex;
}

void ScanTextureFolder() {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((g_texDir + L"*.png").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        // <W>x<H>_<16 hex digits>[anything].png
        const wchar_t* u = wcschr(fd.cFileName, L'_');
        if (!u || wcslen(u + 1) < 16) continue;
        wchar_t hex[17] = {};
        wcsncpy(hex, u + 1, 16);
        wchar_t* end = nullptr;
        unsigned long long hv = _wcstoui64(hex, &end, 16);
        if (end != hex + 16) continue;
        g_texFiles[hv] = g_texDir + fd.cFileName;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

HRESULT WINAPI hLoad(IDirect3DDevice7* d, LPDIRECTDRAWSURFACE7 dst, LPPOINT pt, LPDIRECTDRAWSURFACE7 src, LPRECT r, DWORD flags) {
    HRESULT hr = oLoad(d, dst, pt, src, r, flags);
    InterlockedIncrement(&g_texLoads);
    if (FAILED(hr) || !dst || !src || !(g_texDump || !g_texFiles.empty() || CompactHudActive())) return hr;
    if ((pt && (pt->x || pt->y)) || r) {
        if (Budget("tex-partial", 10)) Log("Textures: partial Load (point %p rect %p) - not tracked", pt, r);
        g_texHash.erase(dst);
        return hr;
    }
    UINT w, h;
    std::vector<DWORD> px;
    DDPIXELFORMAT pf;
    if (!ReadTexture(src, w, h, px, pf)) {
        if (Budget("tex-format", 10)) Log("Textures: unsupported format flags=0x%lx bpp=%lu", pf.dwFlags, pf.dwRGBBitCount);
        g_texHash.erase(dst);
        return hr;
    }
    unsigned long long hv = HashPixels(px, w, h);
    g_texHash[dst] = hv;
    if (g_texDump && g_texDumped.insert(hv).second) {
        char name[64];
        sprintf(name, "%ux%u_%016llx", w, h, hv);
        DDCOLORKEY ck;
        bool keyed = SUCCEEDED(src->GetColorKey(DDCKEY_SRCBLT, &ck));
        if (Budget("tex-fmt-log", 8))
            Log("Textures: %s bpp=%lu r=%08lx g=%08lx b=%08lx a=%08lx colorkey=%d", name, pf.dwRGBBitCount, pf.dwRBitMask,
                pf.dwGBitMask, pf.dwBBitMask, (pf.dwFlags & DDPF_ALPHAPIXELS) ? pf.dwRGBAlphaBitMask : 0, keyed);
        std::wstring path = g_texDir + L"dump\\";
        CreateDirectoryW(g_texDir.c_str(), nullptr);
        CreateDirectoryW(path.c_str(), nullptr);
        path += std::wstring(name, name + strlen(name)) + L".png";
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && !SavePng(path, w, h, px))
            Log("Textures: could not save %s", name);
    }
    return hr;
}

HRESULT WINAPI hSetTexture(IDirect3DDevice7* d, DWORD stage, LPDIRECTDRAWSURFACE7 tex) {
    if (stage == 0) g_curTex0 = tex;
    if (tex && stage == 0 && CompactHudActive()) {
        auto h = g_texHash.find(tex);
        if (h != g_texHash.end() && IsHudPanelTexture(h->second)) g_hudSeen = true;
    }
    if (tex && !g_texFiles.empty()) {
        auto h = g_texHash.find(tex);
        if (h != g_texHash.end()) {
            auto made = g_texMade.find(h->second);
            if (made == g_texMade.end()) {
                IDirectDrawSurface7* rep = nullptr;
                auto file = g_texFiles.find(h->second);
                if (file != g_texFiles.end()) {
                    UINT w, hh;
                    std::vector<DWORD> px;
                    if (LoadPng(file->second, w, hh, px)) rep = MakeTexture(tex, w, hh, px);
                    Log("Textures: replacement %s %s", Narrow(file->second.substr(g_texDir.size())).c_str(), rep ? "loaded" : "FAILED");
                }
                made = g_texMade.emplace(h->second, rep).first;
            }
            if (made->second) {
                InterlockedIncrement(&g_texSwaps);
                return oSetTexture(d, stage, made->second);
            }
        }
    }
    return oSetTexture(d, stage, tex);
}

// ---- frame map ("drawlog" test step) ----
// Logs each draw of one frame: primitive count, layer (2D/3D), depth slice, the box it
// covers on the game's 640x480 screen (vertices through the game's own world, view and
// projection matrices) and its texture's content hash (= the texture dump file name).
DWORD FvfStride(DWORD fvf) {
    DWORD s = 0;
    switch (fvf & D3DFVF_POSITION_MASK) {
        case D3DFVF_XYZ: s = 12; break;
        case D3DFVF_XYZRHW: s = 16; break;
        case D3DFVF_XYZB1: s = 16; break;
        case D3DFVF_XYZB2: s = 20; break;
        case D3DFVF_XYZB3: s = 24; break;
        case D3DFVF_XYZB4: s = 28; break;
        case D3DFVF_XYZB5: s = 32; break;
    }
    if (fvf & D3DFVF_NORMAL) s += 12;
    if (fvf & D3DFVF_RESERVED1) s += 4;
    if (fvf & D3DFVF_DIFFUSE) s += 4;
    if (fvf & D3DFVF_SPECULAR) s += 4;
    DWORD tc = (fvf & D3DFVF_TEXCOUNT_MASK) >> D3DFVF_TEXCOUNT_SHIFT;
    for (DWORD i = 0; i < tc; ++i) {
        DWORD fmt = (fvf >> (16 + i * 2)) & 3;  // 0 = 2 floats, 1 = 3, 2 = 4, 3 = 1
        s += fmt == 0 ? 8 : fmt == 1 ? 12 : fmt == 2 ? 16 : 4;
    }
    return s;
}

D3DMATRIX MatMul(const D3DMATRIX& a, const D3DMATRIX& b) {
    D3DMATRIX r;
    auto A = reinterpret_cast<const float(*)[4]>(&a);
    auto B = reinterpret_cast<const float(*)[4]>(&b);
    auto R = reinterpret_cast<float(*)[4]>(&r);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += A[i][k] * B[k][j];
            R[i][j] = s;
        }
    return r;
}

// The screen box (game pixels) a draw covers, through the game's own matrices and viewport.
// Unknown when the vertices can't be read or some are behind the camera.
Box BoxOf(DWORD fvf, const BYTE* verts, DWORD count) {
    Box b = {1e9f, 1e9f, -1e9f, -1e9f, false};
    DWORD stride = FvfStride(fvf);
    if (!verts || !stride || !count) return b;
    bool rhw = (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
    D3DMATRIX wvp = MatMul(MatMul(g_lastWorld, g_lastView), g_lastProj);
    for (DWORD i = 0; i < count; ++i) {
        const float* p = reinterpret_cast<const float*>(verts + i * stride);
        float sx = p[0], sy = p[1];
        if (!rhw) {
            float cx = p[0] * wvp._11 + p[1] * wvp._21 + p[2] * wvp._31 + wvp._41;
            float cy = p[0] * wvp._12 + p[1] * wvp._22 + p[2] * wvp._32 + wvp._42;
            float cw = p[0] * wvp._14 + p[1] * wvp._24 + p[2] * wvp._34 + wvp._44;
            if (cw <= 1e-6f) return b;  // unknown
            sx = g_lastVp.dwX + (cx / cw + 1) * 0.5f * g_lastVp.dwWidth;
            sy = g_lastVp.dwY + (1 - cy / cw) * 0.5f * g_lastVp.dwHeight;
        }
        b.x0 = std::min(b.x0, sx), b.x1 = std::max(b.x1, sx), b.y0 = std::min(b.y0, sy), b.y1 = std::max(b.y1, sy);
    }
    // A line has no width (or height): give every box a 2-pixel margin so it survives the
    // pass clipping (the drag-select rectangle is four such lines).
    b.x0 -= 2, b.y0 -= 2, b.x1 += 2, b.y1 += 2;
    b.known = true;
    return b;
}

Box BoxOfVB(LPDIRECT3DVERTEXBUFFER7 vb, DWORD start, DWORD n) {
    Box b = {0, 0, 0, 0, false};
    if (!vb) return b;
    D3DVERTEXBUFFERDESC desc = {sizeof(desc)};
    vb->GetVertexBufferDesc(&desc);
    if (desc.dwCaps & D3DVBCAPS_OPTIMIZED) return b;  // can't be read
    void* data = nullptr;
    DWORD size = 0;
    // Never wait: a buffer still in use counts as unknown (waiting on it could hang).
    if (FAILED(vb->Lock(DDLOCK_READONLY | DDLOCK_NOSYSLOCK | DDLOCK_DONOTWAIT, &data, &size)) || !data) return b;
    b = BoxOf(desc.dwFVF, static_cast<const BYTE*>(data) + start * FvfStride(desc.dwFVF), n);
    vb->Unlock();
    return b;
}

void LogDrawCall(const char* kind, DWORD fvf, const BYTE* verts, DWORD count, DWORD prims) {
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    DWORD stride = FvfStride(fvf);
    bool rhw = (fvf & D3DFVF_POSITION_MASK) == D3DFVF_XYZRHW;
    D3DMATRIX wvp = MatMul(MatMul(g_lastWorld, g_lastView), g_lastProj);
    DWORD behind = 0;
    for (DWORD i = 0; verts && stride && i < count; ++i) {
        const float* p = reinterpret_cast<const float*>(verts + i * stride);
        float sx, sy;
        if (rhw) {
            sx = p[0];
            sy = p[1];
        } else {
            float cx = p[0] * wvp._11 + p[1] * wvp._21 + p[2] * wvp._31 + wvp._41;
            float cy = p[0] * wvp._12 + p[1] * wvp._22 + p[2] * wvp._32 + wvp._42;
            float cw = p[0] * wvp._14 + p[1] * wvp._24 + p[2] * wvp._34 + wvp._44;
            if (cw <= 1e-6f) {
                ++behind;
                continue;
            }
            sx = g_lastVp.dwX + (cx / cw + 1) * 0.5f * g_lastVp.dwWidth;
            sy = g_lastVp.dwY + (1 - cy / cw) * 0.5f * g_lastVp.dwHeight;
        }
        x0 = std::min(x0, sx), x1 = std::max(x1, sx), y0 = std::min(y0, sy), y1 = std::max(y1, sy);
    }
    bool ortho = g_lastProj._34 == 0.0f && g_lastProj._44 == 1.0f;
    unsigned long long hash = 0;
    if (g_curTex0) {
        auto h = g_texHash.find(g_curTex0);
        if (h != g_texHash.end()) hash = h->second;
    }
    DDSURFACEDESC2 td = {sizeof(td)};
    if (g_curTex0) g_curTex0->GetSurfaceDesc(&td);
    Log("draw %3u %-5s %s%s%s%s z%.3f fvf 0x%03lx prims %4lu verts %4lu box %6.1f,%6.1f..%6.1f,%6.1f%s tex %lux%lu_%016llx",
        g_drawLogIndex++, kind, rhw ? "RHW" : ortho ? "2D" : "3D", g_projKind == kProjWorld ? "-world" : g_projKind == kProjHud3D ? "-other" : "",
        g_measuring ? "-measure" : "", IdentityView() ? (g_lastVp.dvMinZ < 0.5f ? "-overlay" : "-idview") : "", g_lastVp.dvMinZ, fvf, prims, count, x0, y0, x1, y1,
        behind ? " (some behind)" : "", g_curTex0 ? td.dwWidth : 0, g_curTex0 ? td.dwHeight : 0, hash);
    // 3D draws: the lighting and colour state (how terrain gets its fog-of-war darkness).
    if (g_logDev && !rhw && !ortho) {
        DWORD rs[8] = {};
        const D3DRENDERSTATETYPE ids[8] = {D3DRENDERSTATE_LIGHTING, D3DRENDERSTATE_COLORVERTEX, D3DRENDERSTATE_DIFFUSEMATERIALSOURCE,
                                           D3DRENDERSTATE_AMBIENTMATERIALSOURCE, D3DRENDERSTATE_AMBIENT, D3DRENDERSTATE_FOGENABLE,
                                           D3DRENDERSTATE_FOGCOLOR, D3DRENDERSTATE_TEXTUREFACTOR};
        for (int k = 0; k < 8; ++k) g_logDev->GetRenderState(ids[k], &rs[k]);
        DWORD ts[6] = {};
        g_logDev->GetTextureStageState(0, D3DTSS_COLOROP, &ts[0]);
        g_logDev->GetTextureStageState(0, D3DTSS_COLORARG1, &ts[1]);
        g_logDev->GetTextureStageState(0, D3DTSS_COLORARG2, &ts[2]);
        g_logDev->GetTextureStageState(1, D3DTSS_COLOROP, &ts[3]);
        g_logDev->GetTextureStageState(1, D3DTSS_COLORARG1, &ts[4]);
        g_logDev->GetTextureStageState(1, D3DTSS_COLORARG2, &ts[5]);
        D3DMATERIAL7 m = {};
        g_logDev->GetMaterial(&m);
        Log("     light %lu colorvertex %lu diffsrc %lu ambsrc %lu ambient %08lx fog %lu/%08lx tfactor %08lx | ts0 %lu(%lu,%lu) ts1 %lu(%lu,%lu) | "
            "mat d %.2f,%.2f,%.2f a %.2f,%.2f,%.2f e %.2f,%.2f,%.2f",
            rs[0], rs[1], rs[2], rs[3], rs[4], rs[5], rs[6], rs[7], ts[0], ts[1], ts[2], ts[3], ts[4], ts[5], m.diffuse.r, m.diffuse.g,
            m.diffuse.b, m.ambient.r, m.ambient.g, m.ambient.b, m.emissive.r, m.emissive.g, m.emissive.b);
        if (verts && (fvf & D3DFVF_DIFFUSE) && count) {
            // Vertex colours: min / max luminance and a few samples.
            DWORD off = 12 + ((fvf & D3DFVF_NORMAL) ? 12 : 0);
            int lo = 999, hi = -1;
            for (DWORD i = 0; i < count; ++i) {
                DWORD c = *reinterpret_cast<const DWORD*>(verts + i * stride + off);
                int l = (((c >> 16) & 255) + ((c >> 8) & 255) + (c & 255)) / 3;
                lo = std::min(lo, l), hi = std::max(hi, l);
            }
            Log("     vertex colour luminance %d..%d (first %08lx)", lo, hi, *reinterpret_cast<const DWORD*>(verts + off));
        }
    }
}

void LogDrawVB(const char* kind, LPDIRECT3DVERTEXBUFFER7 vb, DWORD start, DWORD n, DWORD prims) {
    if (!vb) return;
    D3DVERTEXBUFFERDESC desc = {sizeof(desc)};
    vb->GetVertexBufferDesc(&desc);
    void* data = nullptr;
    DWORD size = 0;
    HRESULT hr = (desc.dwCaps & D3DVBCAPS_OPTIMIZED) ? E_FAIL : vb->Lock(DDLOCK_READONLY | DDLOCK_NOSYSLOCK | DDLOCK_DONOTWAIT, &data, &size);
    if (FAILED(hr) || !data) {
        LogDrawCall(kind, desc.dwFVF, nullptr, n, prims);  // optimized mesh: everything but the box
        return;
    }
    LogDrawCall(kind, desc.dwFVF, static_cast<const BYTE*>(data) + start * FvfStride(desc.dwFVF), n, prims);
    vb->Unlock();
}

DWORD PrimCount(D3DPRIMITIVETYPE t, DWORD n) {
    switch (t) {
        case D3DPT_TRIANGLELIST: return n / 3;
        case D3DPT_TRIANGLESTRIP:
        case D3DPT_TRIANGLEFAN: return n > 2 ? n - 2 : 0;
        case D3DPT_LINELIST: return n / 2;
        case D3DPT_LINESTRIP: return n > 1 ? n - 1 : 0;
        default: return n;
    }
}

// A new surface may reuse the address of a released texture: forget what we knew.
void ForgetTexture(IDirectDrawSurface7* s) { g_texHash.erase(s); }

void HookDeviceActivity(IDirect3DDevice7* dev) {
    HookVtable(dev, 5, hBeginScene, oBeginScene);
    if (g_texDump || g_texReplace || CompactHudActive()) {
        HookVtable(dev, 43, hLoad, oLoad);
        if (g_texReplace || CompactHudActive()) HookVtable(dev, 35, hSetTexture, oSetTexture);
        Log("Textures: dump %d, replace %d (%u replacement file(s))", g_texDump, g_texReplace, (unsigned)g_texFiles.size());
    }
}

// "Do I still own the screen?" checks. The game asked for exclusive full screen; dgVoodoo
// answers "lost" while its window isn't in front, and the game then spins on these calls
// (tens of thousands per second) without rendering. When dgVoodoo runs windowed under
// fcfix's window management nothing is really lost, so answer "fine". Headless runs are
// never in front, so the same applies.
bool g_headlessFlag();
using IsLost_t = HRESULT(WINAPI*)(IDirectDrawSurface7*);
using TestCoop_t = HRESULT(WINAPI*)(IDirectDraw7*);
IsLost_t oIsLost;
TestCoop_t oTestCoop;
volatile LONG g_lostReports;

// FCFIX_TEST_NO_FAKE=1 turns this off to reproduce the original lost-mode spin in tests.
bool FakeNotLost() {
    static int noFake = -1;
    if (noFake < 0) {
        char v[4];
        noFake = GetEnvironmentVariableA("FCFIX_TEST_NO_FAKE", v, sizeof(v)) && v[0] == '1';
    }
    return !noFake && (g_headlessFlag() || g_manageWindow);
}

HRESULT WINAPI hIsLost(IDirectDrawSurface7* s) {
    HRESULT hr = oIsLost(s);
    if (hr != DD_OK) {
        InterlockedIncrement(&g_lostReports);
        if (Budget("islost", 5)) Log("IsLost -> 0x%08lx%s", hr, FakeNotLost() ? " (reporting OK)" : "");
        if (FakeNotLost()) hr = DD_OK;
    }
    return hr;
}
HRESULT WINAPI hTestCoop(IDirectDraw7* dd) {
    HRESULT hr = oTestCoop(dd);
    if (hr != DD_OK) {
        InterlockedIncrement(&g_lostReports);
        if (Budget("testcoop", 5)) Log("TestCooperativeLevel -> 0x%08lx%s", hr, FakeNotLost() ? " (reporting OK)" : "");
        if (FakeNotLost()) hr = DD_OK;
    }
    return hr;
}

void HookSurface(IDirectDrawSurface7* s) {
    HookVtable(s, 24, hIsLost, oIsLost);
    HookVtable(s, 5, hBlt, oBlt);
    HookVtable(s, 7, hBltFast, oBltFast);
    HookVtable(s, 11, hFlip, oFlip);
    HookVtable(s, 25, hLock, oLock);
}

// ---------------------------------------------------------------------------------------
// Direct3D 7

using CreateDevice_t = HRESULT(WINAPI*)(IDirect3D7*, REFCLSID, LPDIRECTDRAWSURFACE7, LPDIRECT3DDEVICE7*);
CreateDevice_t oCreateDevice;

HRESULT WINAPI hCreateDevice(IDirect3D7* d3d, REFCLSID cls, LPDIRECTDRAWSURFACE7 target, LPDIRECT3DDEVICE7* out) {
    HRESULT hr = oCreateDevice(d3d, cls, target, out);
    const char* name = cls == IID_IDirect3DTnLHalDevice ? "TnLHal" : cls == IID_IDirect3DHALDevice ? "HAL" : cls == IID_IDirect3DRGBDevice ? "RGB" : "other";
    DDSURFACEDESC2 sd = {sizeof(sd)};
    if (target) target->GetSurfaceDesc(&sd);
    Log("IDirect3D7::CreateDevice(%s, target %lux%lu) hr=0x%08lx", name, sd.dwWidth, sd.dwHeight, hr);
    if (SUCCEEDED(hr) && out && *out) HookDevice(*out);
    return hr;
}

// ---------------------------------------------------------------------------------------
// DirectDraw 7

using QueryInterface_t = HRESULT(WINAPI*)(IUnknown*, REFIID, void**);
using EnumDisplayModes_t = HRESULT(WINAPI*)(IDirectDraw7*, DWORD, LPDDSURFACEDESC2, LPVOID, LPDDENUMMODESCALLBACK2);
using SetDisplayMode_t = HRESULT(WINAPI*)(IDirectDraw7*, DWORD, DWORD, DWORD, DWORD, DWORD);
using CreateSurface_t = HRESULT(WINAPI*)(IDirectDraw7*, LPDDSURFACEDESC2, LPDIRECTDRAWSURFACE7*, IUnknown*);
using SetCooperativeLevel_t = HRESULT(WINAPI*)(IDirectDraw7*, HWND, DWORD);

QueryInterface_t oDDQueryInterface;
EnumDisplayModes_t oEnumDisplayModes;
SetDisplayMode_t oSetDisplayMode;
CreateSurface_t oCreateSurface;
SetCooperativeLevel_t oSetCooperativeLevel;

struct EnumCtx {
    LPDDENUMMODESCALLBACK2 cb;
    LPVOID ctx;
    int index;
};

HRESULT WINAPI EnumModesThunk(LPDDSURFACEDESC2 sd, LPVOID p) {
    auto* e = static_cast<EnumCtx*>(p);
    HRESULT r = e->cb(sd, e->ctx);
    if (Budget("modes", 400))
        Log("  mode #%d %lux%lux%lu %luHz -> app says %s", e->index, sd->dwWidth, sd->dwHeight,
            sd->ddpfPixelFormat.dwRGBBitCount, sd->dwRefreshRate, r == DDENUMRET_OK ? "continue" : "stop");
    ++e->index;
    return r;
}

HRESULT WINAPI hEnumDisplayModes(IDirectDraw7* dd, DWORD flags, LPDDSURFACEDESC2 filter, LPVOID ctx, LPDDENUMMODESCALLBACK2 cb) {
    Log("IDirectDraw7::EnumDisplayModes(flags=0x%lx)", flags);
    EnumCtx e = {cb, ctx, 0};
    HRESULT hr = oEnumDisplayModes(dd, flags, filter, &e, cb ? EnumModesThunk : nullptr);
    Log("EnumDisplayModes done: %d modes, hr=0x%08lx", e.index, hr);
    return hr;
}

HRESULT WINAPI hSetDisplayMode(IDirectDraw7* dd, DWORD w, DWORD h, DWORD bpp, DWORD hz, DWORD flags) {
    HRESULT hr = oSetDisplayMode(dd, w, h, bpp, hz, flags);
    Log("IDirectDraw7::SetDisplayMode(%lux%lux%lu, %luHz) hr=0x%08lx", w, h, bpp, hz, hr);
    // A mode change makes the game and dgVoodoo resize the window; put ours back after.
    RequestWindowMode();
    return hr;
}

bool g_headless = false;  // FCFIX_HEADLESS=1: running on a hidden desktop
bool g_headlessFlag() { return g_headless; }

// ---- message-loop diagnostics ----
using GetMessageA_t = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT);
using PeekMessageA_t = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT);
GetMessageA_t oGetMessageA;
PeekMessageA_t oPeekMessageA;
volatile LONG g_getMsg, g_peekMsg;
volatile LONG g_acquireFails, g_stateFails;
volatile LONG g_getStateCalls, g_getDataCalls;

BOOL WINAPI hGetMessageA(LPMSG m, HWND w, UINT a, UINT b) {
    InterlockedIncrement(&g_getMsg);
    return oGetMessageA(m, w, a, b);
}
void UpdateMouseClip();

DWORD g_mainThreadId = 0;  // the thread running the game's message loop (hang watchdog)

// Hang watchdog (MonitorThread): when no frame was finished for a few seconds, log where
// the main thread is (instruction pointer and the EBP-chained return addresses).
void LogStuckMainThread() {
    if (!g_mainThreadId) return;
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, g_mainThreadId);
    if (!t) return;
    // Never log (or take any lock) while the main thread is suspended: it may hold the log's
    // lock. Collect the addresses first, resume, then log.
    DWORD addrs[17];
    int n = 0;
    if (SuspendThread(t) != (DWORD)-1) {
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(t, &c)) {
            addrs[n++] = c.Eip;
            DWORD ebp = c.Ebp;
            for (int i = 0; i < 16 && ebp && !IsBadReadPtr(reinterpret_cast<void*>(ebp), 8); ++i) {
                addrs[n++] = reinterpret_cast<DWORD*>(ebp)[1];
                DWORD next = reinterpret_cast<DWORD*>(ebp)[0];
                if (next <= ebp) break;
                ebp = next;
            }
        }
        ResumeThread(t);
    }
    CloseHandle(t);
    for (int i = 0; i < n; ++i) {
        HMODULE mod = nullptr;
        char name[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(addrs[i]), &mod))
            GetModuleFileNameA(mod, name, MAX_PATH);
        Log("HANG: %s %08lx (%s+0x%lx)", i ? "  called from" : "main thread at", addrs[i],
            strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name, addrs[i] - (DWORD)mod);
    }
}

BOOL WINAPI hPeekMessageA(LPMSG m, HWND w, UINT a, UINT b, UINT r) {
    InterlockedIncrement(&g_peekMsg);
    if (!g_mainThreadId) g_mainThreadId = GetCurrentThreadId();
    PinGameThread("main");
    MaybePauseInBackground();
    UpdateMouseClip();
    return oPeekMessageA(m, w, a, b, r);
}

HWND g_gameWnd;
void QueueMouse(DWORD ofs, DWORD data);  // with the DirectInput hooks below

// Input script, FCFIX_INPUT: comma-separated "<ms>:<action>" items, run in order, where
// <ms> counts from when the game window is set up. Actions:
//   key=<vk>          press and release a virtual key (decimal, e.g. 27 = Esc, 13 = Enter)
//   click             left mouse button down and up
//   move=<dx>/<dy>    relative mouse move in mickeys
//   blur=<ms>         act as if the game window were in the background for <ms> (pause test)
//   cursor=<x>/<y>    simulated Windows cursor at 640x480 picture coords, -1/-1 = outside
//                     (free-cursor test; needs FCFIX_FREE_CURSOR=1)
struct InputStep {
    DWORD at;
    char action[64];
};
std::vector<InputStep> g_inputSteps;
// "cursor=x/y": simulated Windows cursor for the free-cursor code (640x480 picture coords).
bool g_testCursorSet = false;
LONG g_testCursorX, g_testCursorY;
volatile LONG g_presentShot = 0;  // "pshot" pending: the step's time in ms (saved at the next Present)

void ParseInputScript(char* s) {
    for (char* tok = strtok(s, ","); tok; tok = strtok(nullptr, ",")) {
        InputStep st = {};
        char* colon = strchr(tok, ':');
        if (!colon) continue;
        *colon = 0;
        st.at = (DWORD)atoi(tok);
        strncpy(st.action, colon + 1, sizeof(st.action) - 1);
        g_inputSteps.push_back(st);
    }
}

void SendKey(int vk) {
    UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    PostMessageW(g_gameWnd, WM_KEYDOWN, vk, 1 | (scan << 16));
    if (vk >= 0x20 || vk == VK_RETURN || vk == VK_ESCAPE) PostMessageW(g_gameWnd, WM_CHAR, vk, 1 | (scan << 16));
    Sleep(60);
    PostMessageW(g_gameWnd, WM_KEYUP, vk, 1 | (scan << 16) | 0xC0000000);
}

volatile bool g_watchArmRequested = false;  // "watcharm" input step

void RunInputStep(const InputStep& st) {
    if (strncmp(st.action, "key=", 4) == 0) {
        SendKey(atoi(st.action + 4));
    } else if (strcmp(st.action, "click") == 0) {
        QueueMouse(DIMOFS_BUTTON0, 0x80);
        Sleep(120);
        QueueMouse(DIMOFS_BUTTON0, 0x00);
    } else if (strcmp(st.action, "dclick") == 0) {
        for (int i = 0; i < 2; ++i) {
            QueueMouse(DIMOFS_BUTTON0, 0x80);
            Sleep(70);
            QueueMouse(DIMOFS_BUTTON0, 0x00);
            Sleep(90);
        }
    } else if (strncmp(st.action, "wmdbl=", 6) == 0) {
        // Windows double-click at game coordinates x/y (640x480 space, scaled to the client).
        int gx = 0, gy = 0;
        sscanf(st.action + 6, "%d/%d", &gx, &gy);
        RECT rc;
        GetClientRect(g_gameWnd, &rc);
        LPARAM pos = MAKELPARAM(gx * rc.right / 640, gy * rc.bottom / 480);
        PostMessageW(g_gameWnd, WM_MOUSEMOVE, 0, pos);
        PostMessageW(g_gameWnd, WM_LBUTTONDOWN, MK_LBUTTON, pos);
        PostMessageW(g_gameWnd, WM_LBUTTONUP, 0, pos);
        PostMessageW(g_gameWnd, WM_LBUTTONDBLCLK, MK_LBUTTON, pos);
        PostMessageW(g_gameWnd, WM_LBUTTONUP, 0, pos);
    } else if (strncmp(st.action, "type=", 5) == 0) {
        for (const char* c = st.action + 5; *c; ++c) {
            PostMessageA(g_gameWnd, WM_CHAR, (WPARAM)(unsigned char)*c, 1);
            Sleep(40);
        }
    } else if (strcmp(st.action, "altf4") == 0) {
        UINT scan = MapVirtualKeyW(VK_F4, MAPVK_VK_TO_VSC);
        PostMessageW(g_gameWnd, WM_SYSKEYDOWN, VK_F4, 1 | (scan << 16) | (1 << 29));
    } else if (strncmp(st.action, "blur=", 5) == 0) {
        g_testBlurUntil = GetTickCount() + (DWORD)atoi(st.action + 5);
    } else if (strcmp(st.action, "down") == 0 || strcmp(st.action, "up") == 0) {
        // Left button down / up on its own (drags: down, cursor=..., up).
        QueueMouse(DIMOFS_BUTTON0, st.action[0] == 'd' ? 0x80 : 0x00);
    } else if (strncmp(st.action, "hold=", 5) == 0) {
        // hold=<vk>/<ms>: key down for that long, with auto-repeat like a held key.
        int vk = 0, ms = 0;
        sscanf(st.action + 5, "%d/%d", &vk, &ms);
        UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        auto qms = [] {
            LARGE_INTEGER q, f;
            QueryPerformanceCounter(&q);
            QueryPerformanceFrequency(&f);
            return q.QuadPart * 1000.0 / f.QuadPart;
        };
        Log("keydown %d t=%.1fms", vk, qms());
        PostMessageW(g_gameWnd, WM_KEYDOWN, vk, 1 | (scan << 16));
        for (int t = 0; t < ms; t += 50) {
            Sleep(50);
            PostMessageW(g_gameWnd, WM_KEYDOWN, vk, 1 | (scan << 16) | (1 << 30));
        }
        PostMessageW(g_gameWnd, WM_KEYUP, vk, 1 | (scan << 16) | 0xC0000000);
        Log("keyup %d t=%.1fms", vk, qms());
    } else if (strcmp(st.action, "altenter") == 0) {
        UINT scan = MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC);
        PostMessageW(g_gameWnd, WM_SYSKEYDOWN, VK_RETURN, 1 | (scan << 16) | (1 << 29));
        Sleep(60);
        PostMessageW(g_gameWnd, WM_SYSKEYUP, VK_RETURN, 1 | (scan << 16) | (1 << 29) | 0xC0000000);
    } else if (strncmp(st.action, "wmclick=", 8) == 0) {
        // Windows left click at game coordinates x/y (what a real click sends with FreeCursor).
        int gx = 0, gy = 0;
        sscanf(st.action + 8, "%d/%d", &gx, &gy);
        RECT rc;
        GetClientRect(g_gameWnd, &rc);
        LPARAM pos = MAKELPARAM(gx * rc.right / 640, gy * rc.bottom / 480);
        PostMessageW(g_gameWnd, WM_MOUSEMOVE, 0, pos);
        PostMessageW(g_gameWnd, WM_LBUTTONDOWN, MK_LBUTTON, pos);
        QueueMouse(DIMOFS_BUTTON0, 0x80);
        Sleep(120);
        PostMessageW(g_gameWnd, WM_LBUTTONUP, 0, pos);
        QueueMouse(DIMOFS_BUTTON0, 0x00);
    } else if (strcmp(st.action, "watcharm") == 0) {
        g_watchArmRequested = true;  // FCFIX_WATCH_MASTER: arm on the camera in use now
    } else if (strcmp(st.action, "drawlog") == 0) {
        InterlockedExchange(&g_drawLogRequest, 1);
    } else if (strcmp(st.action, "pshot") == 0) {
        InterlockedExchange(&g_presentShot, (LONG)st.at);
    } else if (strncmp(st.action, "cursor=", 7) == 0) {
        // Simulated Windows cursor at x/y (640x480 picture coords; -1/-1 = outside the window).
        sscanf(st.action + 7, "%ld/%ld", &g_testCursorX, &g_testCursorY);
        g_testCursorSet = true;
    } else if (strncmp(st.action, "move=", 5) == 0) {
        int dx = 0, dy = 0;
        sscanf(st.action + 5, "%d/%d", &dx, &dy);
        QueueMouse(DIMOFS_X, (DWORD)dx);
        QueueMouse(DIMOFS_Y, (DWORD)dy);
    }
    Log("input: %s (t=%lums)", st.action, st.at);
}

DWORD WINAPI MonitorThread(LPVOID) {
    DWORD lastReport = GetTickCount(), start = 0;
    size_t next = 0;
    for (;;) {
        Sleep(20);
        if (g_gameWnd && !start) start = GetTickCount();
        while (start && next < g_inputSteps.size() && GetTickCount() - start >= g_inputSteps[next].at)
            RunInputStep(g_inputSteps[next++]);
        // Hang watchdog: no finished frame for 4 s while running (not paused) -> log where.
        static unsigned lastFrames = 0;
        static DWORD lastChange = GetTickCount(), hangLogs = 0;
        if (g_frames != lastFrames || g_paused) {
            lastFrames = g_frames;
            lastChange = GetTickCount();
        } else if (g_frames > 100 && GetTickCount() - lastChange > 4000 && hangLogs < 3) {
            ++hangLogs;
            lastChange = GetTickCount();
            LogStuckMainThread();
        }
        if ((g_headless || g_frames < 2000 || g_audioLog) && GetTickCount() - lastReport >= 3000) {
            lastReport = GetTickCount();
            if (g_audioLog) ReportMusicStreams();
            Log("loop (3s): GetMessage=%ld PeekMessage=%ld frames=%u acquireFails=%ld inputReadFails=%ld locks=%ld diState=%ld lost=%ld",
                InterlockedExchange(&g_getMsg, 0), InterlockedExchange(&g_peekMsg, 0), g_frames,
                InterlockedExchange(&g_acquireFails, 0), InterlockedExchange(&g_stateFails, 0),
                InterlockedExchange(&g_locks, 0), InterlockedExchange(&g_getStateCalls, 0),
                InterlockedExchange(&g_lostReports, 0));
        }
    }
}

// ---------------------------------------------------------------------------------------
// Display: window modes, Alt+Enter, pause in background.
//
// The launcher runs dgVoodoo windowed and fcfix owns the game's window:
//   * borderless full screen (a popup covering the monitor) or a normal Windows window
//     (resizable, minimise/maximise, snap), switched with Alt+Enter; maximise = full screen;
//   * the game's and dgVoodoo's own attempts to move, resize or restyle the window are
//     overruled in its window procedure;
//   * while the window isn't in front the game is frozen: its message loop waits, its
//     clocks (timeGetTime/GetTickCount/QueryPerformanceCounter) and multimedia timers are
//     held, and Miles is muted. Nothing in the game moves on, so nothing jumps afterwards.

const DWORD kWindowedStyle = WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN;
const DWORD kFullscreenStyle = WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN;
// Never topmost, and no extra edges (they put a 2-pixel frame around the full-screen picture).
const DWORD kStrippedExStyles = WS_EX_TOPMOST | WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE;
const UINT WM_FCFIX_APPLY = WM_APP + 0x4643;  // "FC": (re)apply the window mode

bool g_fullscreen = true;     // current mode
RECT g_windowedRect = {};     // window rect in windowed mode (empty = pick one)
bool g_allowWindowChange = false;
bool g_inSizeMove = false;
WNDPROC g_gameWndProc;        // the game's own window procedure

float DisplayAspect() { return g_wideScale != 1.0f ? (4.0f / 3.0f) / g_wideScale : 4.0f / 3.0f; }

RECT MonitorArea(HWND w, bool workArea) {
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), &mi);
    return workArea ? mi.rcWork : mi.rcMonitor;
}

RECT DefaultWindowedRect(HWND w) {
    RECT wa = MonitorArea(w, true);
    int availW = wa.right - wa.left, availH = wa.bottom - wa.top;
    int ch = availH * 3 / 4, cw = (int)(ch * DisplayAspect());
    if (cw > availW * 9 / 10) {
        cw = availW * 9 / 10;
        ch = (int)(cw / DisplayAspect());
    }
    RECT r = {0, 0, cw, ch};
    AdjustWindowRectEx(&r, kWindowedStyle, FALSE, 0);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    int x = wa.left + (availW - ww) / 2, y = wa.top + (availH - wh) / 2;
    return {x, y, x + ww, y + wh};
}

RECT DesiredRect(HWND w) {
    if (g_fullscreen) return MonitorArea(w, false);
    if (IsRectEmpty(&g_windowedRect)) g_windowedRect = DefaultWindowedRect(w);
    return g_windowedRect;
}

void ApplyWindowMode() {
    HWND w = g_gameWnd;
    if (!w || !g_manageWindow) return;
    RECT r = DesiredRect(w);
    g_allowWindowChange = true;
    SetWindowLongA(w, GWL_STYLE, (LONG)(g_fullscreen ? kFullscreenStyle : kWindowedStyle));
    SetWindowLongA(w, GWL_EXSTYLE, GetWindowLongA(w, GWL_EXSTYLE) & ~kStrippedExStyles);
    SetWindowPos(w, HWND_NOTOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    g_allowWindowChange = false;
    Log("Window: %s %ldx%ld at %ld,%ld", g_fullscreen ? "borderless full screen" : "windowed", r.right - r.left,
        r.bottom - r.top, r.left, r.top);
}

void RequestWindowMode() {
    if (g_manageWindow && g_gameWnd) PostMessageA(g_gameWnd, WM_FCFIX_APPLY, 0, 0);
}

void SetFullscreen(bool on) {
    if (on == g_fullscreen) return;
    // Leaving windowed mode: remember where the window was, to go back there later.
    if (on && !IsIconic(g_gameWnd)) GetWindowRect(g_gameWnd, &g_windowedRect);
    g_fullscreen = on;
    ApplyWindowMode();
}

// Keep the client area at the picture's aspect while the user drags a window edge.
void KeepAspectWhileSizing(WPARAM edge, RECT* r) {
    RECT frame = {0, 0, 0, 0};
    AdjustWindowRectEx(&frame, kWindowedStyle, FALSE, 0);
    int fw = frame.right - frame.left, fh = frame.bottom - frame.top;
    int cw = (r->right - r->left) - fw, ch = (r->bottom - r->top) - fh;
    float a = DisplayAspect();
    bool horizontalEdge = edge == WMSZ_TOP || edge == WMSZ_BOTTOM;
    if (horizontalEdge) cw = (int)(ch * a + 0.5f);
    else ch = (int)(cw / a + 0.5f);
    if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) r->top = r->bottom - (ch + fh);
    else r->bottom = r->top + ch + fh;
    if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) r->left = r->right - (cw + fw);
    else r->right = r->left + cw + fw;
}

// Alt+F4 / the close button: the game ignores close requests, so end it right away.
void QuitGameNow(const char* why) {
    Log("Quit: %s - ending the game", why);
    ClipCursor(nullptr);
    if (g_log) fflush(g_log);
    TerminateProcess(GetCurrentProcess(), 0);
}

LRESULT CALLBACK FixWndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_SYSKEYDOWN && wp == VK_F4 && (lp & (1 << 29))) QuitGameNow("Alt+F4");
    if (msg == WM_CLOSE) QuitGameNow("window closed");
    if (msg == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_CLOSE) QuitGameNow("window closed");
    if (g_freeCursor && msg == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
        SetCursor(nullptr);  // the game draws its own cursor over the picture
        return TRUE;
    }
    if (g_manageWindow) {
        switch (msg) {
            case WM_FCFIX_APPLY:
                ApplyWindowMode();
                return 0;
            case WM_SYSKEYDOWN:
                if (wp == VK_RETURN && (lp & (1 << 29))) {  // Alt+Enter
                    if (!(lp & (1 << 30))) SetFullscreen(!g_fullscreen);  // ignore auto-repeat
                    return 0;
                }
                break;
            case WM_SYSCHAR:
                if (wp == VK_RETURN) return 0;  // no beep for Alt+Enter
                break;
            case WM_SYSCOMMAND: {
                UINT cmd = (UINT)(wp & 0xFFF0);
                if (cmd == SC_KEYMENU) return 0;  // a lone Alt must not freeze the game in menu mode
                if (cmd == SC_MAXIMIZE) {
                    SetFullscreen(true);
                    return 0;
                }
                if (cmd == SC_RESTORE || cmd == SC_MINIMIZE || cmd == SC_MOVE || cmd == SC_SIZE) {
                    g_allowWindowChange = true;
                    LRESULT r = DefWindowProcA(w, msg, wp, lp);
                    g_allowWindowChange = false;
                    if (cmd == SC_RESTORE) PostMessageA(w, WM_FCFIX_APPLY, 0, 0);
                    return r;
                }
                break;
            }
            case WM_ENTERSIZEMOVE:
                g_inSizeMove = true;
                UpdateMouseClip();  // let the cursor reach the window frame while dragging
                break;
            case WM_EXITSIZEMOVE:
                g_inSizeMove = false;
                if (!g_fullscreen && !IsIconic(w)) GetWindowRect(w, &g_windowedRect);
                break;
            case WM_SIZING:
                if (!g_fullscreen) {
                    KeepAspectWhileSizing(wp, reinterpret_cast<RECT*>(lp));
                    return TRUE;
                }
                break;
            case WM_WINDOWPOSCHANGING: {
                auto* p = reinterpret_cast<WINDOWPOS*>(lp);
                if (!g_allowWindowChange && !g_inSizeMove && !IsIconic(w)) {
                    // Someone else (the game, dgVoodoo) is moving or resizing the window.
                    RECT r = DesiredRect(w);
                    if (!(p->flags & SWP_NOMOVE) || !(p->flags & SWP_NOSIZE)) {
                        p->x = r.left;
                        p->y = r.top;
                        p->cx = r.right - r.left;
                        p->cy = r.bottom - r.top;
                        p->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
                    }
                }
                if (!(p->flags & SWP_NOZORDER) && p->hwndInsertAfter == HWND_TOPMOST) p->hwndInsertAfter = HWND_NOTOPMOST;
                break;
            }
            case WM_WINDOWPOSCHANGED: {
                // dgVoodoo sizes the window to its own resolution (1280x960 client) about a
                // second after a mode change, with SWP_NOSENDCHANGING, so WM_WINDOWPOSCHANGING
                // above never sees it. Put the window back where it belongs.
                auto* p = reinterpret_cast<WINDOWPOS*>(lp);
                if ((p->flags & SWP_NOSENDCHANGING) && !(p->flags & SWP_NOSIZE) && !g_allowWindowChange &&
                    !g_inSizeMove && !IsIconic(w)) {
                    RECT want = DesiredRect(w), now;
                    GetWindowRect(w, &now);
                    if (!EqualRect(&want, &now)) {
                        if (Budget("restore-size", 20))
                            Log("Window: resized behind our back to %ldx%ld; restoring %ldx%ld", now.right - now.left,
                                now.bottom - now.top, want.right - want.left, want.bottom - want.top);
                        PostMessageA(w, WM_FCFIX_APPLY, 0, 0);
                    }
                }
                break;
            }
            case WM_STYLECHANGING:
                if (!g_allowWindowChange) {
                    auto* s = reinterpret_cast<STYLESTRUCT*>(lp);
                    if (wp == (WPARAM)GWL_STYLE) s->styleNew = (g_fullscreen ? kFullscreenStyle : kWindowedStyle) | (s->styleNew & WS_MINIMIZE);
                    if (wp == (WPARAM)GWL_EXSTYLE) s->styleNew &= ~kStrippedExStyles;
                }
                break;
        }
    }
    LRESULT r = CallWindowProcA(g_gameWndProc, w, msg, wp, lp);
    if (msg == WM_WINDOWPOSCHANGED && Budget("winpos", 40)) {
        auto* p = reinterpret_cast<WINDOWPOS*>(lp);
        RECT c = {};
        GetClientRect(w, &c);
        Log("window pos changed: %d,%d %dx%d flags 0x%x, client %ldx%ld, style 0x%08lx ex 0x%08lx", p->x, p->y, p->cx, p->cy,
            p->flags, c.right, c.bottom, (DWORD)GetWindowLongA(w, GWL_STYLE), (DWORD)GetWindowLongA(w, GWL_EXSTYLE));
    }
    if ((msg == WM_SIZE || msg == WM_SYSCOMMAND || msg == WM_DISPLAYCHANGE || msg == WM_LBUTTONDOWN ||
         msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDOWN || msg == WM_SYSKEYDOWN) && Budget("wnddiag", 60))
        Log("wndproc diag msg=0x%04x wp=0x%lx lp=0x%lx", msg, (DWORD)wp, (DWORD)lp);
    if (g_headless) {
        bool interesting = msg == WM_ACTIVATEAPP || msg == WM_ACTIVATE || msg == WM_SETFOCUS || msg == WM_KILLFOCUS ||
                           msg == WM_SHOWWINDOW || msg == WM_SIZE || msg == WM_TIMER;
        if (interesting && Budget("wndmsg", 60)) Log("wndproc msg=0x%04x wp=0x%lx lp=0x%lx -> %ld", msg, (DWORD)wp, (DWORD)lp, (long)r);
    }
    return r;
}

// ---- pause in background ----

using timeGetTime_t = DWORD(WINAPI*)();
using GetTickCount_t = DWORD(WINAPI*)();
using QPC_t = BOOL(WINAPI*)(LARGE_INTEGER*);
using timeSetEvent_t = MMRESULT(WINAPI*)(UINT, UINT, LPTIMECALLBACK, DWORD_PTR, UINT);
timeGetTime_t oTimeGetTime;
GetTickCount_t oGetTickCount;
QPC_t oQPC;
timeSetEvent_t oTimeSetEvent;

DWORD g_pauseStartTgt, g_pauseStartTick, g_pausedMs;  // ms clocks
LONGLONG g_pauseStartQpc, g_pausedQpc;                // performance counter
bool g_inPauseLoop = false;

// ---- Faster menus ([Display] MenuSpeed, FCFIX_MENU_SPEED) ----
// Outside missions the game's own clocks run MenuSpeed times faster for the game's main
// thread and its timer thread (so its menu animations do), and its periodic timer fires
// that much more often. The music, sound and movie code reads real time (other threads /
// Smush.dll). In missions everything runs at normal speed; the extra time gained in menus
// stays added (the clocks never jump back).
double g_menuSpeed = 2.0;
DWORD g_timerThreadId = 0;
CRITICAL_SECTION g_warpLock;
double g_warpMs = 0;  // extra milliseconds the fast clocks are ahead
LONGLONG g_warpLastQpc = 0;
bool MenuWarpActive() { return g_menuSpeed > 1.001 && !g_missionMode && !g_paused && g_gameWnd; }
bool WarpThread() {
    DWORD t = GetCurrentThreadId();
    return t == g_mainThreadId || t == g_timerThreadId;
}
// The current warp in ms (advanced on every clock read).
double WarpMs() {
    if (g_menuSpeed <= 1.001 || !oQPC) return 0;
    static LONGLONG freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    static bool init = (InitializeCriticalSection(&g_warpLock), true);
    (void)init;
    LARGE_INTEGER q;
    oQPC(&q);
    EnterCriticalSection(&g_warpLock);
    if (g_warpLastQpc && q.QuadPart > g_warpLastQpc && MenuWarpActive())
        g_warpMs += (q.QuadPart - g_warpLastQpc) * 1000.0 / freq * (g_menuSpeed - 1);
    if (q.QuadPart > g_warpLastQpc) g_warpLastQpc = q.QuadPart;
    double w = g_warpMs;
    LeaveCriticalSection(&g_warpLock);
    return w;
}
DWORD WarpAdd() { return WarpThread() ? (DWORD)WarpMs() : 0; }

DWORD WINAPI hTimeGetTime() { return (g_paused ? g_pauseStartTgt : oTimeGetTime()) - g_pausedMs + WarpAdd(); }
// GetTickCount only moves every ~15.6 ms; the game advances its camera (and more) when it
// changes, so at any frame rate the camera moved in 64 steps a second. A millisecond-accurate
// tick count (from the performance counter, same rate and start) lets it move every frame.
// FCFIX_FINE_TICKS=0 turns it off.
bool g_fineTicks = true;
DWORD FineTickCount() {
    static LONGLONG base = 0, freq = 0;
    static DWORD baseTick = 0;
    LARGE_INTEGER q;
    (oQPC ? oQPC : QueryPerformanceCounter)(&q);
    if (!freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
        base = q.QuadPart;
        baseTick = oGetTickCount ? oGetTickCount() : GetTickCount();
    }
    return baseTick + (DWORD)((q.QuadPart - base) * 1000 / freq);
}
DWORD WINAPI hGetTickCount() {
    return (g_paused ? g_pauseStartTick : g_fineTicks ? FineTickCount() : oGetTickCount()) - g_pausedMs + WarpAdd();
}
BOOL WINAPI hQPC(LARGE_INTEGER* c) {
    BOOL ok = oQPC(c);
    if (ok) {
        c->QuadPart = (g_paused ? g_pauseStartQpc : c->QuadPart) - g_pausedQpc;
        if (WarpThread() && g_menuSpeed > 1.001) {
            static LONGLONG freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
            c->QuadPart += (LONGLONG)(WarpMs() * freq / 1000);
        }
    }
    return ok;
}

// Multimedia-timer callbacks wait while paused instead of ticking the game on.
struct TimerThunk {
    LPTIMECALLBACK proc;
    DWORD_PTR user;
    bool periodic;
};
void CALLBACK TimerThunkProc(UINT id, UINT msg, DWORD_PTR user, DWORD_PTR a, DWORD_PTR b) {
    auto* t = reinterpret_cast<TimerThunk*>(user);
    PinGameThread("timer");  // the game's timer callbacks run with its other threads
    while (g_paused) Sleep(15);
    if (t->periodic) g_timerThreadId = GetCurrentThreadId();
    t->proc(id, msg, t->user, a, b);
    // Faster menus: fire MenuSpeed times as often (on average).
    if (t->periodic) {
        static double owed = 0;
        if (MenuWarpActive()) {
            owed += g_menuSpeed - 1;
            for (; owed >= 1; owed -= 1) t->proc(id, msg, t->user, a, b);
        } else {
            owed = 0;
        }
    }
    if (!t->periodic) delete t;
}
MMRESULT WINAPI hTimeSetEvent(UINT delay, UINT res, LPTIMECALLBACK proc, DWORD_PTR user, UINT flags) {
    if (!proc || (flags & (TIME_CALLBACK_EVENT_SET | TIME_CALLBACK_EVENT_PULSE)))
        return oTimeSetEvent(delay, res, proc, user, flags);
    Log("timeSetEvent(delay %u ms, resolution %u, %s) from %p", delay, res, (flags & TIME_PERIODIC) ? "periodic" : "one-shot",
        _ReturnAddress());
    auto* t = new TimerThunk{proc, user, (flags & TIME_PERIODIC) != 0};
    MMRESULT id = oTimeSetEvent(delay, res, TimerThunkProc, reinterpret_cast<DWORD_PTR>(t), flags);
    if (!id) delete t;
    return id;
}

// Miles master volume (muted while paused). The driver handle comes from AIL_waveOutOpen.
using AIL_waveOutOpen_t = int(__stdcall*)(void**, void*, int, void*);
using AIL_set_master_t = void(__stdcall*)(void*, int);
using AIL_get_master_t = int(__stdcall*)(void*);
AIL_waveOutOpen_t oAIL_waveOutOpen;
AIL_set_master_t pAIL_set_digital_master_volume;
AIL_get_master_t pAIL_digital_master_volume;
void* g_milesDriver;
int g_savedMasterVolume = -1;

int __stdcall hAIL_waveOutOpen(void** driver, void* waveOut, int device, void* format) {
    int r = oAIL_waveOutOpen(driver, waveOut, device, format);
    if (driver && *driver) {
        g_milesDriver = *driver;
        Log("Miles digital driver opened (%p)", g_milesDriver);
    }
    return r;
}

void MuteForPause(bool mute) {
    PauseMusic(mute);  // the game's own DirectSound music, outside Miles
    if (!g_milesDriver || !pAIL_set_digital_master_volume || !pAIL_digital_master_volume) return;
    if (mute) {
        g_savedMasterVolume = pAIL_digital_master_volume(g_milesDriver);
        pAIL_set_digital_master_volume(g_milesDriver, 0);
    } else if (g_savedMasterVolume >= 0) {
        pAIL_set_digital_master_volume(g_milesDriver, g_savedMasterVolume);
        g_savedMasterVolume = -1;
    }
}

bool GameInFront();

// Keep the Windows cursor inside the game's picture while the game window is active (the
// game reads the mouse through DirectInput and draws its own cursor, so a free Windows
// cursor would wander onto other windows and click them). Released when not in front.
RECT g_clip = {};
bool g_clipping = false;

void UpdateMouseClip() {
    if (!g_manageWindow || g_headless || !g_gameWnd) return;
    // With a free cursor only full screen clips (it keeps the cursor on the game's monitor).
    bool want = (g_fullscreen || !g_freeCursor) && !g_paused && !g_inSizeMove && GameInFront() && !IsIconic(g_gameWnd);
    RECT r = {};
    if (want) {
        GetClientRect(g_gameWnd, &r);
        MapWindowPoints(g_gameWnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
        want = r.right > r.left && r.bottom > r.top;
    }
    if (want) {
        // Re-apply when something else (Alt+Tab, another app) cleared it, or the window moved.
        RECT cur;
        GetClipCursor(&cur);
        if (!g_clipping || !EqualRect(&cur, &r)) {
            ClipCursor(&r);
            g_clip = r;
            g_clipping = true;
        }
    } else if (g_clipping) {
        ClipCursor(nullptr);
        g_clipping = false;
    }
}

bool GameInFront() {
    // A hidden desktop is never in front; headless runs count as in front except during a
    // scripted "blur=<ms>" test step.
    if (g_headless) return !g_testBlurUntil || (LONG)(GetTickCount() - g_testBlurUntil) >= 0;
    HWND f = GetForegroundWindow();
    return f && (f == g_gameWnd || GetAncestor(f, GA_ROOTOWNER) == g_gameWnd);
}

void MaybePauseInBackground() {
    if (!g_pauseInBackground || !g_gameWnd || g_inPauseLoop || !oPeekMessageA) return;
    if (GameInFront() || !IsWindow(g_gameWnd)) return;

    g_inPauseLoop = true;
    g_pauseStartTgt = oTimeGetTime ? oTimeGetTime() : timeGetTime();
    g_pauseStartTick = g_fineTicks ? FineTickCount() : oGetTickCount ? oGetTickCount() : GetTickCount();
    LARGE_INTEGER q;
    (oQPC ? oQPC : QueryPerformanceCounter)(&q);
    g_pauseStartQpc = q.QuadPart;
    g_paused = true;
    UpdateMouseClip();  // release the cursor
    MuteForPause(true);
    DWORD realStart = GetTickCount();
    Log("Paused: game window is in the background");

    MSG m;
    bool quit = false;
    while (!quit) {
        while (oPeekMessageA(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) {
                PostQuitMessage((int)m.wParam);  // hand it back to the game's own loop
                quit = true;
                break;
            }
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
        if (quit || GameInFront() || !IsWindow(g_gameWnd)) break;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
    }

    DWORD nowTgt = oTimeGetTime ? oTimeGetTime() : timeGetTime();
    (oQPC ? oQPC : QueryPerformanceCounter)(&q);
    g_pausedMs += nowTgt - g_pauseStartTgt;
    g_pausedQpc += q.QuadPart - g_pauseStartQpc;
    g_paused = false;
    MuteForPause(false);
    g_inPauseLoop = false;
    Log("Resumed after %lu ms", GetTickCount() - realStart);
}

void* Hotpatch(const char* dll, const char* func, void* hook);

// dgVoodoo (windowed) re-sizes the game window to its own resolution (1280x960 client) about
// every 2 s, with SWP_NOSENDCHANGING so WM_WINDOWPOSCHANGING never sees it: full screen
// collapsed to a 1280x960 window in the corner. Every in-process SetWindowPos on the game
// window that isn't ours keeps its other effects but may not move or resize it.
using SetWindowPos_t = BOOL(WINAPI*)(HWND, HWND, int, int, int, int, UINT);
SetWindowPos_t oSetWindowPos;
BOOL WINAPI hSetWindowPos(HWND w, HWND after, int x, int y, int cx, int cy, UINT flags) {
    if (w && w == g_gameWnd && !g_allowWindowChange && (flags & (SWP_NOSIZE | SWP_NOMOVE)) != (SWP_NOSIZE | SWP_NOMOVE)) {
        if (Budget("block-setwindowpos", 10)) {
            HMODULE caller = nullptr;
            char name[MAX_PATH] = "?";
            if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCSTR>(_ReturnAddress()), &caller))
                GetModuleFileNameA(caller, name, MAX_PATH);
            Log("Window: blocked SetWindowPos(%d,%d %dx%d, flags 0x%x) from %s", x, y, cx, cy, flags,
                strrchr(name, '\\') ? strrchr(name, '\\') + 1 : name);
        }
        flags |= SWP_NOSIZE | SWP_NOMOVE;
    }
    return oSetWindowPos(w, after, x, y, cx, cy, flags);
}

void HookDisplay() {
    if (g_manageWindow) {
        // On current Windows user32!SetWindowPos is a stub, `jmp [slot]` into win32u: swap the
        // slot. Otherwise hotpatch it.
        auto* f = reinterpret_cast<BYTE*>(GetProcAddress(GetModuleHandleA("user32.dll"), "SetWindowPos"));
        if (f && f[0] == 0xFF && f[1] == 0x25) {
            void** slot = *reinterpret_cast<void***>(f + 2);
            DWORD old;
            if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
                oSetWindowPos = reinterpret_cast<SetWindowPos_t>(*slot);
                *slot = reinterpret_cast<void*>(hSetWindowPos);
                VirtualProtect(slot, sizeof(void*), old, &old);
            }
        } else if (f) {
            oSetWindowPos = reinterpret_cast<SetWindowPos_t>(Hotpatch("user32.dll", "SetWindowPos", reinterpret_cast<void*>(hSetWindowPos)));
        }
        Log("Window: SetWindowPos guard %d", oSetWindowPos != nullptr);
    }
    oTimeGetTime = reinterpret_cast<timeGetTime_t>(HookImport("WINMM.dll", "timeGetTime", reinterpret_cast<void*>(hTimeGetTime)));
    oGetTickCount = reinterpret_cast<GetTickCount_t>(HookImport("KERNEL32.dll", "GetTickCount", reinterpret_cast<void*>(hGetTickCount)));
    oQPC = reinterpret_cast<QPC_t>(HookImport("KERNEL32.dll", "QueryPerformanceCounter", reinterpret_cast<void*>(hQPC)));
    oTimeSetEvent = reinterpret_cast<timeSetEvent_t>(HookImport("WINMM.dll", "timeSetEvent", reinterpret_cast<void*>(hTimeSetEvent)));
    oAIL_waveOutOpen = reinterpret_cast<AIL_waveOutOpen_t>(HookImport("mss32.dll", "_AIL_waveOutOpen@16", reinterpret_cast<void*>(hAIL_waveOutOpen)));
    if (HMODULE mss = GetModuleHandleA("mss32.dll")) {
        pAIL_set_digital_master_volume = reinterpret_cast<AIL_set_master_t>(GetProcAddress(mss, "_AIL_set_digital_master_volume@8"));
        pAIL_digital_master_volume = reinterpret_cast<AIL_get_master_t>(GetProcAddress(mss, "_AIL_digital_master_volume@4"));
    }
    Log("display hooks: clocks %d/%d/%d timers %d miles-open %d master-volume %d", oTimeGetTime != nullptr,
        oGetTickCount != nullptr, oQPC != nullptr, oTimeSetEvent != nullptr, oAIL_waveOutOpen != nullptr,
        pAIL_set_digital_master_volume != nullptr);
}

HRESULT WINAPI hSetCooperativeLevel(IDirectDraw7* dd, HWND wnd, DWORD flags) {
    HRESULT hr = oSetCooperativeLevel(dd, wnd, flags);
    Log("IDirectDraw7::SetCooperativeLevel(flags=0x%lx) hr=0x%08lx", flags, hr);
    if (wnd && !g_gameWnd) {
        g_gameWnd = wnd;
        g_windowSetupTick = GetTickCount();
    }
    if (wnd && wnd == g_gameWnd && (g_manageWindow || g_headless) && !g_gameWndProc) {
        // The game's window class is ANSI; keep it that way (A functions).
        g_gameWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrA(wnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(FixWndProc)));
        Log("Subclassed game window %p (manage=%d)", wnd, g_manageWindow);
    }
    RequestWindowMode();
    if (g_headless && wnd) {
        // A window on a hidden desktop is never activated, and the game only runs its main
        // loop while active. Tell it that it is.
        PostMessageW(wnd, WM_ACTIVATEAPP, TRUE, 0);
        PostMessageW(wnd, WM_ACTIVATE, WA_ACTIVE, 0);
        PostMessageW(wnd, WM_SETFOCUS, 0, 0);
        Log("Headless: posted activation messages to the game window");
    }
    return hr;
}

HRESULT WINAPI hCreateSurface(IDirectDraw7* dd, LPDDSURFACEDESC2 sd, LPDIRECTDRAWSURFACE7* out, IUnknown* outer) {
    HRESULT hr = oCreateSurface(dd, sd, out, outer);
    if (SUCCEEDED(hr) && out && *out) { ForgetTexture(*out); HookSurface(*out); }
    if (sd) {
        DWORD caps = sd->ddsCaps.dwCaps;
        bool interesting = (caps & (DDSCAPS_PRIMARYSURFACE | DDSCAPS_3DDEVICE | DDSCAPS_ZBUFFER | DDSCAPS_BACKBUFFER)) != 0;
        if (interesting ? Budget("surf-main", 30) : Budget("surf-other", 15))
            Log("CreateSurface caps=0x%08lx %lux%lu backbuffers=%lu hr=0x%08lx%s", caps,
                (sd->dwFlags & DDSD_WIDTH) ? sd->dwWidth : 0, (sd->dwFlags & DDSD_HEIGHT) ? sd->dwHeight : 0,
                (sd->dwFlags & DDSD_BACKBUFFERCOUNT) ? sd->dwBackBufferCount : 0, hr,
                (caps & DDSCAPS_PRIMARYSURFACE) ? " [primary]" : "");
    }
    return hr;
}

HRESULT WINAPI hDDQueryInterface(IUnknown* self, REFIID riid, void** out) {
    HRESULT hr = oDDQueryInterface(self, riid, out);
    if (SUCCEEDED(hr) && out && *out && riid == IID_IDirect3D7) {
        Log("IDirectDraw7::QueryInterface(IID_IDirect3D7) -> %p", *out);
        HookVtable(static_cast<IDirect3D7*>(*out), 4, hCreateDevice, oCreateDevice);
    } else if (SUCCEEDED(hr) && (riid == IID_IDirect3D3 || riid == IID_IDirect3D2 || riid == IID_IDirect3D)) {
        Log("IDirectDraw7::QueryInterface for an older Direct3D interface (not hooked)");
    }
    return hr;
}

void HookDirectDraw7(IDirectDraw7* dd) {
    HookVtable(dd, 0, hDDQueryInterface, oDDQueryInterface);
    HookVtable(dd, 6, hCreateSurface, oCreateSurface);
    HookVtable(dd, 8, hEnumDisplayModes, oEnumDisplayModes);
    HookVtable(dd, 20, hSetCooperativeLevel, oSetCooperativeLevel);
    HookVtable(dd, 21, hSetDisplayMode, oSetDisplayMode);
    HookVtable(dd, 26, hTestCoop, oTestCoop);
    Log("Hooked IDirectDraw7 %p", dd);
}

using DirectDrawCreateEx_t = HRESULT(WINAPI*)(GUID*, LPVOID*, REFIID, IUnknown*);
DirectDrawCreateEx_t oDirectDrawCreateEx;

HRESULT WINAPI hDirectDrawCreateEx(GUID* guid, LPVOID* out, REFIID riid, IUnknown* outer) {
    HRESULT hr = oDirectDrawCreateEx(guid, out, riid, outer);
    Log("DirectDrawCreateEx(guid=%s) hr=0x%08lx", guid ? "device" : "primary", hr);
    if (SUCCEEDED(hr) && out && *out && riid == IID_IDirectDraw7) HookDirectDraw7(static_cast<IDirectDraw7*>(*out));
    return hr;
}

// ---------------------------------------------------------------------------------------
// DirectInput: log devices; in headless mode use background access so input works
// without the window being in front.

using DICreateDevice_t = HRESULT(WINAPI*)(IDirectInputA*, REFGUID, LPDIRECTINPUTDEVICEA*, LPUNKNOWN);
using DIAcquire_t = HRESULT(WINAPI*)(IDirectInputDeviceA*);
using DISetCoop_t = HRESULT(WINAPI*)(IDirectInputDeviceA*, HWND, DWORD);
using DIGetState_t = HRESULT(WINAPI*)(IDirectInputDeviceA*, DWORD, LPVOID);
using DIGetData_t = HRESULT(WINAPI*)(IDirectInputDeviceA*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);
DICreateDevice_t oDICreateDevice;
DIAcquire_t oDIAcquire;
DISetCoop_t oDISetCoop;
DIGetState_t oDIGetState;
DIGetData_t oDIGetData;
HRESULT WINAPI hDIAcquire(IDirectInputDeviceA* d) {
    HRESULT hr = oDIAcquire(d);
    if (FAILED(hr)) InterlockedIncrement(&g_acquireFails);
    if (Budget("acquire", 20)) Log("DirectInputDevice::Acquire -> 0x%08lx", hr);
    return hr;
}
HRESULT WINAPI hDISetCoop(IDirectInputDeviceA* d, HWND w, DWORD flags) {
    DWORD use = flags;
    const char* why = "";
    if (g_headless) {
        use = (flags & ~(DISCL_EXCLUSIVE | DISCL_FOREGROUND)) | DISCL_NONEXCLUSIVE | DISCL_BACKGROUND;
        why = ", headless: background";
    } else if (g_freeCursor) {
        use = (flags & ~DISCL_EXCLUSIVE) | DISCL_NONEXCLUSIVE;  // keep the Windows cursor free
        why = ", free cursor: non-exclusive";
    }
    HRESULT hr = oDISetCoop(d, w, use);
    Log("DirectInputDevice::SetCooperativeLevel(0x%lx%s) -> 0x%08lx", flags, use != flags ? why : "", hr);
    return hr;
}
// Scripted mouse input (headless testing). The monitor thread queues events; the game
// picks them up through its own DirectInput reads. Real mouse input is ignored in headless
// mode so the user's mouse can't disturb a hidden test run.
CRITICAL_SECTION g_inputLock;
struct MouseEvent {
    DWORD ofs;  // DIMOFS_X / DIMOFS_Y / DIMOFS_BUTTON0
    DWORD data;
};
std::vector<MouseEvent> g_mouseQueue;
LONG g_pendingDx, g_pendingDy;
bool g_button0;

void QueueMouse(DWORD ofs, DWORD data) {
    EnterCriticalSection(&g_inputLock);
    g_mouseQueue.push_back({ofs, data});
    if (ofs == DIMOFS_X) g_pendingDx += (LONG)data;
    if (ofs == DIMOFS_Y) g_pendingDy += (LONG)data;
    if (ofs == DIMOFS_BUTTON0) g_button0 = (data & 0x80) != 0;
    LeaveCriticalSection(&g_inputLock);
}

HRESULT WINAPI hDIGetState(IDirectInputDeviceA* d, DWORD n, LPVOID data) {
    InterlockedIncrement(&g_getStateCalls);
    HRESULT hr = oDIGetState(d, n, data);
    if (FAILED(hr)) InterlockedIncrement(&g_stateFails);
    if (g_headless && data && n >= sizeof(DIMOUSESTATE)) {
        auto* ms = static_cast<DIMOUSESTATE*>(data);
        memset(data, 0, n);
        EnterCriticalSection(&g_inputLock);
        // Hand out scripted movement in small steps: big single jumps get accelerated by
        // the game, which makes scripted positions unpredictable.
        LONG sx = std::max(-8L, std::min(8L, g_pendingDx));
        LONG sy = std::max(-8L, std::min(8L, g_pendingDy));
        ms->lX = sx;
        ms->lY = sy;
        ms->rgbButtons[0] = g_button0 ? 0x80 : 0;
        g_pendingDx -= sx;
        g_pendingDy -= sy;
        g_mouseQueue.clear();
        LeaveCriticalSection(&g_inputLock);
        hr = DI_OK;
    }
    // Over the freed part of the compact HUD's band the game still sees its HUD: drop clicks.
    if (g_cursorDead && SUCCEEDED(hr) && data && n >= sizeof(DIMOUSESTATE))
        memset(static_cast<DIMOUSESTATE*>(data)->rgbButtons, 0, sizeof(DIMOUSESTATE::rgbButtons));
    return hr;
}
HRESULT WINAPI hDIGetData(IDirectInputDeviceA* d, DWORD sz, LPDIDEVICEOBJECTDATA od, LPDWORD n, DWORD f) {
    InterlockedIncrement(&g_getDataCalls);
    DWORD capacity = n ? *n : 0;
    HRESULT hr = oDIGetData(d, sz, od, n, f);
    if (FAILED(hr)) InterlockedIncrement(&g_stateFails);
    if (g_headless && n) {
        DWORD count = 0;
        EnterCriticalSection(&g_inputLock);
        size_t take = std::min<size_t>(g_mouseQueue.size(), od ? capacity : 0);
        for (size_t i = 0; i < take; ++i) {
            auto* e = reinterpret_cast<DIDEVICEOBJECTDATA*>(reinterpret_cast<BYTE*>(od) + i * sz);
            memset(e, 0, sz);
            e->dwOfs = g_mouseQueue[i].ofs;
            e->dwData = g_mouseQueue[i].data;
            e->dwTimeStamp = GetTickCount();
            e->dwSequence = (DWORD)i + 1;
            ++count;
        }
        if (!(f & DIGDD_PEEK)) {
            g_mouseQueue.erase(g_mouseQueue.begin(), g_mouseQueue.begin() + take);
            g_pendingDx = g_pendingDy = 0;
        }
        LeaveCriticalSection(&g_inputLock);
        *n = count;
        hr = DI_OK;
    }
    return hr;
}

// ---- free Windows cursor ----
// The game's mouse object is updated once per frame by a thiscall method (0x67a170): it adds
// the DirectInput deltas to the cursor position at +0x38/+0x3c, clamps that to
// [+0x28,+0x30] x [+0x2c,+0x34], and accumulates how far the mouse pushed past the edges in
// +0x40/+0x44 (edge scrolling). With FreeCursor the mouse is read non-exclusively, so the
// Windows cursor moves freely (it can leave a windowed game), and after each update the
// game's cursor is put where the Windows cursor is over the picture. Outside the window the
// game cursor and the edge-push stay as they were.
constexpr DWORD kMouseUpdateFn = 0x67a170;
const BYTE kMouseUpdatePrologue[] = {0x83, 0xEC, 0x34, 0x53, 0x55, 0x56, 0x8B, 0xF1};
using MouseUpdate_t = void(__fastcall*)(void*, void*);
MouseUpdate_t oMouseUpdate;

// The part of the client area the game picture fills (dgVoodoo keeps the display aspect).
RECT PictureRect() {
    RECT rc;
    GetClientRect(g_gameWnd, &rc);
    int w = rc.right, h = rc.bottom, pw = w, ph = h;
    float a = DisplayAspect();
    if (w > h * a + 0.5f) pw = (int)(h * a + 0.5f);
    else ph = (int)(w / a + 0.5f);
    rc.left = (w - pw) / 2;
    rc.top = (h - ph) / 2;
    rc.right = rc.left + pw;
    rc.bottom = rc.top + ph;
    return rc;
}

void __fastcall hMouseUpdate(void* self, void*) {
    auto* m = static_cast<BYTE*>(self);
    auto field = [m](int ofs) -> LONG& { return *reinterpret_cast<LONG*>(m + ofs); };
    LONG oldX = field(0x38), oldY = field(0x3c), oldPushX = field(0x40), oldPushY = field(0x44);
    LONG oldMoveX = field(0x48), oldMoveY = field(0x4c);
    // While +0x6c is set and +0x24 clear the update also moves the Windows cursor to the game
    // cursor (SetCursorPos), which would keep pulling it back into the window: skip that.
    BYTE noWarp = m[0x24];
    if (g_freeCursor) m[0x24] = 1;
    oMouseUpdate(self, nullptr);
    m[0x24] = noWarp;
    if (!g_freeCursor || !g_gameWnd) return;
    LONG x0 = field(0x28), y0 = field(0x2c), x1 = field(0x30), y1 = field(0x34);
    if (Budget("mouse-bounds", 1))
        Log("Free cursor: game cursor range %ld..%ld x %ld..%ld, sync-to-Windows flag %ld/%d", x0, x1, y0, y1, field(0x6c), m[0x24]);
    if (x1 <= x0 || y1 <= y0) return;

    POINT p;
    RECT client;
    GetClientRect(g_gameWnd, &client);
    RECT pic = PictureRect();
    if (g_headless) {
        if (!g_testCursorSet) return;
        p.x = pic.left + MulDiv(g_testCursorX, pic.right - pic.left, 640);
        p.y = pic.top + MulDiv(g_testCursorY, pic.bottom - pic.top, 480);
    } else {
        if (g_paused || !GameInFront() || !GetCursorPos(&p) || !ScreenToClient(g_gameWnd, &p)) return;
    }
    if (!PtInRect(&client, p) || pic.right <= pic.left || pic.bottom <= pic.top) {
        // Park the game cursor where it was, but out of the edge-scroll zone (measured: the
        // last ~1% scrolls, 1.5% in doesn't), so the view doesn't keep scrolling while the
        // Windows cursor is outside the window.
        const LONG inset = 16;
        g_gameCursorU = -1;  // no cursor sprite move while outside
        g_cursorDead = false;
        field(0x38) = std::max(x0 + inset, std::min(x1 - inset, oldX));
        field(0x3c) = std::max(y0 + inset, std::min(y1 - inset, oldY));
        field(0x40) = oldPushX;
        field(0x44) = oldPushY;
        field(0x48) = oldMoveX + (field(0x38) - oldX);  // the game only re-reads the cursor when it moved
        field(0x4c) = oldMoveY + (field(0x3c) - oldY);
        return;
    }
    LONG px = std::max(pic.left, std::min(pic.right - 1, p.x)) - pic.left;
    LONG py = std::max(pic.top, std::min(pic.bottom - 1, p.y)) - pic.top;
    // Where on the picture (0..1), then where the game must think it is (compact HUD).
    float u = (px + 0.5f) / (pic.right - pic.left), v = (py + 0.5f) / (pic.bottom - pic.top);
    g_osCursorU = u, g_osCursorV = v;
    bool dead = false;
    HudMapCursor(u, v, &dead);
    g_cursorDead = dead;
    LONG nx = std::min(x1, x0 + (LONG)(u * (x1 - x0 + 1)));
    LONG ny = std::min(y1, y0 + (LONG)(v * (y1 - y0 + 1)));
    g_gameCursorU = (nx - x0) / (float)(x1 - x0);
    g_gameCursorV = (ny - y0) / (float)(y1 - y0);
    // +0x48/+0x4c collect the movement since the game last looked; the menus only redraw
    // the cursor when it is non-zero, so report the jump as movement.
    field(0x48) += nx - field(0x38);
    field(0x4c) += ny - field(0x3c);
    field(0x38) = nx;
    field(0x3c) = ny;
}

void HookMouseUpdate() {
    auto* fn = reinterpret_cast<BYTE*>(kMouseUpdateFn);
    if (IsBadReadPtr(fn, sizeof(kMouseUpdatePrologue)) || memcmp(fn, kMouseUpdatePrologue, sizeof(kMouseUpdatePrologue)) != 0) {
        Log("Free cursor: mouse update hook skipped (unexpected code)");
        g_freeCursor = false;
        return;
    }
    auto* tramp = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    memcpy(tramp, fn, 8);
    tramp[8] = 0xE9;
    *reinterpret_cast<DWORD*>(tramp + 9) = (DWORD)(fn + 8) - (DWORD)(tramp + 13);
    oMouseUpdate = reinterpret_cast<MouseUpdate_t>(tramp);
    DWORD old;
    VirtualProtect(fn, 8, PAGE_EXECUTE_READWRITE, &old);
    fn[0] = 0xE9;
    *reinterpret_cast<DWORD*>(fn + 1) = (DWORD)reinterpret_cast<void*>(hMouseUpdate) - (DWORD)(fn + 5);
    fn[5] = fn[6] = fn[7] = 0x90;
    VirtualProtect(fn, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, 8);
    Log("Free cursor: hooked mouse update");
}

// ---- Responsive camera ([Display] ResponsiveCamera, FCFIX_RESPONSIVE_CAMERA) ----
// The mission camera is run by the game's scripts in the ~8 Hz simulation tick: each tick
// computes a new target position and look-at point, and every frame the drawn camera slides
// between the PREVIOUS two targets, so it lags ~2 ticks (~250 ms) behind. The script then
// hands its pose (3x3 look-at rotation + position) to the view's SetPose (0x66a4f0). Its
// variables, relative to the drawn position P (floats):
//   P+0 drawn position, P+3 drawn look-at point, P+15 pose (rows right/up/forward, then P+24
//   position), P-27 newest target, P+27 previous, P+33 the one before; look-at points:
//   P-12 newest, P+69 previous, P+75 the one before.
// fcfix hands SetPose the same slide one tick later (previous -> newest) instead, at the
// script's own progress through the tick. The script's state is untouched; when the
// variables around a pose don't fit this layout exactly, the pose passes unchanged.
constexpr DWORD kSetPoseFn = 0x66a4f0;
const BYTE kSetPosePrologue[] = {0x53, 0x8B, 0xD9, 0x8B, 0x4C, 0x24, 0x08, 0x56};
using SetPose_t = DWORD(__fastcall*)(void*, void*, DWORD, const float*);
SetPose_t oSetPose;
bool g_responsiveCamera = true;

bool Near3(const float* a, const float* b, float tol) {
    return fabsf(a[0] - b[0]) <= tol && fabsf(a[1] - b[1]) <= tol && fabsf(a[2] - b[2]) <= tol;
}

// Look-at rotation as the script builds it: right = norm(up x fwd) (no roll), up' = fwd x right.
bool LookAt(const float* from, const float* to, float* rot) {
    float f[3] = {to[0] - from[0], to[1] - from[1], to[2] - from[2]};
    float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
    float rl = sqrtf(f[2] * f[2] + f[0] * f[0]);
    if (fl < 1e-4f || rl < 1e-4f * fl) return false;
    for (float& c : f) c /= fl;
    float r[3] = {f[2] / (rl / fl), 0.0f, -f[0] / (rl / fl)};
    float u[3] = {f[1] * r[2] - f[2] * r[1], f[2] * r[0] - f[0] * r[2], f[0] * r[1] - f[1] * r[0]};
    memcpy(rot, r, 12);
    memcpy(rot + 3, u, 12);
    memcpy(rot + 6, f, 12);
    return true;
}

DWORD __fastcall hSetPose(void* self, void*, DWORD view, const float* pose) {
    float ahead[12];
    const float* P = pose - 15;
    if (g_responsiveCamera && g_missionMode && pose && !IsBadReadPtr(P - 27, (75 + 3 + 27) * 4) &&
        Near3(P, pose + 9, 0.0f)) {
        const float *D = P, *F = P + 3, *N = P - 27, *Pv = P + 27, *PP = P + 33, *FN = P - 12, *FPv = P + 69, *FPP = P + 75;
        // The script's progress through the tick, from where it drew the camera between the
        // older targets (largest axis); while those two are equal, from the time since the
        // newest target changed.
        static float lastN[3];
        static DWORD tickStart = 0, tickLen = 125;
        DWORD now = FineTickCount();
        if (!Near3(N, lastN, 0.0f)) {
            DWORD len = now - tickStart;
            if (len >= 60 && len <= 250) tickLen = len;
            tickStart = now;
            memcpy(lastN, N, 12);
        }
        int axis = 0;
        for (int i = 1; i < 3; ++i)
            if (fabsf(Pv[i] - PP[i]) > fabsf(Pv[axis] - PP[axis])) axis = i;
        float span = Pv[axis] - PP[axis], a;
        int why = 0;  // 0 = fits; else the failed check (for the log)
        if (fabsf(span) > 1e-3f) {
            a = (D[axis] - PP[axis]) / span;
            if (!(a > -0.05f && a < 1.5f)) why = 1;
            for (int i = 0; i < 3 && !why; ++i) {
                if (fabsf(PP[i] + (Pv[i] - PP[i]) * a - D[i]) >= 0.05f + 0.002f * fabsf(Pv[i] - PP[i])) why = 2;
                else if (fabsf(FPP[i] + (FPv[i] - FPP[i]) * a - F[i]) >= 0.05f + 0.002f * fabsf(FPv[i] - FPP[i])) why = 3;
            }
        } else {
            a = (now - tickStart) / (float)tickLen;
            if (!Near3(D, Pv, 0.05f)) why = 4;
            else if (!Near3(F, FPv, 0.05f)) why = 5;
        }
        a = std::max(0.0f, std::min(1.0f, a));
        // The pose must be the script's look-at of D -> F (else this isn't that camera).
        float check[9];
        if (!why && !LookAt(D, F, check)) why = 6;
        for (int i = 0; i < 9 && !why; ++i)
            if (fabsf(check[i] - pose[i]) >= 2e-3f) why = 7;
        bool fits = why == 0;
        static int lastWhy = -1;
        if (why != lastWhy && Budget("camahead-fit", 40))
            Log("Responsive camera: pose %p (view %lu) %s %d at t=%lu, a=%.3f", pose, view, why ? "doesn't fit, check" : "fits", why, now, a);
        lastWhy = why;
        float to[3], at[3];
        for (int i = 0; i < 3; ++i) {
            to[i] = Pv[i] + (N[i] - Pv[i]) * a;
            at[i] = FPv[i] + (FN[i] - FPv[i]) * a;
        }
        if (fits && LookAt(to, at, ahead)) {
            memcpy(ahead + 9, to, 12);
            if (Budget("camahead", 1)) Log("Responsive camera: drawing the script camera one tick ahead (pose %p)", pose);
            return oSetPose(self, nullptr, view, ahead);
        }
    }
    return oSetPose(self, nullptr, view, pose);
}

void HookSetPose() {
    auto* fn = reinterpret_cast<BYTE*>(kSetPoseFn);
    if (IsBadReadPtr(fn, sizeof(kSetPosePrologue)) || memcmp(fn, kSetPosePrologue, sizeof(kSetPosePrologue)) != 0) {
        Log("Responsive camera: skipped (unexpected code)");
        return;
    }
    auto* tramp = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    memcpy(tramp, fn, 8);
    tramp[8] = 0xE9;
    *reinterpret_cast<DWORD*>(tramp + 9) = (DWORD)(fn + 8) - (DWORD)(tramp + 13);
    oSetPose = reinterpret_cast<SetPose_t>(tramp);
    DWORD old;
    VirtualProtect(fn, 8, PAGE_EXECUTE_READWRITE, &old);
    fn[0] = 0xE9;
    *reinterpret_cast<DWORD*>(fn + 1) = (DWORD)reinterpret_cast<void*>(hSetPose) - (DWORD)(fn + 5);
    fn[5] = fn[6] = fn[7] = 0x90;
    VirtualProtect(fn, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, 8);
    Log("Responsive camera: hooked SetPose");
}

HRESULT WINAPI hDICreateDevice(IDirectInputA* di, REFGUID g, LPDIRECTINPUTDEVICEA* out, LPUNKNOWN outer) {
    HRESULT hr = oDICreateDevice(di, g, out, outer);
    Log("DirectInput::CreateDevice(%s) -> 0x%08lx", g == GUID_SysKeyboard ? "keyboard" : g == GUID_SysMouse ? "mouse" : "other", hr);
    if (SUCCEEDED(hr) && out && *out) {
        HookVtable(*out, 7, hDIAcquire, oDIAcquire);
        HookVtable(*out, 9, hDIGetState, oDIGetState);
        HookVtable(*out, 10, hDIGetData, oDIGetData);
        HookVtable(*out, 13, hDISetCoop, oDISetCoop);
    }
    return hr;
}

using DirectInputCreateA_t = HRESULT(WINAPI*)(HINSTANCE, DWORD, LPDIRECTINPUTA*, LPUNKNOWN);
DirectInputCreateA_t oDirectInputCreateA;

HRESULT WINAPI hDirectInputCreateA(HINSTANCE inst, DWORD ver, LPDIRECTINPUTA* out, LPUNKNOWN outer) {
    HRESULT hr = oDirectInputCreateA(inst, ver, out, outer);
    Log("DirectInputCreateA(version 0x%lx) -> 0x%08lx", ver, hr);
    if (SUCCEEDED(hr) && out && *out) HookVtable(*out, 3, hDICreateDevice, oDICreateDevice);
    return hr;
}

// ---------------------------------------------------------------------------------------
// Game code: stage camera setup (focom.exe 1.1, sha256 2dbc5963...).
//
// FUN_0074eb80 is a virtual method of the render-stage class (vtable slots at 0x7d8cd0 and
// 0x7db4c8). Its argument is the stage camera: +0x57 = FOV is horizontal, +0x58 = tan of
// half the FOV. It builds the projection through FUN_007714d0 -> SetTransform.

constexpr DWORD g_expectedTimestamp = 0x38d928bc;  // PE header of focom.exe 1.1 (base 0x400000, no ASLR)
constexpr DWORD kStageCameraSlots[] = {0x7d8cd0, 0x7db4c8};
constexpr DWORD kStageCameraFn = 0x74eb80;
using StageCamera_t = void(__thiscall*)(void* self, BYTE* camera);
StageCamera_t oStageCamera;

// Camera copy operator FUN_006757d0 (thiscall, dst = ecx, src = arg): copies the 0x9c-byte
// camera, FOV included. The game copies its master camera into the stage cameras whenever
// the view changes, and the culling setup (FUN_00743220) reads the FOV right after that,
// before the stage setup runs. So the FOV is widened inside the copy too.
constexpr DWORD kCameraCopyFn = 0x6757d0;
constexpr BYTE kCameraCopyPrologue[8] = {0x53, 0x55, 0x8B, 0x6C, 0x24, 0x0C, 0x8B, 0xD9};  // push ebx/ebp; mov ebp,[esp+0xc]; mov ebx,ecx
using CameraCopy_t = void*(__thiscall*)(BYTE* dst, BYTE* src);
CameraCopy_t oCameraCopy;  // trampoline

// FOV values fcfix produced. A camera holding one of these is already widened (for example
// a copy of a widened camera); anything else is a fresh value from the game.
std::set<float> g_wideFovs;
// Stage aspect factors (+0xf8, used by culling for the vertical extent) we already scaled.
std::map<BYTE*, float> g_stageAspect;
std::map<BYTE*, float> g_stageVAspect;  // near world stages: aspect we set for the compact HUD's taller view

bool IsWidePerspective(const BYTE* camera) { return camera && g_wideScale != 1.0f && camera[0x54] && camera[0x57]; }

// A stage drawn into the front depth slices is the HUD's 3D panels, not the world (checked
// in a mission: excluding the 0.038 stage removes the parked panels and leaves the units
// untouched). Learned from the stage's own SetViewport call on an earlier frame.
// The near world stage (troopers, terrain, buildings: a thick depth slice starting in front of
// 0.1) is widened like the far one. FCFIX_WIDEN_NEAR=0 restores the old behaviour (it was
// left 4:3 and so drawn ~33% too wide); the HUD's 3D panels own thin slices and stay as is.
// (g_widenNear is declared with the stage maps, above hSetTransform)

bool IsHudStage(BYTE* camera) {
    auto it = g_stageMinZ.find(camera);
    if (it == g_stageMinZ.end()) return false;
    // A thick slice is world (the near world stage); HUD panels drawn in it with an identity
    // view are un-widened per draw (DrawHudPasses).
    if (g_widenNear && IsWorldStage(camera)) return false;
    // Test switch: FCFIX_NOWIDEN_SLICES="0.509,0.038" also treats stages starting at
    // those depths as HUD.
    static std::vector<float> extra = [] {
        std::vector<float> v;
        char s[128];
        if (GetEnvironmentVariableA("FCFIX_NOWIDEN_SLICES", s, sizeof(s)))
            for (char* t = strtok(s, ","); t; t = strtok(nullptr, ",")) v.push_back((float)atof(t));
        return v;
    }();
    for (float z : extra)
        if (fabsf(it->second - z) < 0.002f) return true;
    // Mission layout (back to front): sky 0.991, 2D 0.981, world 0.509, HUD 3D 0.038
    // (objectives frame, slide-in panels), 2D 0.028 / 0.019, HUD 3D 0.009, 2D 0.000.
    return it->second < 0.1f;
}

void WidenCameraFov(BYTE* camera, const char* where) {
    float* tanHalf = reinterpret_cast<float*>(camera + 0x58);
    if (*tanHalf <= 0.0f || g_wideFovs.count(*tanHalf)) return;
    float original = *tanHalf;
    *tanHalf = original / g_wideScale;
    g_wideFovs.insert(*tanHalf);
    if (Budget("widen", 30)) Log("Widescreen: %s camera %p tan(fov/2) %.4f -> %.4f", where, camera, original, *tanHalf);
}

extern bool g_watchArmed;
extern volatile bool g_watchArmRequested;
extern BYTE* volatile g_scriptCamPos;
void ArmFovWatch(BYTE* camera, DWORD ofs, bool allThreadsWrites = false);

void* __fastcall hCameraCopy(BYTE* dst, void* /*edx*/, BYTE* src) {
    void* r = oCameraCopy(dst, src);
    if (Budget("camcopy", 3)) Log("camera copy %p -> %p", src, dst);  // (also the mission marker for tests)
    g_cameraCopiedThisFrame = true;
    // Diagnostics: dump the master camera's floats when they change (FCFIX_DUMP_CAMERA=1).
    static bool dump = [] { char s[8]; return GetEnvironmentVariableA("FCFIX_DUMP_CAMERA", s, sizeof(s)) && s[0] == '1'; }();
    static float last[0x9c / 4];
    static BYTE* firstDst = nullptr;
    if (dump && src && g_missionMode && IsWidePerspective(dst) && !firstDst) firstDst = dst;
    if (dump && src && dst == firstDst && memcmp(last, src, sizeof(last)) != 0 && Budget("camdump", 5000)) {
        char line[1200];
        int len = 0;
        const float* f = reinterpret_cast<const float*>(src);
        for (int i = 0; i < 0x9c / 4; ++i)
            if (f[i] != last[i]) len += snprintf(line + len, sizeof(line) - len, " +%02x:%.3f", i * 4, f[i]);
        memcpy(last, src, sizeof(last));
        LARGE_INTEGER q, fr;
        QueryPerformanceCounter(&q);
        QueryPerformanceFrequency(&fr);
        Log("camdump t=%.1fms%s", q.QuadPart * 1000.0 / fr.QuadPart, line);
    }
    // FCFIX_WATCH_MASTER=<offset>: watch that field of the camera copied into the stages.
    static DWORD watchMaster = [] {
        char s[16];
        return GetEnvironmentVariableA("FCFIX_WATCH_MASTER", s, sizeof(s)) ? strtoul(s, nullptr, 0) : 0;
    }();
    // The world camera: the source of copies into the first widened stage of a mission (as the
    // camera dump below).
    static BYTE* watchDst = nullptr;
    if (watchMaster && src && g_missionMode && IsWidePerspective(dst) && !watchDst) watchDst = dst;
    if (watchMaster && g_watchArmRequested && dst == watchDst && Budget("copystack", 1)) {
        // Who builds the camera each frame: our caller chain (EBP frames) at the world copy.
        DWORD* ebp = reinterpret_cast<DWORD*>(_AddressOfReturnAddress()) - 1;
        char line[400];
        int len = snprintf(line, sizeof(line), "copy stack (src %p):", src);
        for (int i = 0; i < 12 && !IsBadReadPtr(ebp, 8); ++i) {
            len += snprintf(line + len, sizeof(line) - len, " %08lx", ebp[1]);
            DWORD* next = reinterpret_cast<DWORD*>(ebp[0]);
            if (next <= ebp) break;
            ebp = next;
        }
        Log("%s", line);
    }
    // FCFIX_DUMP_VIEWOBJ=1: the object the stage setup at 0x742295 builds the camera from (its
    // argument [esp+0x484]; from here: return address + 8 + 0x484). Log which of its first
    // 0x200 bytes (as floats) change between copies.
    static bool dumpObj = [] { char s[8]; return GetEnvironmentVariableA("FCFIX_DUMP_VIEWOBJ", s, sizeof(s)) && s[0] == '1'; }();
    if (dumpObj && g_missionMode && _ReturnAddress() == reinterpret_cast<void*>(0x74230d)) {
        BYTE* ret = static_cast<BYTE*>(_AddressOfReturnAddress());
        BYTE* obj = *reinterpret_cast<BYTE**>(ret + 8 + 0x484);
        static BYTE* lastObj = nullptr;
        static float lastF[0x80];
        if (!lastObj) lastObj = obj, Log("viewobj %p (tracking this one)", obj);
        if (obj == lastObj && g_watchArmRequested && !g_watchArmed) {
            Log("watch: view object %p +0x28 (writes, all threads)", obj);
            ArmFovWatch(obj, 0x28, true);
        }
        if (obj == lastObj && !IsBadReadPtr(obj, 0x200)) {
            const float* f = reinterpret_cast<const float*>(obj);
            if (!g_watchArmRequested && Budget("viewobj", 400)) {
                char line[1500];
                int len = 0;
                for (int i = 0; i < 0x80 && len < 1400; ++i)
                    if (f[i] != lastF[i]) len += snprintf(line + len, sizeof(line) - len, " +%03x:%.3f", i * 4, f[i]);
                memcpy(lastF, f, sizeof(lastF));
                LARGE_INTEGER q, fr;
                QueryPerformanceCounter(&q);
                QueryPerformanceFrequency(&fr);
                if (len) Log("viewobj t=%.1fms%s", q.QuadPart * 1000.0 / fr.QuadPart, line);
            }
        }
    }
    // Once the chase found the script's camera position variable: log which floats around it
    // change, per frame, to find the script's camera velocity and its dynamics.
    static BYTE* varsDst = nullptr;
    if (g_scriptCamPos && !varsDst && IsWidePerspective(dst)) varsDst = dst;
    static DWORD varsLast = 0;
    if (g_scriptCamPos && dst == varsDst && FineTickCount() - varsLast >= 8 && !IsBadReadPtr(g_scriptCamPos - 0x800, 0x1000) &&
        Budget("scriptvars", 1500)) {
        varsLast = FineTickCount();
        static float lastV[0x400];
        const float* f = reinterpret_cast<const float*>(g_scriptCamPos - 0x800);
        char line[6000];
        int len = 0;
        for (int i = 0; i < 0x400 && len < 5900; ++i)
            if (f[i] != lastV[i] && (f[i] == f[i]) && fabsf(f[i]) < 1e7f && fabsf(f[i]) > 1e-12f)
                len += snprintf(line + len, sizeof(line) - len, " %+d:%.7g", i * 4 - 0x800, f[i]);
        memcpy(lastV, f, sizeof(lastV));
        LARGE_INTEGER q, fr;
        QueryPerformanceCounter(&q);
        QueryPerformanceFrequency(&fr);
        if (len) Log("scriptvars t=%.1fms%s", q.QuadPart * 1000.0 / fr.QuadPart, line);
    }
    if (watchMaster && g_watchArmRequested && !g_watchArmed && src && dst == watchDst) {
        Log("watch: master camera %p, field +0x%lx", src, watchMaster);
        ArmFovWatch(src, watchMaster, true);
    }
    if (IsWidePerspective(dst)) WidenCameraFov(dst, "copied");
    return r;
}

// ---- debug: hardware watchpoint on a camera's FOV (FCFIX_WATCH_FOV=1) ----
// Logs the code address of every write to camera+0x58 on the render thread, to find where
// the game sets its camera FOV.
bool g_watchFov = false;
bool g_watchArmed = false;
void* g_watchAddr = nullptr;
BYTE* volatile g_scriptCamPos = nullptr;  // the camera script's position variable (FCFIX_WATCH_CHASE)

struct ArmRequest {
    DWORD threadId;
    void* addr;
};
DWORD WINAPI ArmWatchThread(LPVOID p);

LONG CALLBACK WatchHandler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    if (!(c->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    // Log each distinct code address once (reads happen every frame).
    static DWORD seen[64];
    static int nSeen = 0;
    bool known = false;
    for (int i = 0; i < nSeen; ++i) known |= seen[i] == c->Eip;
    if (!known && nSeen < 64) {
        seen[nSeen++] = c->Eip;
        Log("watch: FOV accessed by code at %08lx (next instruction), value %.4f", c->Eip, *static_cast<float*>(g_watchAddr));
    }
    // FCFIX_WATCH_CHASE=1: when the write is the view-slot pose copy in 0x66b780 (dest pose at
    // [ebp-0x14], source pose at edx-0x24 until 0x66bb15), move the watch to the same field of
    // the source, on all threads, to climb to whoever really moves the camera.
    static bool chase = [] { char s[8]; return GetEnvironmentVariableA("FCFIX_WATCH_CHASE", s, sizeof(s)) && s[0] == '1'; }();
    if (chase && c->Eip >= 0x66bb05 && c->Eip <= 0x66bb15) {
        DWORD dstBase = *reinterpret_cast<DWORD*>(c->Ebp - 0x14);
        DWORD srcBase = c->Edx - 0x24;
        DWORD ofs = reinterpret_cast<DWORD>(g_watchAddr) - dstBase;
        if (ofs < 0x30 && srcBase != dstBase) {
            void* next = reinterpret_cast<void*>(srcBase + ofs);
            Log("watch: chase %p -> %p (pose +0x%lx)", g_watchAddr, next, ofs);
            g_watchAddr = next;
            nSeen = 0;
            c->Dr0 = reinterpret_cast<DWORD>(next);
            CloseHandle(CreateThread(nullptr, 0, ArmWatchThread, new ArmRequest{0, next}, 0, nullptr));
        }
    }
    // Any new writer while chasing: log the code addresses on the stack (its callers).
    if (chase && !known) {
        char line[600];
        int len = snprintf(line, sizeof(line), "watch: stack at %08lx:", c->Eip);
        const DWORD* sp = reinterpret_cast<const DWORD*>(c->Esp);
        for (int i = 0; i < 160 && len < 560; ++i)
            if (sp[i] >= 0x401000 && sp[i] < 0x7d0000) len += snprintf(line + len, sizeof(line) - len, " [%d]%08lx", i, sp[i]);
        Log("%s", line);
    }
    // The view SetPose setter (0x66a5xx, eax = dest pose + 0x24, edx = source pose + 0x24):
    // chase into the pose it was given.
    static int setPoseChases = 0;
    if (chase && c->Eip >= 0x66a613 && c->Eip <= 0x66a61d && setPoseChases < 1) {
        DWORD ofs = reinterpret_cast<DWORD>(g_watchAddr) - (c->Eax - 0x24);
        if (ofs < 0x30) {
            ++setPoseChases;
            void* next = reinterpret_cast<void*>(c->Edx - 0x24 + ofs);
            Log("watch: chase SetPose %p -> %p (pose +0x%lx)", g_watchAddr, next, ofs);
            g_watchAddr = next;
            nSeen = 0;
            c->Dr0 = reinterpret_cast<DWORD>(next);
            CloseHandle(CreateThread(nullptr, 0, ArmWatchThread, new ArmRequest{0, next}, 0, nullptr));
        }
    }
    // The script pose builder (0x5fbcxx copies the position vector from [ebp] to pose +0x24):
    // chase into that vector (the script's camera position).
    static int builderChases = 0;
    if (chase && c->Eip == 0x5fbcc0 && builderChases < 1) {
        ++builderChases;
        void* next = reinterpret_cast<void*>(c->Ebp);
        g_scriptCamPos = static_cast<BYTE*>(next);
        Log("watch: chase pose builder %p -> %p (position x)", g_watchAddr, next);
        g_watchAddr = next;
        nSeen = 0;
        c->Dr0 = reinterpret_cast<DWORD>(next);
        CloseHandle(CreateThread(nullptr, 0, ArmWatchThread, new ArmRequest{0, next}, 0, nullptr));
    }
    // The native at 0x5e7490 that produced the position: it looks up an object by id
    // ([ebx+0x18]->vt[0x90](id >> 16)) and asks it (vt[0x10]) for the vector. Log both vtables.
    static int producerLogs = 0;
    if (chase && c->Eip == 0x5e7515 && producerLogs < 1) {
        ++producerLogs;
        BYTE* esi = reinterpret_cast<BYTE*>(c->Esi);
        DWORD word = *reinterpret_cast<DWORD*>(esi + 0xc);
        BYTE* mgr = *reinterpret_cast<BYTE**>(c->Ebx + 0x18);
        DWORD* mgrVt = *reinterpret_cast<DWORD**>(mgr);
        using Lookup = void*(__thiscall*)(void*, DWORD);
        void* obj = reinterpret_cast<Lookup>(mgrVt[0x90 / 4])(mgr, (word >> 16) & 0xffff);
        DWORD* objVt = obj ? *reinterpret_cast<DWORD**>(obj) : nullptr;
        if (obj) {  // native library: function table at +0x10, entry -> function pointer
            DWORD** table = *reinterpret_cast<DWORD***>(static_cast<BYTE*>(obj) + 0x10);
            DWORD* entry = table ? table[word & 0xffff] : nullptr;
            Log("watch: native function %08lx", entry ? entry[0] : 0);
        }
        Log("watch: position from object %p (id %lu, sub %lu) vtable %p fn %08lx; manager %p vtable %p lookup %08lx",
            obj, (word >> 16) & 0xffff, word & 0xffff, objVt, objVt ? objVt[4] : 0, mgr, mgrVt, mgrVt[0x90 / 4]);
    }
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

bool ArmWatchOn(DWORD threadId, void* addr, bool writesOnly) {
    HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, threadId);
    BOOL ok = FALSE;
    if (t && SuspendThread(t) != (DWORD)-1) {
        CONTEXT c = {};
        c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        GetThreadContext(t, &c);
        c.Dr0 = reinterpret_cast<DWORD>(addr);
        // L0, 4 bytes, read/write (11) or write only (01)
        c.Dr7 = (c.Dr7 & ~0x000F0003u) | 0x1u | ((writesOnly ? 0x1u : 0x3u) << 16) | (0x3u << 18);
        ok = SetThreadContext(t, &c);
        ResumeThread(t);
    }
    if (t) CloseHandle(t);
    return ok != FALSE;
}

DWORD WINAPI ArmWatchThread(LPVOID p) {
    auto* req = static_cast<ArmRequest*>(p);
    if (req->threadId) {
        bool ok = ArmWatchOn(req->threadId, req->addr, false);
        Log("watch: armed on %p (thread %lu) ok=%d", req->addr, req->threadId, ok);
    } else {
        // All threads of the game, writes only (finds whoever moves a value).
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te = {sizeof(te)};
        int n = 0, armed = 0;
        for (BOOL more = Thread32First(snap, &te); more; more = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
            ++n;
            armed += ArmWatchOn(te.th32ThreadID, req->addr, true);
        }
        CloseHandle(snap);
        Log("watch: armed (writes only) on %p in %d of %d threads", req->addr, armed, n);
    }
    delete req;
    return 0;
}

void ArmFovWatch(BYTE* camera, DWORD ofs, bool allThreadsWrites) {
    g_watchArmed = true;
    g_watchAddr = camera + ofs;
    AddVectoredExceptionHandler(1, WatchHandler);
    CloseHandle(CreateThread(nullptr, 0, ArmWatchThread,
                             new ArmRequest{allThreadsWrites ? 0 : GetCurrentThreadId(), g_watchAddr}, 0, nullptr));
}

void __fastcall hStageCamera(void* self, void* /*edx*/, BYTE* camera) {
    if (g_watchFov && !g_watchArmed && camera && camera[0x54] && camera[0x57]) ArmFovWatch(camera, 0x58);
    if (camera && g_stageMinZ.count(camera)) {
        static std::set<BYTE*> described;
        if (described.insert(camera).second && described.size() < 30)
            Log("stage %p: %s, depth slice from %.3f, tan(fov/2) %.4f, near %.1f", camera,
                camera[0x54] ? "perspective" : "orthographic", g_stageMinZ[camera],
                *reinterpret_cast<float*>(camera + 0x58), *reinterpret_cast<float*>(camera + 0x34));
    }
    if (camera && !camera[0x54]) {  // learn the depth slice of 2D stages too (for the log)
        g_curStageCamera = camera;
        oStageCamera(self, camera);
        g_curStageCamera = nullptr;
        return;
    }
    // +0x54: perspective camera (orthographic 2D stages use the same struct with +0x58 as
    // the view width; those are handled in SetTransform instead).
    if (IsWidePerspective(camera) && IsHudStage(camera)) {
        // The HUD's 3D panels (objectives frame, slide-in map/score panels parked just
        // off-screen): keep their original view so nothing parked becomes visible and HUD
        // clicks stay exact. Undo any widening that reached this camera through a copy.
        float* tanHalf = reinterpret_cast<float*>(camera + 0x58);
        if (g_wideFovs.count(*tanHalf)) *tanHalf *= g_wideScale;
        auto it = g_stageAspect.find(camera);
        if (it != g_stageAspect.end() && it->second == *reinterpret_cast<float*>(camera + 0xf8)) {
            *reinterpret_cast<float*>(camera + 0xf8) /= g_wideScale * WorldVStretch();
            g_stageAspect.erase(it);
        }
        if (Budget("hudstage", 5)) Log("Widescreen: stage %p is a HUD 3D stage (front depth slice); not widened", camera);
        // The near world stage lands here too (its slice starts in front of 0.1); with the
        // compact HUD it gets the taller view like the far one (culling and picking).
        // FCFIX_WATCH_NEAR=<offset>: watch that field of the near world stage's camera.
        static DWORD watchNear = [] {
            char s[16];
            return GetEnvironmentVariableA("FCFIX_WATCH_NEAR", s, sizeof(s)) ? strtoul(s, nullptr, 0) : 0;
        }();
        if (watchNear && !g_watchArmed && IsWorldStage(camera)) {
            Log("watch: near world stage camera %p, field +0x%lx", camera, watchNear);
            ArmFovWatch(camera, watchNear);
        }
        if (WorldVStretch() > 1 && IsWorldStage(camera)) {
            float* aspect = reinterpret_cast<float*>(camera + 0xf8);
            auto v = g_stageVAspect.find(camera);
            if (v == g_stageVAspect.end() || v->second != *aspect) {
                float original = *aspect;
                *aspect = original * WorldVStretch();
                g_stageVAspect[camera] = *aspect;
                if (Budget("vaspect", 10)) Log("Compact HUD: near world stage %p aspect %.4f -> %.4f", camera, original, *aspect);
            }
        }
        g_curStageCamera = camera;
        oStageCamera(self, camera);
        g_curStageCamera = nullptr;
        return;
    }
    if (IsWidePerspective(camera)) {
        WidenCameraFov(camera, "stage");
        // Culling's vertical extent is fov * aspect(+0xf8) * H/W; scale the aspect so the
        // wider horizontal FOV doesn't widen it vertically too.
        float* aspect = reinterpret_cast<float*>(camera + 0xf8);
        auto it = g_stageAspect.find(camera);
        if (it == g_stageAspect.end() || it->second != *aspect) {
            float original = *aspect;
            *aspect = original * g_wideScale * WorldVStretch();
            g_stageAspect[camera] = *aspect;
            if (Budget("aspect", 10)) Log("Widescreen: stage %p aspect %.4f -> %.4f", camera, original, *aspect);
        }
        g_inWideCamera = true;
        g_curStageCamera = camera;
        oStageCamera(self, camera);
        g_curStageCamera = nullptr;
        g_inWideCamera = false;
        return;
    }
    if (camera && g_wideScale != 1.0f && camera[0x54] && !camera[0x57] && Budget("vfov", 3))
        Log("Widescreen: camera %p uses a vertical FOV; left as is", camera);
    oStageCamera(self, camera);
}

// ---- Culling's vertical extent ----
// The culling setup (FUN_00743220) refreshes the stage camera's +0xf0..+0xf8 (incl. the
// vertical factor at +0xf8, back to 1.0) every frame and reads +0xf8 right after (0x7433b5:
// tanY = +0xf8 * fov * H/W) - before the stage setup where fcfix scales it. So culling never
// saw that scaling. For the compact HUD's taller view that cut off the top of the terrain;
// patch the read to use the scaled value.
constexpr DWORD kCullAspectRead = 0x7433b5;  // fld dword ptr [ebx+edi+0xf8]
const BYTE kCullAspectBytes[] = {0xD9, 0x84, 0x3B, 0xF8, 0x00, 0x00, 0x00};
float g_cullAspect;
DWORD g_cullAspectReturn = kCullAspectRead + sizeof(kCullAspectBytes);

void __cdecl CullAspectFor(BYTE* camera) {
    float a = *reinterpret_cast<float*>(camera + 0xf8);
    if (IsWidePerspective(camera) && !IsHudStage(camera)) a *= g_wideScale * WorldVStretch();
    else if (IsWidePerspective(camera) && IsWorldStage(camera)) a *= WorldVStretch();
    g_cullAspect = a;
}

__declspec(naked) void CullAspectStub() {
    __asm {
        pushad
        lea eax, [ebx + edi]
        push eax
        call CullAspectFor
        add esp, 4
        popad
        fld dword ptr [g_cullAspect]
        jmp dword ptr [g_cullAspectReturn]
    }
}

void PatchCullAspect() {
    auto* at = reinterpret_cast<BYTE*>(kCullAspectRead);
    if (memcmp(at, kCullAspectBytes, sizeof(kCullAspectBytes)) != 0) {
        Log("Culling aspect patch skipped: unexpected code");
        return;
    }
    DWORD old;
    VirtualProtect(at, sizeof(kCullAspectBytes), PAGE_EXECUTE_READWRITE, &old);
    at[0] = 0xE9;
    *reinterpret_cast<DWORD*>(at + 1) = (DWORD)reinterpret_cast<void*>(CullAspectStub) - (DWORD)(at + 5);
    at[5] = at[6] = 0x90;
    VirtualProtect(at, sizeof(kCullAspectBytes), old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, sizeof(kCullAspectBytes));
    Log("Patched culling's vertical extent");
}

void HookGameCode() {
    // Only patch the exact build these addresses come from.
    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != g_expectedTimestamp) {
        Log("Game code hooks skipped: focom.exe timestamp 0x%08lx is not the known v1.1 build", nt->FileHeader.TimeDateStamp);
        return;
    }
    for (DWORD slot : kStageCameraSlots) {
        void** p = reinterpret_cast<void**>(slot);
        if (*p != reinterpret_cast<void*>(kStageCameraFn)) {
            Log("Game code hooks skipped: vtable slot 0x%08lx holds %p, expected 0x%08lx", slot, *p, kStageCameraFn);
            return;
        }
    }
    oStageCamera = reinterpret_cast<StageCamera_t>(kStageCameraFn);
    for (DWORD slot : kStageCameraSlots) PatchPointer(reinterpret_cast<void**>(slot), reinterpret_cast<void*>(hStageCamera));
    Log("Hooked stage camera setup (2 vtable slots)");

    // Camera copy: inline hook. Trampoline = the 8 prologue bytes + jmp back.
    auto* fn = reinterpret_cast<BYTE*>(kCameraCopyFn);
    if (memcmp(fn, kCameraCopyPrologue, sizeof(kCameraCopyPrologue)) != 0) {
        Log("Camera copy hook skipped: unexpected prologue");
        return;
    }
    auto* tramp = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    memcpy(tramp, fn, 8);
    tramp[8] = 0xE9;
    *reinterpret_cast<DWORD*>(tramp + 9) = (DWORD)(fn + 8) - (DWORD)(tramp + 13);
    oCameraCopy = reinterpret_cast<CameraCopy_t>(tramp);
    DWORD old;
    VirtualProtect(fn, 8, PAGE_EXECUTE_READWRITE, &old);
    fn[0] = 0xE9;
    *reinterpret_cast<DWORD*>(fn + 1) = (DWORD)reinterpret_cast<void*>(hCameraCopy) - (DWORD)(fn + 5);
    fn[5] = fn[6] = fn[7] = 0x90;
    VirtualProtect(fn, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, 8);
    Log("Hooked camera copy");
    if (g_wideScale != 1.0f) PatchCullAspect();
}

// ---------------------------------------------------------------------------------------
// Audio: headless runs are silent. Every Miles sample is started at volume 0 and kept
// there; CD audio and PlaySound are swallowed. (Also the place for the music fixes.)

using AIL_set_sample_volume_t = void(__stdcall*)(void*, int);
using AIL_start_sample_t = void(__stdcall*)(void*);
using mciSendStringA_t = MCIERROR(WINAPI*)(LPCSTR, LPSTR, UINT, HWND);
using PlaySoundA_t = BOOL(WINAPI*)(LPCSTR, HMODULE, DWORD);
AIL_set_sample_volume_t oAIL_set_sample_volume;
AIL_start_sample_t oAIL_start_sample;
mciSendStringA_t oMciSendStringA;
PlaySoundA_t oPlaySoundA;

void __stdcall hAIL_set_sample_volume(void* s, int volume) { oAIL_set_sample_volume(s, g_headless ? 0 : volume); }
void __stdcall hAIL_start_sample(void* s) {
    if (g_audioLog && Budget("ailstart", 400)) Log("AIL start_sample(%p)", s);
    if (g_headless && oAIL_set_sample_volume) oAIL_set_sample_volume(s, 0);
    oAIL_start_sample(s);
}
MCIERROR WINAPI hMciSendStringA(LPCSTR cmd, LPSTR ret, UINT len, HWND cb) {
    if (cmd && Budget("mci", 50)) Log("mciSendString(\"%s\")%s", cmd, g_headless ? " (headless: skipped)" : "");
    if (g_headless) {
        if (ret && len) ret[0] = 0;
        return 0;
    }
    return oMciSendStringA(cmd, ret, len, cb);
}
BOOL WINAPI hPlaySoundA(LPCSTR snd, HMODULE mod, DWORD flags) {
    if (g_headless) return TRUE;
    return oPlaySoundA(snd, mod, flags);
}

// ---- audio diagnostics (FCFIX_AUDIO_LOG=1): which samples the game plays and how ----
using AIL_set_sample_file_t = int(__stdcall*)(void*, const void*, int);
using AIL_set_named_sample_file_t = int(__stdcall*)(void*, const char*, const void*, int, int);
using AIL_set_sample_loop_count_t = void(__stdcall*)(void*, int);
using AIL_end_sample_t = void(__stdcall*)(void*);
using AIL_sample_status_t = unsigned(__stdcall*)(void*);
using AIL_release_sample_handle_t = void(__stdcall*)(void*);
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
AIL_set_sample_file_t oAIL_set_sample_file;
AIL_set_named_sample_file_t oAIL_set_named_sample_file;
AIL_set_sample_loop_count_t oAIL_set_sample_loop_count;
AIL_end_sample_t oAIL_end_sample;
AIL_sample_status_t oAIL_sample_status;
AIL_release_sample_handle_t oAIL_release_sample_handle;
CreateFileA_t oCreateFileA;
std::map<void*, unsigned> g_statusPolls;  // sample -> status calls since last log

// Duration of an in-memory RIFF/WAVE image, or -1.
double WaveSeconds(const void* image, int size) {
    auto* p = static_cast<const BYTE*>(image);
    if (!p || (size > 0 && size < 44) || memcmp(p, "RIFF", 4) != 0 || memcmp(p + 8, "WAVE", 4) != 0) return -1;
    DWORD bytesPerSec = *reinterpret_cast<const DWORD*>(p + 28);
    // find "data" chunk
    DWORD off = 12, total = *reinterpret_cast<const DWORD*>(p + 4) + 8;
    while (off + 8 <= total && off < 1 << 20) {
        DWORD len = *reinterpret_cast<const DWORD*>(p + off + 4);
        if (memcmp(p + off, "data", 4) == 0) return bytesPerSec ? (double)len / bytesPerSec : -1;
        off += 8 + len + (len & 1);
    }
    return -1;
}

int __stdcall hAIL_set_sample_file(void* s, const void* image, int block) {
    int r = oAIL_set_sample_file(s, image, block);
    if (g_audioLog && Budget("ailfile", 400))
        Log("AIL set_sample_file(%p, %p, block %d) -> %d  [%.2fs wav]", s, image, block, r, WaveSeconds(image, 0));
    return r;
}
int __stdcall hAIL_set_named_sample_file(void* s, const char* type, const void* image, int size, int block) {
    int r = oAIL_set_named_sample_file(s, type, image, size, block);
    if (g_audioLog && Budget("ailnamed", 400))
        Log("AIL set_named_sample_file(%p, \"%s\", %p, %d bytes, block %d) -> %d  [%.2fs wav]", s, type ? type : "", image,
            size, block, r, WaveSeconds(image, size));
    return r;
}
void __stdcall hAIL_set_sample_loop_count(void* s, int n) {
    if (g_audioLog && Budget("ailloop", 400)) Log("AIL set_sample_loop_count(%p, %d)%s", s, n, n == 0 ? " (forever)" : "");
    oAIL_set_sample_loop_count(s, n);
}
void __stdcall hAIL_end_sample(void* s) {
    if (g_audioLog && Budget("ailend", 400)) Log("AIL end_sample(%p)", s);
    oAIL_end_sample(s);
}
std::map<void*, unsigned> g_lastStatus;
unsigned __stdcall hAIL_sample_status(void* s) {
    unsigned st = oAIL_sample_status(s);
    if (g_audioLog) {
        ++g_statusPolls[s];
        auto it = g_lastStatus.find(s);
        if ((it == g_lastStatus.end() || it->second != st) && Budget("ailstatus", 300)) {
            // 1 = free, 2 = done, 4 = playing, 8 = stopped (Miles SMP_* values)
            Log("AIL sample_status(%p) = %u after %u polls", s, st, g_statusPolls[s]);
            g_statusPolls[s] = 0;
        }
        g_lastStatus[s] = st;
    }
    return st;
}
using AIL_set_preference_t = int(__stdcall*)(unsigned, int);
AIL_set_preference_t oAIL_set_preference;
int __stdcall hAIL_set_preference(unsigned number, int value) {
    int r = oAIL_set_preference(number, value);
    if (g_audioLog) Log("AIL set_preference(%u, %d) (was %d)", number, value, r);
    return r;
}
void __stdcall hAIL_release_sample_handle(void* s) {
    if (g_audioLog && Budget("ailrel", 200)) Log("AIL release_sample_handle(%p)", s);
    oAIL_release_sample_handle(s);
}
HANDLE WINAPI hCreateFileA(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = oCreateFileA(name, access, share, sa, disp, flags, tmpl);
    if (g_audioLog && name && Budget("imuopen", 100))
        Log("open %s -> %s", name, h == INVALID_HANDLE_VALUE ? "FAILED" : "ok");
    return h;
}

using fopen_t = FILE*(__cdecl*)(const char*, const char*);
using open_t = int(__cdecl*)(const char*, int, ...);
fopen_t oFopen;
open_t oOpen;
FILE* __cdecl hFopen(const char* name, const char* mode) {
    FILE* f = oFopen(name, mode);
    if (g_audioLog && name && Budget("fopen", 200)) Log("fopen(%s, %s) -> %s", name, mode, f ? "ok" : "FAILED");
    return f;
}
int __cdecl hOpen(const char* name, int flags, int pmode) {
    int fd = oOpen(name, flags, pmode);
    if (g_audioLog && name && Budget("open", 200)) Log("_open(%s, 0x%x) -> %d", name, flags, fd);
    return fd;
}

// iMUSE (the game's music engine) gets Miles' DirectSound object through
// AIL_get_DirectSound_info and streams music into its own looping DirectSound buffer.
using AIL_get_DirectSound_info_t = void(__stdcall*)(void*, void**, void**);
AIL_get_DirectSound_info_t oAIL_get_DirectSound_info;
using DSCreateBuffer_t = HRESULT(WINAPI*)(IDirectSound*, LPCDSBUFFERDESC, LPDIRECTSOUNDBUFFER*, LPUNKNOWN);
using DSBPlay_t = HRESULT(WINAPI*)(IDirectSoundBuffer*, DWORD, DWORD, DWORD);
using DSBStop_t = HRESULT(WINAPI*)(IDirectSoundBuffer*);
using DSBLock_t = HRESULT(WINAPI*)(IDirectSoundBuffer*, DWORD, DWORD, LPVOID*, LPDWORD, LPVOID*, LPDWORD, DWORD);
using DSBGetPos_t = HRESULT(WINAPI*)(IDirectSoundBuffer*, LPDWORD, LPDWORD);
using DSBSetPos_t = HRESULT(WINAPI*)(IDirectSoundBuffer*, DWORD);
DSCreateBuffer_t oDSCreateBuffer;
DSBPlay_t oDSBPlay;
DSBStop_t oDSBStop;
DSBLock_t oDSBLock;
DSBGetPos_t oDSBGetPos;
DSBSetPos_t oDSBSetPos;

struct DsBufStats {
    DWORD size = 0, bytesPerSec = 0;
    bool looping = false;
    bool music = false;   // the game's own (iMUSE) music buffer
    LONGLONG locked = 0;  // bytes locked (written) since last report
    DWORD locks = 0, posCalls = 0;
    DWORD lastLockTick = 0;
    DWORD stalls = 0;     // refill gaps longer than the buffer holds
    DWORD feederThread = 0;
};
std::map<IDirectSoundBuffer*, DsBufStats> g_dsBufs;
CRITICAL_SECTION g_dsLock;

HRESULT WINAPI hDSBPlay(IDirectSoundBuffer* b, DWORD r1, DWORD prio, DWORD flags) {
    EnterCriticalSection(&g_dsLock);
    auto it = g_dsBufs.find(b);
    bool ours = it != g_dsBufs.end();
    if (ours) it->second.looping = (flags & DSBPLAY_LOOPING) != 0;
    LeaveCriticalSection(&g_dsLock);
    if (ours && Budget("dsplay", 100)) Log("DSBuffer %p Play(flags 0x%lx%s)", b, flags, (flags & DSBPLAY_LOOPING) ? " LOOPING" : "");
    return oDSBPlay(b, r1, prio, flags);
}
HRESULT WINAPI hDSBStop(IDirectSoundBuffer* b) {
    if (g_dsBufs.count(b) && Budget("dsstop", 100)) Log("DSBuffer %p Stop", b);
    return oDSBStop(b);
}
HRESULT WINAPI hDSBLock(IDirectSoundBuffer* b, DWORD off, DWORD bytes, LPVOID* p1, LPDWORD n1, LPVOID* p2, LPDWORD n2, DWORD flags) {
    HRESULT hr = oDSBLock(b, off, bytes, p1, n1, p2, n2, flags);
    EnterCriticalSection(&g_dsLock);
    auto it = g_dsBufs.find(b);
    if (it != g_dsBufs.end() && SUCCEEDED(hr)) {
        DsBufStats& st = it->second;
        st.locked += (n1 ? *n1 : 0) + (n2 ? *n2 : 0);
        ++st.locks;
        DWORD now = GetTickCount();
        if (st.music) {
            // The music buffer only holds ~0.46 s. If the game's music thread is held up for
            // longer, DirectSound loops stale audio: the "music repeats" bug. Make that thread
            // high priority so a busy main loop on the single pinned core can't starve it.
            if (!st.feederThread) {
                st.feederThread = GetCurrentThreadId();
                char sw[4];
                if (GetEnvironmentVariableA("FCFIX_NO_MUSIC_PRIORITY", sw, sizeof(sw)) && sw[0] == '1') {
                    Log("Music: feeder thread %lu left at its own priority (test switch)", st.feederThread);
                } else {
                    BOOL ok = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
                    Log("Music: feeder thread %lu raised to high priority (ok=%d)", st.feederThread, ok);
                }
            }
            DWORD holdsMs = st.bytesPerSec ? (DWORD)((ULONGLONG)st.size * 1000 / st.bytesPerSec) : 0;
            if (st.lastLockTick && !g_paused && holdsMs && now - st.lastLockTick > holdsMs) {
                ++st.stalls;
                if (Budget("musicstall", 50))
                    Log("Music: feed stalled for %lu ms (buffer holds %lu ms) - audible repeat", now - st.lastLockTick, holdsMs);
            }
        }
        st.lastLockTick = now;
    }
    LeaveCriticalSection(&g_dsLock);
    return hr;
}
HRESULT WINAPI hDSBGetPos(IDirectSoundBuffer* b, LPDWORD play, LPDWORD write) {
    HRESULT hr = oDSBGetPos(b, play, write);
    EnterCriticalSection(&g_dsLock);
    auto it = g_dsBufs.find(b);
    if (it != g_dsBufs.end()) ++it->second.posCalls;
    LeaveCriticalSection(&g_dsLock);
    return hr;
}
HRESULT WINAPI hDSBSetPos(IDirectSoundBuffer* b, DWORD pos) {
    if (g_dsBufs.count(b) && Budget("dssetpos", 100)) Log("DSBuffer %p SetCurrentPosition(%lu)", b, pos);
    return oDSBSetPos(b, pos);
}

IDirectSound* g_gameDS;  // the DirectSound object the game created itself (for iMUSE music)

HRESULT WINAPI hDSCreateBuffer(IDirectSound* ds, LPCDSBUFFERDESC desc, LPDIRECTSOUNDBUFFER* out, LPUNKNOWN outer) {
    HRESULT hr = oDSCreateBuffer(ds, desc, out, outer);
    bool music = ds == g_gameDS;
    if (SUCCEEDED(hr) && out && *out && desc && !(desc->dwFlags & DSBCAPS_PRIMARYBUFFER) && (music || g_audioLog)) {
        DsBufStats st;
        st.size = desc->dwBufferBytes;
        st.bytesPerSec = desc->lpwfxFormat ? desc->lpwfxFormat->nAvgBytesPerSec : 0;
        st.music = music;
        EnterCriticalSection(&g_dsLock);
        g_dsBufs[*out] = st;
        LeaveCriticalSection(&g_dsLock);
        if (music && g_headless) (*out)->SetVolume(DSBVOLUME_MIN);  // headless runs are silent
        Log("%s DirectSound buffer %p: %lu bytes = %.2fs (%lu Hz, %u ch, %u bit), flags 0x%lx", music ? "Music" : "Miles", *out, st.size,
            st.bytesPerSec ? (double)st.size / st.bytesPerSec : 0.0, desc->lpwfxFormat ? desc->lpwfxFormat->nSamplesPerSec : 0,
            desc->lpwfxFormat ? desc->lpwfxFormat->nChannels : 0, desc->lpwfxFormat ? desc->lpwfxFormat->wBitsPerSample : 0,
            desc->dwFlags);
        HookVtable(*out, 11, hDSBLock, oDSBLock);
        HookVtable(*out, 4, hDSBGetPos, oDSBGetPos);
        HookVtable(*out, 12, hDSBPlay, oDSBPlay);
        HookVtable(*out, 13, hDSBSetPos, oDSBSetPos);
        HookVtable(*out, 18, hDSBStop, oDSBStop);
    }
    return hr;
}

void __stdcall hAIL_get_DirectSound_info(void* sample, void** ds, void** dsb) {
    oAIL_get_DirectSound_info(sample, ds, dsb);
    Log("AIL get_DirectSound_info(%p) -> DirectSound %p, buffer %p", sample, ds ? *ds : nullptr, dsb ? *dsb : nullptr);
    if (ds && *ds) HookVtable(static_cast<IDirectSound*>(*ds), 3, hDSCreateBuffer, oDSCreateBuffer);
}

// Every 3 s: how much music iMUSE wrote vs how much the buffer played.
void ReportMusicStreams() {
    EnterCriticalSection(&g_dsLock);
    for (auto& [b, st] : g_dsBufs) {
        if (!st.bytesPerSec) continue;
        Log("music buffer %p: wrote %.2fs of audio in 3s (%lu locks, %lu position checks)%s", b,
            (double)st.locked / st.bytesPerSec, st.locks, st.posCalls, st.looping ? ", looping" : "");
        st.locked = 0;
        st.locks = st.posCalls = 0;
    }
    LeaveCriticalSection(&g_dsLock);
}

using CoCreateInstance_t = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
CoCreateInstance_t oCoCreateInstance;
HRESULT WINAPI hCoCreateInstance(REFCLSID cls, LPUNKNOWN outer, DWORD ctx, REFIID iid, LPVOID* out) {
    HRESULT hr = oCoCreateInstance(cls, outer, ctx, iid, out);
    wchar_t c[64] = L"", i[64] = L"";
    StringFromGUID2(cls, c, 64);
    StringFromGUID2(iid, i, 64);
    if (g_audioLog) Log("CoCreateInstance(%s, iid %s) -> 0x%08lx %p", Narrow(c).c_str(), Narrow(i).c_str(), hr, out ? *out : nullptr);
    if (SUCCEEDED(hr) && out && *out && cls == CLSID_DirectSound) {
        g_gameDS = static_cast<IDirectSound*>(*out);
        Log("Music: the game created its own DirectSound object %p (iMUSE)", *out);
        HookVtable(g_gameDS, 3, hDSCreateBuffer, oDSCreateBuffer);
    }
    return hr;
}

// Pause support: stop the looping music buffers (they would otherwise repeat their last
// half second) and restart them on resume.
std::vector<IDirectSoundBuffer*> g_pausedMusic;
void PauseMusic(bool pause) {
    EnterCriticalSection(&g_dsLock);
    if (pause) {
        for (auto& [b, st] : g_dsBufs) {
            DWORD status = 0;
            if (st.music && SUCCEEDED(b->GetStatus(&status)) && (status & DSBSTATUS_PLAYING)) {
                oDSBStop ? oDSBStop(b) : b->Stop();
                g_pausedMusic.push_back(b);
            }
        }
    } else {
        for (auto* b : g_pausedMusic) oDSBPlay ? oDSBPlay(b, 0, 0, DSBPLAY_LOOPING) : b->Play(0, 0, DSBPLAY_LOOPING);
        g_pausedMusic.clear();
        for (auto& [b, st] : g_dsBufs) st.lastLockTick = 0;  // the pause isn't a feed stall
    }
    LeaveCriticalSection(&g_dsLock);
}

// Music monitoring and the feeder-priority fix are always on.
void HookMusic() {
    InitializeCriticalSection(&g_dsLock);
    oCoCreateInstance = reinterpret_cast<CoCreateInstance_t>(HookImport("ole32.dll", "CoCreateInstance", reinterpret_cast<void*>(hCoCreateInstance)));
    Log("music hooks: CoCreateInstance %d", oCoCreateInstance != nullptr);
}

void HookAudioDiagnostics() {
    oAIL_get_DirectSound_info = reinterpret_cast<AIL_get_DirectSound_info_t>(
        HookImport("mss32.dll", "_AIL_get_DirectSound_info@12", reinterpret_cast<void*>(hAIL_get_DirectSound_info)));
    oAIL_set_sample_file = reinterpret_cast<AIL_set_sample_file_t>(HookImport("mss32.dll", "_AIL_set_sample_file@12", reinterpret_cast<void*>(hAIL_set_sample_file)));
    oAIL_set_named_sample_file = reinterpret_cast<AIL_set_named_sample_file_t>(HookImport("mss32.dll", "_AIL_set_named_sample_file@20", reinterpret_cast<void*>(hAIL_set_named_sample_file)));
    oAIL_set_sample_loop_count = reinterpret_cast<AIL_set_sample_loop_count_t>(HookImport("mss32.dll", "_AIL_set_sample_loop_count@8", reinterpret_cast<void*>(hAIL_set_sample_loop_count)));
    oAIL_end_sample = reinterpret_cast<AIL_end_sample_t>(HookImport("mss32.dll", "_AIL_end_sample@4", reinterpret_cast<void*>(hAIL_end_sample)));
    oAIL_sample_status = reinterpret_cast<AIL_sample_status_t>(HookImport("mss32.dll", "_AIL_sample_status@4", reinterpret_cast<void*>(hAIL_sample_status)));
    oAIL_release_sample_handle = reinterpret_cast<AIL_release_sample_handle_t>(HookImport("mss32.dll", "_AIL_release_sample_handle@4", reinterpret_cast<void*>(hAIL_release_sample_handle)));
    oCreateFileA = reinterpret_cast<CreateFileA_t>(HookImport("KERNEL32.dll", "CreateFileA", reinterpret_cast<void*>(hCreateFileA)));
    oAIL_set_preference = reinterpret_cast<AIL_set_preference_t>(HookImport("mss32.dll", "_AIL_set_preference@8", reinterpret_cast<void*>(hAIL_set_preference)));
    oFopen = reinterpret_cast<fopen_t>(HookImport("MSVCRT.dll", "fopen", reinterpret_cast<void*>(hFopen)));
    oOpen = reinterpret_cast<open_t>(HookImport("MSVCRT.dll", "_open", reinterpret_cast<void*>(hOpen)));
    Log("crt file hooks: fopen %d _open %d", oFopen != nullptr, oOpen != nullptr);
    Log("audio diagnostics hooks: file %d named %d loop %d end %d status %d release %d createfile %d",
        oAIL_set_sample_file != nullptr, oAIL_set_named_sample_file != nullptr, oAIL_set_sample_loop_count != nullptr,
        oAIL_end_sample != nullptr, oAIL_sample_status != nullptr, oAIL_release_sample_handle != nullptr, oCreateFileA != nullptr);
}

void HookAudio() {
    HookMusic();
    if (g_audioLog) HookAudioDiagnostics();
    oAIL_set_sample_volume = reinterpret_cast<AIL_set_sample_volume_t>(
        HookImport("mss32.dll", "_AIL_set_sample_volume@8", reinterpret_cast<void*>(hAIL_set_sample_volume)));
    oAIL_start_sample = reinterpret_cast<AIL_start_sample_t>(
        HookImport("mss32.dll", "_AIL_start_sample@4", reinterpret_cast<void*>(hAIL_start_sample)));
    oMciSendStringA = reinterpret_cast<mciSendStringA_t>(HookImport("WINMM.dll", "mciSendStringA", reinterpret_cast<void*>(hMciSendStringA)));
    oPlaySoundA = reinterpret_cast<PlaySoundA_t>(HookImport("WINMM.dll", "PlaySoundA", reinterpret_cast<void*>(hPlaySoundA)));
    Log("audio hooks: volume=%d start=%d mci=%d playsound=%d", oAIL_set_sample_volume != nullptr,
        oAIL_start_sample != nullptr, oMciSendStringA != nullptr, oPlaySoundA != nullptr);
}

// ---------------------------------------------------------------------------------------
// Performance
//
// * Game threads on one core: the original setup pinned the WHOLE process to one core,
//   so dgVoodoo, the graphics driver and Windows audio fought the game for it. Now the
//   launcher gives the process all cores and fcfix keeps only the game's own threads (main
//   thread, threads it creates, its multimedia-timer callbacks) on the old core mask.
// * Low latency: dgVoodoo loads Direct3D 11 / DXGI itself. fcfix wraps those so the device
//   queues at most one frame and the swap chain uses the flip model (no extra compositor
//   copy; direct "independent flip" in borderless full screen). With VSync off, tearing is
//   allowed so the frame rate isn't capped at the monitor's refresh.

DWORD_PTR g_gameCoreMask = 0;  // FCFIX_GAME_CORES (0 = leave threads alone)
bool g_lowLatency = true;      // [Performance] LowLatency
bool g_vsync = true;           // [Performance] VSync

void PinGameThread(const char* what) {
    static thread_local bool pinned = false;
    if (!g_gameCoreMask || pinned) return;
    pinned = true;
    DWORD_PTR prev = SetThreadAffinityMask(GetCurrentThread(), g_gameCoreMask);
    Log("Performance: %s thread %lu kept on the game core mask 0x%lx (was 0x%lx)", what, GetCurrentThreadId(),
        (DWORD)g_gameCoreMask, (DWORD)prev);
}

using CreateThread_t = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, SIZE_T, LPTHREAD_START_ROUTINE, LPVOID, DWORD, LPDWORD);
CreateThread_t oCreateThread;
HANDLE WINAPI hCreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T stack, LPTHREAD_START_ROUTINE start, LPVOID param, DWORD flags, LPDWORD id) {
    HANDLE h = oCreateThread(sa, stack, start, param, flags | CREATE_SUSPENDED, id);
    if (h) {
        if (g_gameCoreMask) SetThreadAffinityMask(h, g_gameCoreMask);
        if (!(flags & CREATE_SUSPENDED)) ResumeThread(h);
        if (Budget("mkthread", 20)) Log("Performance: game created thread %lu (start %p)%s", GetThreadId(h), start, g_gameCoreMask ? ", kept on game cores" : "");
    }
    return h;
}

// ---- Direct3D 11 / DXGI (through dgVoodoo's own GetProcAddress) ----
using D3D11CreateDevice_t = HRESULT(WINAPI*)(void*, int, HMODULE, UINT, const void*, UINT, UINT, void**, void*, void**);
using D3D11CreateDeviceAndSwapChain_t = HRESULT(WINAPI*)(void*, int, HMODULE, UINT, const void*, UINT, UINT,
                                                         DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**, void**, void*, void**);
using CreateDXGIFactory_t = HRESULT(WINAPI*)(REFIID, void**);
using CreateDXGIFactory1_t = CreateDXGIFactory_t;
using CreateDXGIFactory2_t = HRESULT(WINAPI*)(UINT, REFIID, void**);
using CreateSwapChain_t = HRESULT(WINAPI*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using Present_t = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffers_t = HRESULT(WINAPI*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using GetProcAddress_t = FARPROC(WINAPI*)(HMODULE, LPCSTR);

D3D11CreateDevice_t oD3D11CreateDevice;
D3D11CreateDeviceAndSwapChain_t oD3D11CreateDeviceAndSwapChain;
CreateDXGIFactory_t oCreateDXGIFactory, oCreateDXGIFactory1;
CreateDXGIFactory2_t oCreateDXGIFactory2;
CreateSwapChain_t oCreateSwapChain;
using CreateSwapChainForHwnd_t = HRESULT(WINAPI*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                  const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
CreateSwapChainForHwnd_t oCreateSwapChainForHwnd;
Present_t oPresent;
ResizeBuffers_t oResizeBuffers;
GetProcAddress_t oDgGetProcAddress;

bool g_flipModel = false;  // our swap chain upgrade is active
bool g_tearing = false;    // ...with tearing allowed (VSync off)

void HookFactory(void* factory);

void LimitFrameQueue(IUnknown* device) {
    IDXGIDevice1* d = nullptr;
    if (device && SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&d)))) {
        HRESULT hr = d->SetMaximumFrameLatency(1);
        if (Budget("framelat", 3)) Log("Performance: Direct3D 11 device limited to 1 queued frame (hr=0x%08lx)", hr);
        // dgVoodoo may get its factory from the device rather than CreateDXGIFactory*.
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(d->GetAdapter(&adapter))) {
            IDXGIFactory* f = nullptr;
            if (SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&f)))) {
                HookFactory(f);
                f->Release();
            }
            adapter->Release();
        }
        d->Release();
    }
}

// "pshot" test step: save the frame dgVoodoo hands to Windows (its swap chain's back
// buffer, before Present), to see how the picture sits in the output.

void SavePresentedFrame(IDXGISwapChain* sc, DWORD tag) {
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex)))) {
        Log("present shot: no buffer");
        return;
    }
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    ID3D11Device* dev = nullptr;
    tex->GetDevice(&dev);
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    D3D11_MAPPED_SUBRESOURCE m;
    bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM;
    if (d.SampleDesc.Count == 1 && (bgra || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM) &&
        SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &staging))) {
        ctx->CopyResource(staging, tex);
        if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
            DWORD rowBytes = (d.Width * 3 + 3) & ~3u;
            std::vector<BYTE> px(rowBytes * d.Height);
            for (UINT y = 0; y < d.Height; ++y) {
                const BYTE* s = static_cast<const BYTE*>(m.pData) + y * m.RowPitch;
                BYTE* o = &px[(d.Height - 1 - y) * rowBytes];
                for (UINT x = 0; x < d.Width; ++x) {
                    o[x * 3 + 0] = s[x * 4 + (bgra ? 0 : 2)];
                    o[x * 3 + 1] = s[x * 4 + 1];
                    o[x * 3 + 2] = s[x * 4 + (bgra ? 2 : 0)];
                }
            }
            ctx->Unmap(staging, 0);
            wchar_t path[MAX_PATH];
            swprintf(path, MAX_PATH, L"%sfcfix_shot_present_%lu.bmp", g_dir, tag);
            WriteBmp24(path, d.Width, d.Height, px);
            RECT c = {};
            GetClientRect(g_gameWnd, &c);
            Log("present shot %lu: %ux%u buffer, window client %ldx%ld", tag, d.Width, d.Height, c.right, c.bottom);
        }
    } else {
        Log("present shot: unsupported buffer (format %d, %u samples)", d.Format, d.SampleDesc.Count);
    }
    if (staging) staging->Release();
    ctx->Release();
    dev->Release();
    tex->Release();
}

HRESULT WINAPI hPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (g_presentShot && !(flags & DXGI_PRESENT_TEST)) {
        DXGI_SWAP_CHAIN_DESC d;
        if (SUCCEEDED(sc->GetDesc(&d)) && d.BufferDesc.Width > 1) SavePresentedFrame(sc, (DWORD)InterlockedExchange(&g_presentShot, 0));
    }
    if (g_flipModel && !(flags & DXGI_PRESENT_TEST)) {
        if (g_vsync) {
            sync = 1;
        } else {
            sync = 0;
            if (g_tearing) flags |= DXGI_PRESENT_ALLOW_TEARING;
        }
    }
    HRESULT hr = oPresent(sc, sync, flags);
    if (FAILED(hr) && Budget("presentfail", 5)) Log("Present(%u, 0x%x) failed 0x%08lx", sync, flags, hr);
    return hr;
}

HRESULT WINAPI hResizeBuffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT fmt, UINT flags) {
    if (g_flipModel) {
        if (count == 1) count = 0;  // keep our buffer count (flip model needs 2+)
        if (g_tearing) flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
    HRESULT hr = oResizeBuffers(sc, count, w, h, fmt, flags);
    if (Budget("resize", 10)) Log("ResizeBuffers(%u, %ux%u) -> 0x%08lx", count, w, h, hr);
    return hr;
}

bool FlipModelFormat(DXGI_FORMAT f) {
    return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R16G16B16A16_FLOAT ||
           f == DXGI_FORMAT_R10G10B10A2_UNORM;
}

using SetFullscreenState_t = HRESULT(WINAPI*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using ResizeTarget_t = HRESULT(WINAPI*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
SetFullscreenState_t oSetFullscreenState;
ResizeTarget_t oResizeTarget;
HRESULT WINAPI hSetFullscreenState(IDXGISwapChain* sc, BOOL fs, IDXGIOutput* o) {
    HRESULT hr = oSetFullscreenState(sc, fs, o);
    if (Budget("setfs", 20)) Log("SwapChain::SetFullscreenState(%d) -> 0x%08lx", fs, hr);
    return hr;
}
HRESULT WINAPI hResizeTarget(IDXGISwapChain* sc, const DXGI_MODE_DESC* m) {
    HRESULT hr = oResizeTarget(sc, m);
    if (Budget("resizetarget", 20)) Log("SwapChain::ResizeTarget(%ux%u) -> 0x%08lx", m ? m->Width : 0, m ? m->Height : 0, hr);
    return hr;
}

void HookSwapChain(IDXGISwapChain* sc) {
    HookVtable(sc, 8, hPresent, oPresent);
    HookVtable(sc, 10, hSetFullscreenState, oSetFullscreenState);
    HookVtable(sc, 13, hResizeBuffers, oResizeBuffers);
    HookVtable(sc, 14, hResizeTarget, oResizeTarget);
}

HRESULT WINAPI hCreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    if (!desc) return oCreateSwapChain(f, dev, desc, out);
    Log("dgVoodoo swap chain: %ux%u format %d, %u buffer(s), swap effect %d, %u sample(s), windowed %d, flags 0x%x",
        desc->BufferDesc.Width, desc->BufferDesc.Height, desc->BufferDesc.Format, desc->BufferCount, desc->SwapEffect,
        desc->SampleDesc.Count, desc->Windowed, desc->Flags);
    // We handle Alt+Enter ourselves; DXGI's own handler would try exclusive full screen.
    if (desc->OutputWindow) f->MakeWindowAssociation(desc->OutputWindow, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    if (g_lowLatency && desc->Windowed && desc->SampleDesc.Count == 1 && FlipModelFormat(desc->BufferDesc.Format)) {
        DXGI_SWAP_CHAIN_DESC d = *desc;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (d.BufferCount < 2) d.BufferCount = 2;
        bool tearing = false;
        if (!g_vsync) {
            IDXGIFactory5* f5 = nullptr;
            if (SUCCEEDED(f->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&f5)))) {
                BOOL allow = FALSE;
                tearing = SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))) && allow;
                f5->Release();
            }
            if (tearing) d.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
        // A flip-model swap chain made through this old call doesn't stretch its buffers to
        // the window (dgVoodoo's 1280x960 picture sat in a corner of a full-screen window),
        // so create it through CreateSwapChainForHwnd with stretch scaling when we can.
        HRESULT hr = E_FAIL;
        IDXGIFactory2* f2 = nullptr;
        if (oCreateSwapChainForHwnd && SUCCEEDED(f->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2)))) {
            DXGI_SWAP_CHAIN_DESC1 d1 = {};
            d1.Width = d.BufferDesc.Width;
            d1.Height = d.BufferDesc.Height;
            d1.Format = d.BufferDesc.Format;
            d1.SampleDesc = d.SampleDesc;
            d1.BufferUsage = d.BufferUsage;
            d1.BufferCount = d.BufferCount;
            d1.Scaling = DXGI_SCALING_STRETCH;
            d1.SwapEffect = d.SwapEffect;
            d1.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
            d1.Flags = d.Flags;
            DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs = {};
            fs.RefreshRate = d.BufferDesc.RefreshRate;
            fs.ScanlineOrdering = d.BufferDesc.ScanlineOrdering;
            fs.Scaling = d.BufferDesc.Scaling;
            fs.Windowed = TRUE;
            IDXGISwapChain1* sc1 = nullptr;
            hr = oCreateSwapChainForHwnd(f2, dev, d.OutputWindow, &d1, &fs, nullptr, &sc1);
            f2->Release();
            if (SUCCEEDED(hr) && out) *out = sc1;
            else if (sc1) sc1->Release();
            if (FAILED(hr)) Log("Performance: stretched flip-model swap chain refused (0x%08lx), trying without", hr);
        }
        if (FAILED(hr)) hr = oCreateSwapChain(f, dev, &d, out);
        if (SUCCEEDED(hr) && out && *out) {
            g_flipModel = true;
            g_tearing = tearing;
            HookSwapChain(*out);
            Log("Performance: flip-model swap chain (%u buffers), vsync %s%s", d.BufferCount, g_vsync ? "on" : "off",
                tearing ? ", tearing allowed" : "");
            return hr;
        }
        Log("Performance: flip-model swap chain refused (0x%08lx); using dgVoodoo's own", hr);
    } else if (g_lowLatency) {
        Log("Performance: swap chain left as is (not windowed, multisampled or unsupported format)");
    }
    HRESULT hr = oCreateSwapChain(f, dev, desc, out);
    if (SUCCEEDED(hr) && out && *out) HookSwapChain(*out);  // diagnostics and present shots
    return hr;
}

// IDXGIFactory2::CreateSwapChainForHwnd (newer dgVoodoo builds use this).

HRESULT WINAPI hCreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND wnd, const DXGI_SWAP_CHAIN_DESC1* desc,
                                       const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* out, IDXGISwapChain1** sc) {
    if (!desc) return oCreateSwapChainForHwnd(f, dev, wnd, desc, fs, out, sc);
    Log("dgVoodoo swap chain (ForHwnd): %ux%u format %d, %u buffer(s), swap effect %d, %u sample(s), flags 0x%x, %s",
        desc->Width, desc->Height, desc->Format, desc->BufferCount, desc->SwapEffect, desc->SampleDesc.Count, desc->Flags,
        fs && !fs->Windowed ? "full screen" : "windowed");
    if (wnd) f->MakeWindowAssociation(wnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    bool windowed = !fs || fs->Windowed;
    if (g_lowLatency && windowed && desc->SampleDesc.Count == 1 && FlipModelFormat(desc->Format)) {
        DXGI_SWAP_CHAIN_DESC1 d = *desc;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        if (d.BufferCount < 2) d.BufferCount = 2;
        d.Scaling = DXGI_SCALING_STRETCH;
        bool tearing = false;
        if (!g_vsync) {
            IDXGIFactory5* f5 = nullptr;
            if (SUCCEEDED(f->QueryInterface(__uuidof(IDXGIFactory5), reinterpret_cast<void**>(&f5)))) {
                BOOL allow = FALSE;
                tearing = SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))) && allow;
                f5->Release();
            }
            if (tearing) d.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }
        HRESULT hr = oCreateSwapChainForHwnd(f, dev, wnd, &d, fs, out, sc);
        if (SUCCEEDED(hr) && sc && *sc) {
            g_flipModel = true;
            g_tearing = tearing;
            HookSwapChain(*sc);
            Log("Performance: flip-model swap chain (%u buffers), vsync %s%s", d.BufferCount, g_vsync ? "on" : "off",
                tearing ? ", tearing allowed" : "");
            return hr;
        }
        Log("Performance: flip-model swap chain refused (0x%08lx); using dgVoodoo's own", hr);
    }
    return oCreateSwapChainForHwnd(f, dev, wnd, desc, fs, out, sc);
}

void HookFactory(void* factory) {
    if (!factory) return;
    HookVtable(static_cast<IDXGIFactory*>(factory), 10, hCreateSwapChain, oCreateSwapChain);
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(static_cast<IUnknown*>(factory)->QueryInterface(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&f2)))) {
        HookVtable(f2, 15, hCreateSwapChainForHwnd, oCreateSwapChainForHwnd);
        f2->Release();
    }
}

HRESULT WINAPI hCreateDXGIFactory(REFIID riid, void** out) {
    HRESULT hr = oCreateDXGIFactory(riid, out);
    if (SUCCEEDED(hr) && out) HookFactory(*out);
    return hr;
}
HRESULT WINAPI hCreateDXGIFactory1(REFIID riid, void** out) {
    HRESULT hr = oCreateDXGIFactory1(riid, out);
    if (SUCCEEDED(hr) && out) HookFactory(*out);
    return hr;
}
HRESULT WINAPI hCreateDXGIFactory2(UINT flags, REFIID riid, void** out) {
    HRESULT hr = oCreateDXGIFactory2(flags, riid, out);
    if (SUCCEEDED(hr) && out) HookFactory(*out);
    return hr;
}
HRESULT WINAPI hD3D11CreateDevice(void* a, int t, HMODULE sw, UINT fl, const void* lv, UINT n, UINT sdk, void** dev, void* got, void** ctx) {
    HRESULT hr = oD3D11CreateDevice(a, t, sw, fl, lv, n, sdk, dev, got, ctx);
    if (SUCCEEDED(hr) && g_lowLatency && dev && *dev) LimitFrameQueue(static_cast<IUnknown*>(*dev));
    return hr;
}
HRESULT WINAPI hD3D11CreateDeviceAndSwapChain(void* a, int t, HMODULE sw, UINT fl, const void* lv, UINT n, UINT sdk,
                                              DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** sc, void** dev, void* got, void** ctx) {
    HRESULT hr = oD3D11CreateDeviceAndSwapChain(a, t, sw, fl, lv, n, sdk, desc, sc, dev, got, ctx);
    if (SUCCEEDED(hr) && g_lowLatency && dev && *dev) LimitFrameQueue(static_cast<IUnknown*>(*dev));
    if (SUCCEEDED(hr) && sc && *sc && Budget("devsc", 2)) Log("dgVoodoo created a swap chain together with its device (left as is)");
    return hr;
}

// Hotpatch an exported function of a Windows system DLL. 32-bit system DLLs are built for
// this: each function starts with a 2-byte `mov edi,edi` and has 5 padding bytes before it.
// We write `jmp hook` into the padding and a short jump back onto it over the mov; the
// original stays callable at function+2. Returns that address, or nullptr if the bytes
// aren't the expected ones (then nothing is changed).
void* Hotpatch(const char* dll, const char* func, void* hook) {
    HMODULE m = LoadLibraryA(dll);  // system DLL; kept loaded (dgVoodoo loads it anyway)
    auto* f = m ? reinterpret_cast<BYTE*>(GetProcAddress(m, func)) : nullptr;
    if (!f) return nullptr;
    bool padding = true;
    for (int i = 1; i <= 5; ++i) padding &= f[-i] == 0xCC || f[-i] == 0x90;
    if (f[0] != 0x8B || f[1] != 0xFF || !padding) {
        Log("Performance: %s!%s is not hotpatchable (%02x %02x); left alone", dll, func, f[0], f[1]);
        return nullptr;
    }
    DWORD old;
    VirtualProtect(f - 5, 7, PAGE_EXECUTE_READWRITE, &old);
    f[-5] = 0xE9;
    *reinterpret_cast<DWORD*>(f - 4) = (DWORD)hook - (DWORD)f;  // jmp rel32 from f-5: target - (f-5+5)
    *reinterpret_cast<WORD*>(f) = 0xF9EB;                       // jmp short -7 (back to f-5)
    VirtualProtect(f - 5, 7, old, &old);
    FlushInstructionCache(GetCurrentProcess(), f - 5, 7);
    return f + 2;
}

void HookDgVoodoo(HMODULE) {
    static bool done = false;
    if (done || !g_lowLatency) return;
    done = true;
#define FCFIX_PATCH(dll, fn)                                                                  \
    o##fn = reinterpret_cast<fn##_t>(Hotpatch(dll, #fn, reinterpret_cast<void*>(h##fn)));
    FCFIX_PATCH("d3d11.dll", D3D11CreateDevice)
    FCFIX_PATCH("d3d11.dll", D3D11CreateDeviceAndSwapChain)
    FCFIX_PATCH("dxgi.dll", CreateDXGIFactory)
    FCFIX_PATCH("dxgi.dll", CreateDXGIFactory1)
    FCFIX_PATCH("dxgi.dll", CreateDXGIFactory2)
#undef FCFIX_PATCH
    Log("Performance: hotpatched D3D11CreateDevice %d, ...AndSwapChain %d, CreateDXGIFactory %d/%d/%d",
        oD3D11CreateDevice != nullptr, oD3D11CreateDeviceAndSwapChain != nullptr, oCreateDXGIFactory != nullptr,
        oCreateDXGIFactory1 != nullptr, oCreateDXGIFactory2 != nullptr);
}

void HookPerformance() {
    oCreateThread = reinterpret_cast<CreateThread_t>(HookImport("KERNEL32.dll", "CreateThread", reinterpret_cast<void*>(hCreateThread)));
    Log("Performance: game cores 0x%lx, low latency %d, vsync %d, CreateThread hook %d", (DWORD)g_gameCoreMask,
        g_lowLatency, g_vsync, oCreateThread != nullptr);
}

// ---------------------------------------------------------------------------------------
// GetProcAddress: the game loads ddraw.dll itself and looks up DirectDrawCreateEx.

using GetProcAddress_t = FARPROC(WINAPI*)(HMODULE, LPCSTR);
GetProcAddress_t oGetProcAddress;

FARPROC WINAPI hGetProcAddress(HMODULE mod, LPCSTR name) {
    PinGameThread("main");  // the game's first calls come from its main thread
    FARPROC p = oGetProcAddress(mod, name);
    if (g_audioLog && Budget("gpa", 300)) {
        char path[MAX_PATH] = "";
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* base = strrchr(path, '\\');
        if (HIWORD((DWORD_PTR)name)) Log("GetProcAddress(%s, %s) -> %p", base ? base + 1 : path, name, p);
        else Log("GetProcAddress(%s, #%u) -> %p", base ? base + 1 : path, (unsigned)(DWORD_PTR)name, p);
    }
    if (!p || !HIWORD((DWORD_PTR)name)) return p;
    if (strcmp(name, "DirectDrawCreateEx") == 0) {
        char path[MAX_PATH];
        GetModuleFileNameA(mod, path, MAX_PATH);
        Log("GetProcAddress(DirectDrawCreateEx) from %s", path);
        HookDgVoodoo(mod);  // dgVoodoo's DDraw.dll: wrap its Direct3D 11 / DXGI setup
        oDirectDrawCreateEx = reinterpret_cast<DirectDrawCreateEx_t>(p);
        return reinterpret_cast<FARPROC>(hDirectDrawCreateEx);
    }
    if (strcmp(name, "DirectDrawCreate") == 0 || strcmp(name, "Direct3DCreate") == 0) Log("GetProcAddress(%s) (not hooked)", name);
    return p;
}

HMODULE g_selfBase = nullptr;  // fcfix.dll (crash log: which stack words are our code)

void Init(HMODULE self) {
    g_selfBase = self;
    InitializeCriticalSection(&g_logLock);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(self, path, MAX_PATH);
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash) slash[1] = 0;
    wcscpy(g_dir, path);
    wcscpy(path, g_dir);
    wcscat(path, L"fcfix.log");
    g_log = _wfopen(path, L"w");
    Log("fcfix loaded into pid %lu", GetCurrentProcessId());

    // Widescreen settings: [Widescreen] in fclauncher.ini next to this DLL; FCFIX_ASPECT
    // (e.g. "16:9", "1.7778" or "off") overrides the aspect for a test run.
    {
        wchar_t ini[MAX_PATH];
        swprintf(ini, MAX_PATH, L"%sfclauncher.ini", g_dir);
        char aspect[32] = "";
        GetPrivateProfileStringA("Widescreen", "Aspect", "off", aspect, sizeof(aspect), Narrow(ini).c_str());
        char env[32];
        if (GetEnvironmentVariableA("FCFIX_ASPECT", env, sizeof(env))) strcpy(aspect, env);
        char hud[32] = "";
        // compact (default): menus centred 4:3, mission HUD in true-shape blocks in the bottom
        // corners (needs the free cursor). center: the whole 2D layer as a centred 4:3 (world
        // clicks drift at the sides: the game has one cursor for HUD and 3D). The old
        // "stretch" (HUD stretched across the screen) is gone; it reads as compact.
        GetPrivateProfileStringA("Widescreen", "Hud", "compact", hud, sizeof(hud), Narrow(ini).c_str());
        if (GetEnvironmentVariableA("FCFIX_HUD", env, sizeof(env))) strcpy(hud, env);
        g_hudMode = _stricmp(hud, "center") == 0 ? kHudCenter : kHudCompact;
        g_wideHud = true;  // both start in the (centred) menu layout
        char scale[16] = "";
        GetPrivateProfileStringA("Widescreen", "HudScale", "0.75", scale, sizeof(scale), Narrow(ini).c_str());
        if (GetEnvironmentVariableA("FCFIX_HUD_SCALE", env, sizeof(env))) strcpy(scale, env);
        g_hudScale = std::max(0.3f, std::min(1.0f, (float)atof(scale)));
        if (GetEnvironmentVariableA("FCFIX_WORLD_STRETCH", env, sizeof(env))) g_worldStretch = env[0] == '1';
        if (GetEnvironmentVariableA("FCFIX_TEST_PASSES", env, sizeof(env))) g_testPasses = atoi(env);
        if (GetEnvironmentVariableA("FCFIX_WIDEN_NEAR", env, sizeof(env))) g_widenNear = env[0] == '1';
        if (GetEnvironmentVariableA("FCFIX_FINE_TICKS", env, sizeof(env))) g_fineTicks = env[0] == '1';
        float a = 0, w = 0, h = 0;
        if (sscanf(aspect, "%f:%f", &w, &h) == 2 && h > 0) a = w / h;
        else a = (float)atof(aspect);
        if (_stricmp(aspect, "auto") == 0) a = (float)GetSystemMetrics(SM_CXSCREEN) / (float)GetSystemMetrics(SM_CYSCREEN);
        if (a > 1.34f) g_wideScale = (4.0f / 3.0f) / a;
        Log("Widescreen: aspect '%s' -> scale %.4f, HUD %s (scale %.2f)", aspect, g_wideScale,
            g_hudMode == kHudCompact ? "compact" : "centered 4:3", g_hudScale);
    }

    // Display: the launcher says whether dgVoodoo runs windowed under our management
    // (FCFIX_MANAGE_WINDOW=1) and which mode to start in (FCFIX_START_MODE).
    {
        char v[32];
        g_manageWindow = GetEnvironmentVariableA("FCFIX_MANAGE_WINDOW", v, sizeof(v)) && v[0] == '1';
        g_fullscreen = !(GetEnvironmentVariableA("FCFIX_START_MODE", v, sizeof(v)) && _stricmp(v, "windowed") == 0);
        wchar_t ini[MAX_PATH];
        swprintf(ini, MAX_PATH, L"%sfclauncher.ini", g_dir);
        char pause[16] = "";
        GetPrivateProfileStringA("Display", "PauseInBackground", "true", pause, sizeof(pause), Narrow(ini).c_str());
        g_pauseInBackground = _stricmp(pause, "false") != 0 && strcmp(pause, "0") != 0;
        // FreeCursor needs our managed window (it reads the cursor over the client area).
        // Headless runs only use it when FCFIX_FREE_CURSOR=1 (with "cursor=" input steps).
        char fc[16] = "";
        GetPrivateProfileStringA("Display", "FreeCursor", "true", fc, sizeof(fc), Narrow(ini).c_str());
        g_freeCursor = g_manageWindow && _stricmp(fc, "false") != 0 && strcmp(fc, "0") != 0;
        if (GetEnvironmentVariableA("FCFIX_HEADLESS", v, sizeof(v)) && v[0] == '1') g_freeCursor = false;
        if (GetEnvironmentVariableA("FCFIX_FREE_CURSOR", v, sizeof(v))) g_freeCursor = v[0] == '1';
        char rc[16] = "";
        GetPrivateProfileStringA("Display", "ResponsiveCamera", "true", rc, sizeof(rc), Narrow(ini).c_str());
        g_responsiveCamera = _stricmp(rc, "false") != 0 && strcmp(rc, "0") != 0;
        if (GetEnvironmentVariableA("FCFIX_RESPONSIVE_CAMERA", v, sizeof(v))) g_responsiveCamera = v[0] == '1';
        char ms[16] = "";
        GetPrivateProfileStringA("Display", "MenuSpeed", "2", ms, sizeof(ms), Narrow(ini).c_str());
        // Headless tests click menus at fixed times: normal speed unless asked.
        if (GetEnvironmentVariableA("FCFIX_HEADLESS", v, sizeof(v)) && v[0] == '1') strcpy(ms, "1");
        if (GetEnvironmentVariableA("FCFIX_MENU_SPEED", v, sizeof(v))) strcpy(ms, v);
        g_menuSpeed = std::max(1.0, std::min(4.0, atof(ms)));
        Log("Display: menu speed %.2fx", g_menuSpeed);
        char rt[16] = "";
        GetPrivateProfileStringA("Display", "RevealTerrain", "0.5", rt, sizeof(rt), Narrow(ini).c_str());
        if (GetEnvironmentVariableA("FCFIX_REVEAL_TERRAIN", v, sizeof(v))) strcpy(rt, v);
        g_revealTerrain = _stricmp(rt, "false") == 0 ? 0.0f : _stricmp(rt, "true") == 0 ? 0.5f : (float)std::max(0.0, std::min(1.0, atof(rt)));
        Log("Display: unexplored terrain brightness %.2f (0 = black, the original)", g_revealTerrain);
        Log("Display: manage window %d, start %s, pause in background %d, free cursor %d, responsive camera %d", g_manageWindow,
            g_fullscreen ? "full screen" : "windowed", g_pauseInBackground, g_freeCursor, g_responsiveCamera);
        // The compact HUD needs the free cursor to map clicks back onto the moved HUD blocks.
        if (g_hudMode == kHudCompact && !g_freeCursor && !(g_headless || GetEnvironmentVariableA("FCFIX_HEADLESS", v, sizeof(v)))) {
            g_hudMode = kHudCenter;
            Log("Widescreen: compact HUD needs the free cursor; using a centred HUD");
        }
        BuildHudLayout();
    }

    // Performance: game core mask from the launcher; LowLatency / VSync from [Performance].
    {
        char v[32];
        if (GetEnvironmentVariableA("FCFIX_GAME_CORES", v, sizeof(v))) g_gameCoreMask = (DWORD_PTR)strtoul(v, nullptr, 0);
        wchar_t ini[MAX_PATH];
        swprintf(ini, MAX_PATH, L"%sfclauncher.ini", g_dir);
        auto flagOn = [&](const char* key, const char* def) {
            char s[16] = "";
            GetPrivateProfileStringA("Performance", key, def, s, sizeof(s), Narrow(ini).c_str());
            return _stricmp(s, "false") != 0 && strcmp(s, "0") != 0;
        };
        g_lowLatency = flagOn("LowLatency", "true");
        g_vsync = flagOn("VSync", "true");
        // A hidden (headless) window is never shown, so a vsynced flip-model Present would
        // wait on it; headless runs are always uncapped.
        if (GetEnvironmentVariableA("FCFIX_HEADLESS", v, sizeof(v)) && v[0] == '1') g_vsync = false;
        if (GetEnvironmentVariableA("FCFIX_VSYNC", v, sizeof(v))) g_vsync = v[0] == '1';
        if (GetEnvironmentVariableA("FCFIX_LOW_LATENCY", v, sizeof(v))) g_lowLatency = v[0] == '1';
    }

    // Textures: [Textures] Replace / Dump, overridable by FCFIX_TEX_REPLACE / FCFIX_TEX_DUMP.
    {
        char v[16];
        wchar_t ini[MAX_PATH];
        swprintf(ini, MAX_PATH, L"%sfclauncher.ini", g_dir);
        auto flagOn = [&](const char* key, const char* def) {
            char s[16] = "";
            GetPrivateProfileStringA("Textures", key, def, s, sizeof(s), Narrow(ini).c_str());
            return _stricmp(s, "false") != 0 && strcmp(s, "0") != 0;
        };
        g_texReplace = flagOn("Replace", "true");
        g_texDump = flagOn("Dump", "false");
        if (GetEnvironmentVariableA("FCFIX_TEX_REPLACE", v, sizeof(v))) g_texReplace = v[0] == '1';
        if (GetEnvironmentVariableA("FCFIX_TEX_DUMP", v, sizeof(v))) g_texDump = v[0] == '1';
        g_texDir = std::wstring(g_dir) + L"textures\\";
        if (g_texReplace) ScanTextureFolder();
    }

    char flag[8];
    g_headless = GetEnvironmentVariableA("FCFIX_HEADLESS", flag, sizeof(flag)) && flag[0] == '1';
    g_watchFov = GetEnvironmentVariableA("FCFIX_WATCH_FOV", flag, sizeof(flag)) && flag[0] == '1';
    g_audioLog = GetEnvironmentVariableA("FCFIX_AUDIO_LOG", flag, sizeof(flag)) && flag[0] == '1';
    if (g_headless) Log("Headless mode");

    // Log crashes to fcfix_crash.log with plain WriteFile: no locks and little stack (it must
    // work during a stack overflow, or with the log's lock held by the crashing thread).
    static wchar_t crashPath[MAX_PATH];
    swprintf(crashPath, MAX_PATH, L"%sfcfix_crash.log", g_dir);
    DeleteFileW(crashPath);
    AddVectoredExceptionHandler(0, [](EXCEPTION_POINTERS* ep) -> LONG {
        DWORD code = ep->ExceptionRecord->ExceptionCode;
        if (code < 0xC0000000 || code == 0xE06D7363 /* C++ throw */) return EXCEPTION_CONTINUE_SEARCH;
        static LONG logged = 0;
        if (InterlockedIncrement(&logged) > 6) return EXCEPTION_CONTINUE_SEARCH;
        char line[200];
        DWORD esp = ep->ContextRecord->Esp;
        int len = wsprintfA(line, "EXCEPTION %08lx at %08lx thread %lu esp %08lx access %08lx; stack:",
                            code, (DWORD)ep->ExceptionRecord->ExceptionAddress, GetCurrentThreadId(), esp,
                            ep->ExceptionRecord->NumberParameters > 1 ? (DWORD)ep->ExceptionRecord->ExceptionInformation[1] : 0);
        // A few return-address-looking words from the stack (code of focom.exe or fcfix.dll).
        for (int i = 0, found = 0; i < 400 && found < 8 && len < 180; ++i) {
            DWORD* p = reinterpret_cast<DWORD*>(esp) + i;
            if (IsBadReadPtr(p, 4)) break;
            DWORD v = *p;
            if ((v >= 0x401000 && v < 0x7c3000) || (v >= (DWORD)g_selfBase && v < (DWORD)g_selfBase + 0x100000))
                len += wsprintfA(line + len, " %08lx", v), ++found;
        }
        line[len++] = '\r', line[len++] = '\n';
        HANDLE f = CreateFileW(crashPath, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD w;
            WriteFile(f, line, len, &w, nullptr);
            CloseHandle(f);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    });
    InitializeCriticalSection(&g_inputLock);
    static char script[4096];
    if (GetEnvironmentVariableA("FCFIX_INPUT", script, sizeof(script))) {
        ParseInputScript(script);
        Log("Input script: %u step(s)", (unsigned)g_inputSteps.size());
    }

    char shots[512];
    if (GetEnvironmentVariableA("FCFIX_SHOT_FRAMES", shots, sizeof(shots))) {
        for (char* tok = strtok(shots, ", "); tok; tok = strtok(nullptr, ", ")) {
            if (tok[0] == 't') g_shotTimes.insert((DWORD)atoi(tok + 1));
            else g_shotFrames.insert((unsigned)atoi(tok));
        }
        Log("Screenshots requested: %u by frame, %u by time", (unsigned)g_shotFrames.size(), (unsigned)g_shotTimes.size());
    }

    oGetProcAddress = reinterpret_cast<GetProcAddress_t>(HookImport("KERNEL32.dll", "GetProcAddress", reinterpret_cast<void*>(hGetProcAddress)));
    Log(oGetProcAddress ? "Hooked GetProcAddress import" : "WARNING: GetProcAddress import not found; no renderer hooks");
    oGetMessageA = reinterpret_cast<GetMessageA_t>(HookImport("USER32.dll", "GetMessageA", reinterpret_cast<void*>(hGetMessageA)));
    oPeekMessageA = reinterpret_cast<PeekMessageA_t>(HookImport("USER32.dll", "PeekMessageA", reinterpret_cast<void*>(hPeekMessageA)));
    Log("message loop hooks: GetMessageA=%d PeekMessageA=%d", oGetMessageA != nullptr, oPeekMessageA != nullptr);
    oDirectInputCreateA = reinterpret_cast<DirectInputCreateA_t>(HookImport("DINPUT.dll", "DirectInputCreateA", reinterpret_cast<void*>(hDirectInputCreateA)));
    Log("DirectInput hook: %d", oDirectInputCreateA != nullptr);
    HookAudio();
    HookDisplay();
    HookPerformance();
    HookGameCode();
    if (g_freeCursor) HookMouseUpdate();
    if (g_responsiveCamera) HookSetPose();
    CloseHandle(CreateThread(nullptr, 0, MonitorThread, nullptr, 0, nullptr));
}

}  // namespace

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        Init(inst);
    } else if (reason == DLL_PROCESS_DETACH && g_clipping) {
        ClipCursor(nullptr);
    }
    if (reason == DLL_PROCESS_DETACH && g_log) {
        Log("fcfix unloading after %u frames", g_frames);
        fclose(g_log);
        g_log = nullptr;
    }
    return TRUE;
}
