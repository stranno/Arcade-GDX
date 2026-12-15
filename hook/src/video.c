// Full screen on a PC monitor (Windows).
//
// The game is made for the cabinet's 1360x768 screen: its DXUT start-up looks for that display mode
// and asks Direct3D for exclusive full screen in it. Most PC monitors don't list 1360x768, so on
// Windows the game stops with "Could not find any compatible Direct3D devices".
//
// The game draws with Direct3D 10 (DXGI swap chain); DXUT can also look at Direct3D 9. With
// On Windows the loader always adds 1360x768 to the display modes Direct3D 9 and DXGI report, so DXUT
// finds its mode (#1). Then, by [Video] Borderless:
//   * auto (default) / 1: the device is created windowed, in a borderless window that covers the
//     monitor. Direct3D stretches the 1360x768 picture to it, Alt+Tab is instant, and the card and
//     pause windows can show on top of the game.
//   * 0: exclusive full screen, as the game asks; the graphics card scales the picture. The card and
//     pause windows can't show over it (black screen until the window is answered, #18), so it is
//     only for players who don't use them. If exclusive full screen fails, the borderless window is used.
// 1.0.14 made exclusive full screen the default after a report of a pixelated picture with 1.0.10.
// That picture came from 1.0.10 not being DPI aware (Windows scaled the window a second time), fixed
// in 1.0.12; exclusive full screen hid the card window (#18), so 1.0.16 went back to borderless.
// Under Wine (auto) nothing is changed: Wine and gamescope handle the mode by themselves.
#define COBJMACROS
#include "hook.h"
#include <d3d9.h>
#include <dxgi.h>
#include <d3d10.h>

/* SPDX-License-Identifier: GPL-3.0-only
 * Arcade GDX: D3D10 2D rendering workaround (issue #40).
 * Adapted from the point-primitive workaround in windowsloader, copyright
 * (C) 2026 Benjamin Maurin (njz3), GPL-3.0-only, commit f9f5787:
 * https://github.com/njz3/windowsloader/commit/f9f5787
 *
 * Include in video.c after the existing Direct3D and hook headers. No new
 * libraries or compilation units are required. No game assets are modified.
 */
#ifndef AGDX_D3D10_POINT_FIX_H
#define AGDX_D3D10_POINT_FIX_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The DXBC container and shader tokens are little-endian. Read without
 * assuming alignment. The parser is independently testable on any platform. */
static uint32_t agdx_dxbc_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int agdx_shader_takes_points(const void *bytecode, size_t size)
{
    const unsigned char *b = (const unsigned char *)bytecode;
    if (!b || size < 32 || memcmp(b, "DXBC", 4)) return 0;
    size_t total = agdx_dxbc_u32(b + 24);
    size_t chunks = agdx_dxbc_u32(b + 28);
    if (total < 32 || total > size || chunks > (total - 32) / 4) return 0;
    for (size_t i = 0; i < chunks; ++i) {
        size_t off = agdx_dxbc_u32(b + 32 + 4*i);
        if (off < 32 + 4*chunks || (off & 3) || off > total - 8) continue;
        if (memcmp(b + off, "SHDR", 4) && memcmp(b + off, "SHEX", 4)) continue;
        size_t bytes = agdx_dxbc_u32(b + off + 4);
        if (bytes < 8 || (bytes & 3) || bytes > total - off - 8) continue;
        const unsigned char *t = b + off + 8;
        if ((agdx_dxbc_u32(t) >> 16) != 2) continue; /* geometry shader */
        size_t words = agdx_dxbc_u32(t + 4);
        if (words < 2 || words > bytes / 4) continue;
        for (size_t k = 2; k < words;) {
            uint32_t token = agdx_dxbc_u32(t + 4*k);
            unsigned op = token & 0x7ffu;
            size_t len = (token >> 24) & 0x7fu;
            if (op == 0x35u) { /* CUSTOMDATA: length follows opcode */
                if (words - k < 2) break;
                len = agdx_dxbc_u32(t + 4*(k + 1));
                if (len < 2) break;
            }
            if (!len || len > words - k) break;
            if (op == 0x5du) /* dcl_inputPrimitive, POINT = 1 */
                return len == 1 && ((token >> 11) & 0x3fu) == 1;
            k += len;
        }
    }
    return 0;
}

#ifndef AGDX_D3D10_PARSER_ONLY
/* Tag the COM shader itself, avoiding stale pointers after Release and any
 * need to keep references to shaders. This GUID is local to Arcade GDX. */
static const GUID agdx_point_shader_tag = {
    0x72aef884, 0x7ae2, 0x48ae, {0xa8,0x24,0x9c,0x4f,0x37,0x2d,0x6e,0x40}
};

typedef HRESULT (STDMETHODCALLTYPE *agdx_create_gs_t)(ID3D10Device *, const void *, SIZE_T, ID3D10GeometryShader **);
typedef void (STDMETHODCALLTYPE *agdx_draw_instanced_t)(ID3D10Device *, UINT, UINT, UINT, UINT);

typedef struct {
    const ID3D10DeviceVtbl *vtable;
    agdx_create_gs_t create;
    agdx_draw_instanced_t draw;
} agdx_point_hooks;

/* Each distinct vtable retains its own originals. Devices sharing a vtable
 * (including DXUT probe devices) must not overwrite those originals. */
static SRWLOCK agdx_point_lock = SRWLOCK_INIT;
static agdx_point_hooks agdx_point_tables[32];
static unsigned agdx_point_table_count;
static volatile LONG agdx_point_logged, agdx_point_shader_logged;

/* Call under the lock. Entries are never removed; no COM object is retained. */
static agdx_point_hooks *agdx_point_find(const ID3D10DeviceVtbl *vt)
{
    for (unsigned i = 0; i < agdx_point_table_count; ++i)
        if (agdx_point_tables[i].vtable == vt) return &agdx_point_tables[i];
    return NULL;
}

static HRESULT STDMETHODCALLTYPE agdx_h_create_gs(ID3D10Device *dev,
    const void *code, SIZE_T size, ID3D10GeometryShader **out)
{
    AcquireSRWLockShared(&agdx_point_lock);
    agdx_point_hooks *entry = agdx_point_find(dev->lpVtbl);
    agdx_create_gs_t original = entry ? entry->create : NULL;
    ReleaseSRWLockShared(&agdx_point_lock);
    if (!original) return E_UNEXPECTED; /* invariant: a hooked table has an entry */
    HRESULT hr = original(dev, code, size, out);
    if (SUCCEEDED(hr) && out && *out && agdx_shader_takes_points(code, size)) {
        const UINT marker = 1;
        if (SUCCEEDED(ID3D10GeometryShader_SetPrivateData(*out, &agdx_point_shader_tag,
                                                        sizeof marker, &marker)) &&
            InterlockedCompareExchange(&agdx_point_shader_logged, 1, 0) == 0)
            hlog("video: D3D10 point fix: first point-input geometry shader detected");
    }
    return hr;
}

static void STDMETHODCALLTYPE agdx_h_draw_instanced(ID3D10Device *dev,
    UINT vertices, UINT instances, UINT first_vertex, UINT first_instance)
{
    AcquireSRWLockShared(&agdx_point_lock);
    agdx_point_hooks *entry = agdx_point_find(dev->lpVtbl);
    agdx_draw_instanced_t original = entry ? entry->draw : NULL;
    ReleaseSRWLockShared(&agdx_point_lock);
    if (!original) return; /* invariant: a hooked table has an entry */

    D3D10_PRIMITIVE_TOPOLOGY topology = D3D10_PRIMITIVE_TOPOLOGY_UNDEFINED;
    UINT marker = 0;
    if (vertices == 4) ID3D10Device_IAGetPrimitiveTopology(dev, &topology);
    if (topology == D3D10_PRIMITIVE_TOPOLOGY_LINELIST_ADJ) {
        ID3D10GeometryShader *gs = NULL;
        ID3D10Device_GSGetShader(dev, &gs);
        if (gs) {
            UINT size = sizeof marker;
            if (FAILED(ID3D10GeometryShader_GetPrivateData(gs, &agdx_point_shader_tag,
                                                           &size, &marker)) || size != sizeof marker)
                marker = 0;
            ID3D10GeometryShader_Release(gs);
        }
    }
    if (marker != 1) {
        original(dev, vertices, instances, first_vertex, first_instance);
        return;
    }
    if (InterlockedCompareExchange(&agdx_point_logged, 1, 0) == 0)
        hlog("video: D3D10 point fix: corrected first 2D DrawInstanced (issue #40)");
    ID3D10Device_IASetPrimitiveTopology(dev, D3D10_PRIMITIVE_TOPOLOGY_POINTLIST);
    original(dev, 1, instances, first_vertex, first_instance);
    ID3D10Device_IASetPrimitiveTopology(dev, topology);
}

/* Patch a slot only after VirtualProtect succeeds. COM vtables are normally
 * read-only; the previous protection is restored even on the failure path. */
static int agdx_point_write(void **slot, void *expected, void *replacement)
{
    DWORD old, ignored;
    if (!VirtualProtect(slot, sizeof *slot, PAGE_EXECUTE_READWRITE, &old)) return 0;
    void *previous = InterlockedCompareExchangePointer((PVOID volatile *)slot,
                                                       replacement, expected);
    if (!VirtualProtect(slot, sizeof *slot, old, &ignored))
        hlog("video: D3D10 point fix: could not restore vtable protection");
    return previous == expected;
}

static void agdx_hook_d3d10_points(void *device)
{
    if (!device || !cfg_int("Video", "D3D10PointFix", 1)) return;
    ID3D10Device *dev = (ID3D10Device *)device;
    const ID3D10DeviceVtbl *vt = dev->lpVtbl;
    int installed = 0, failed = 0;
    AcquireSRWLockExclusive(&agdx_point_lock);
    if (!agdx_point_find(vt)) {
        if (agdx_point_table_count == sizeof agdx_point_tables / sizeof agdx_point_tables[0] ||
            vt->CreateGeometryShader == agdx_h_create_gs || vt->DrawInstanced == agdx_h_draw_instanced) {
            failed = 1;
        } else {
            agdx_point_hooks *entry = &agdx_point_tables[agdx_point_table_count++];
            entry->vtable = vt;
            entry->create = vt->CreateGeometryShader;
            entry->draw = vt->DrawInstanced;
            /* Use named SDK members, not hardcoded vtable indexes. The base
             * ID3D10Device ABI is also the prefix of ID3D10Device1. */
            if (agdx_point_write((void **)&vt->CreateGeometryShader,
                                 (void *)entry->create, (void *)agdx_h_create_gs)) {
                if (agdx_point_write((void **)&vt->DrawInstanced,
                                     (void *)entry->draw, (void *)agdx_h_draw_instanced))
                    installed = 1;
                else
                    failed = 1; /* keep entry; shader hook remains safe */
            } else {
                --agdx_point_table_count;
                failed = 1;
            }
        }
    }
    ReleaseSRWLockExclusive(&agdx_point_lock);
    if (installed) hlog("video: D3D10 point fix: hooks installed (issue #40)");
    if (failed) hlog("video: D3D10 point fix: could not install both hooks");
}
/* Also see the device passed to D3DX effects, before the first effect loads
 * its shaders. This covers the path used by windowsloader's original fix.
 * Opaque parameters preserve the D3DX ABI without a legacy SDK dependency. */
typedef HRESULT (WINAPI *agdx_effect_a_t)(const char *, const void *, void *,
    const char *, UINT, UINT, ID3D10Device *, void *, void *, void **, void **, HRESULT *);
typedef HRESULT (WINAPI *agdx_effect_w_t)(const wchar_t *, const void *, void *,
    const char *, UINT, UINT, ID3D10Device *, void *, void *, void **, void **, HRESULT *);
static agdx_effect_a_t o_D3DX10CreateEffectFromFileA;
static agdx_effect_w_t o_D3DX10CreateEffectFromFileW;
static HRESULT WINAPI h_D3DX10CreateEffectFromFileA(const char *file, const void *defines,
    void *include, const char *profile, UINT flags, UINT fx_flags, ID3D10Device *dev,
    void *pool, void *pump, void **out, void **errors, HRESULT *result)
{
    agdx_hook_d3d10_points(dev);
    return o_D3DX10CreateEffectFromFileA(file, defines, include, profile, flags, fx_flags,
                                        dev, pool, pump, out, errors, result);
}
static HRESULT WINAPI h_D3DX10CreateEffectFromFileW(const wchar_t *file, const void *defines,
    void *include, const char *profile, UINT flags, UINT fx_flags, ID3D10Device *dev,
    void *pool, void *pump, void **out, void **errors, HRESULT *result)
{
    agdx_hook_d3d10_points(dev);
    return o_D3DX10CreateEffectFromFileW(file, defines, include, profile, flags, fx_flags,
                                        dev, pool, pump, out, errors, result);
}
#endif /* AGDX_D3D10_PARSER_ONLY */
#endif /* AGDX_D3D10_POINT_FIX_H */


int iat_hook_quiet(HMODULE mod, const char *dll, const char *func, void *repl, void **orig);  // hook.c

#define GAME_W 1360
#define GAME_H 768

static HRESULT (WINAPI *o_Direct3DCreate9Ex)(UINT, IDirect3D9Ex **);

typedef UINT (WINAPI *ModeCount_t)(IDirect3D9Ex *, UINT, D3DFORMAT);
typedef HRESULT (WINAPI *EnumModes_t)(IDirect3D9Ex *, UINT, D3DFORMAT, UINT, D3DDISPLAYMODE *);
typedef UINT (WINAPI *ModeCountEx_t)(IDirect3D9Ex *, UINT, const D3DDISPLAYMODEFILTER *);
typedef HRESULT (WINAPI *EnumModesEx_t)(IDirect3D9Ex *, UINT, const D3DDISPLAYMODEFILTER *, UINT, D3DDISPLAYMODEEX *);
typedef HRESULT (WINAPI *CreateDev_t)(IDirect3D9Ex *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *,
                                      IDirect3DDevice9 **);
typedef HRESULT (WINAPI *CreateDevEx_t)(IDirect3D9Ex *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *,
                                        D3DDISPLAYMODEEX *, IDirect3DDevice9Ex **);
typedef HRESULT (WINAPI *Reset_t)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
typedef HRESULT (WINAPI *ResetEx_t)(IDirect3DDevice9Ex *, D3DPRESENT_PARAMETERS *, D3DDISPLAYMODEEX *);

static ModeCount_t o_ModeCount;
static EnumModes_t o_EnumModes;
static ModeCountEx_t o_ModeCountEx;
static EnumModesEx_t o_EnumModesEx;
static CreateDev_t o_CreateDevice;
static CreateDevEx_t o_CreateDeviceEx;
static Reset_t o_Reset;
static ResetEx_t o_ResetEx;
static HWND game_wnd;
static int g_borderless;          // 1 = windowed device in a borderless window (see the top)

static void put_ptr(void **slot, void *v) {
    DWORD old;
    VirtualProtect(slot, sizeof v, PAGE_EXECUTE_READWRITE, &old);
    *slot = v;
    VirtualProtect(slot, sizeof v, old, &old);
}

// ---------------------------------------------------------------- 1360x768 in the mode list
static int has_mode(IDirect3D9Ex *d, UINT ad, D3DFORMAT f, UINT n, UINT *refresh) {
    int found = 0; *refresh = 60;
    for (UINT i = 0; i < n; i++) {
        D3DDISPLAYMODE m;
        if (o_EnumModes(d, ad, f, i, &m) != D3D_OK) continue;
        if (m.Width == GAME_W && m.Height == GAME_H) found = 1;
        if (m.RefreshRate == 60) *refresh = 60;
    }
    return found;
}

static UINT WINAPI h_ModeCount(IDirect3D9Ex *d, UINT ad, D3DFORMAT f) {
    UINT n = o_ModeCount(d, ad, f), r;
    if (n && !has_mode(d, ad, f, n, &r)) {
        static int said;
        if (!said++) hlog("video: o monitor nao tem %dx%d; o modo foi acrescentado", GAME_W, GAME_H);
        n++;
    }
    return n;
}

static HRESULT WINAPI h_EnumModes(IDirect3D9Ex *d, UINT ad, D3DFORMAT f, UINT i, D3DDISPLAYMODE *m) {
    UINT n = o_ModeCount(d, ad, f), r;
    if (n && i == n && !has_mode(d, ad, f, n, &r)) {
        m->Width = GAME_W; m->Height = GAME_H; m->RefreshRate = r; m->Format = f;
        return D3D_OK;
    }
    return o_EnumModes(d, ad, f, i, m);
}

static int has_mode_ex(IDirect3D9Ex *d, UINT ad, const D3DDISPLAYMODEFILTER *flt, UINT n) {
    for (UINT i = 0; i < n; i++) {
        D3DDISPLAYMODEEX m = { sizeof m };
        if (o_EnumModesEx(d, ad, flt, i, &m) == D3D_OK && m.Width == GAME_W && m.Height == GAME_H) return 1;
    }
    return 0;
}

static UINT WINAPI h_ModeCountEx(IDirect3D9Ex *d, UINT ad, const D3DDISPLAYMODEFILTER *flt) {
    UINT n = o_ModeCountEx(d, ad, flt);
    if (n && !has_mode_ex(d, ad, flt, n)) n++;
    return n;
}

static HRESULT WINAPI h_EnumModesEx(IDirect3D9Ex *d, UINT ad, const D3DDISPLAYMODEFILTER *flt, UINT i,
                                    D3DDISPLAYMODEEX *m) {
    UINT n = o_ModeCountEx(d, ad, flt);
    if (n && i == n && !has_mode_ex(d, ad, flt, n)) {
        m->Width = GAME_W; m->Height = GAME_H; m->RefreshRate = 60;
        m->Format = flt ? flt->Format : D3DFMT_X8R8G8B8;
        m->ScanLineOrdering = D3DSCANLINEORDERING_PROGRESSIVE;
        return D3D_OK;
    }
    return o_EnumModesEx(d, ad, flt, i, m);
}

// ---------------------------------------------------------------- windowed device, borderless window
static void to_windowed(D3DPRESENT_PARAMETERS *pp, HWND focus) {
    if (!pp || !g_borderless) return;
    hlog("video: dispositivo %ux%u %s %uHz swap=%d", pp->BackBufferWidth, pp->BackBufferHeight,
         pp->Windowed ? "janela" : "tela cheia", pp->FullScreen_RefreshRateInHz, (int)pp->SwapEffect);
    if (!pp->Windowed) {
        static int said;
        if (!said++) hlog("video: tela cheia sem trocar a resolucao do monitor (%ux%u esticado)",
                          pp->BackBufferWidth, pp->BackBufferHeight);
    }
    pp->Windowed = TRUE;
    pp->FullScreen_RefreshRateInHz = 0;
    if (pp->SwapEffect == D3DSWAPEFFECT_FLIPEX || pp->SwapEffect == D3DSWAPEFFECT_OVERLAY)
        pp->SwapEffect = D3DSWAPEFFECT_DISCARD;   // DISCARD stretches the picture to the window
    if (pp->hDeviceWindow) game_wnd = pp->hDeviceWindow;
    else if (focus) game_wnd = focus;
}

// [Video] KeepAspect (default 1): on a monitor that isn't 16:9 (21:9, 32:9, 16:10...) the window is
// the largest 16:9 rectangle in the middle of the monitor and a black window fills the rest, instead
// of the picture stretched to the whole monitor (#33). The windows are never "always on top": the
// game asked for that and Alt+Tab couldn't get past it (#33).
static int g_keep_aspect = 1;
static HWND g_backdrop;
static void game_rect(HMONITOR mon, RECT *r) {
    MONITORINFO mi = { sizeof mi };
    if (!GetMonitorInfoA(mon, &mi)) { SetRect(r, 0, 0, GAME_W, GAME_H); return; }
    *r = mi.rcMonitor;
    int mw = r->right - r->left, mh = r->bottom - r->top;
    if (!g_keep_aspect || mw <= 0 || mh <= 0) return;
    double a = (double)mw / mh, g = (double)GAME_W / GAME_H;
    if (a > g * 1.02) {                      // wider: bars left and right
        int w = (int)(mh * g + 0.5);
        r->left += (mw - w) / 2; r->right = r->left + w;
    } else if (a < g / 1.02) {               // taller: bars top and bottom
        int h = (int)(mw / g + 0.5);
        r->top += (mh - h) / 2; r->bottom = r->top + h;
    }
}
static LRESULT CALLBACK backdrop_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_LBUTTONDOWN && game_wnd) SetForegroundWindow(game_wnd);
    return DefWindowProcA(w, m, wp, lp);
}
static DWORD WINAPI backdrop_thread(LPVOID p) {
    (void)p;
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = backdrop_proc; wc.hInstance = GetModuleHandleA(NULL);
    wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 0)); wc.lpszClassName = "ArcadeGDXBackdrop";
    wc.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    RegisterClassA(&wc);
    g_backdrop = CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName, "", WS_POPUP,
                                 0, 0, 1, 1, NULL, NULL, wc.hInstance, NULL);
    for (;;) {
        MSG msg;
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
        HWND gw = game_wnd;
        int want = 0;
        RECT gr, mr;
        if (gw && g_borderless && IsWindowVisible(gw) && !IsIconic(gw) && GetForegroundWindow() == gw) {
            MONITORINFO mi = { sizeof mi };
            game_rect(MonitorFromWindow(gw, MONITOR_DEFAULTTOPRIMARY), &gr);
            if (GetMonitorInfoA(MonitorFromWindow(gw, MONITOR_DEFAULTTOPRIMARY), &mi)) {
                mr = mi.rcMonitor;
                want = !EqualRect(&gr, &mr);
            }
        }
        if (want) {
            SetWindowPos(g_backdrop, gw, mr.left, mr.top, mr.right - mr.left, mr.bottom - mr.top,
                         SWP_NOACTIVATE | (IsWindowVisible(g_backdrop) ? 0 : SWP_SHOWWINDOW));
        } else if (IsWindowVisible(g_backdrop)) {
            ShowWindow(g_backdrop, SW_HIDE);
        }
        MsgWaitForMultipleObjects(0, NULL, FALSE, 250, QS_ALLINPUT);
    }
    return 0;
}

static void cover_monitor(void) {
    if (!game_wnd || !g_borderless) return;
    RECT r;
    game_rect(MonitorFromWindow(game_wnd, MONITOR_DEFAULTTOPRIMARY), &r);
    SetWindowLongA(game_wnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowLongA(game_wnd, GWL_EXSTYLE, 0);
    SetWindowPos(game_wnd, HWND_NOTOPMOST, r.left, r.top, r.right - r.left, r.bottom - r.top,
                 SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    static int started;
    if (g_keep_aspect && !started++) CloseHandle(CreateThread(NULL, 0, backdrop_thread, NULL, 0, NULL));
}

static HRESULT WINAPI h_Reset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp) {
    to_windowed(pp, NULL);
    HRESULT r = o_Reset(dev, pp);
    if (SUCCEEDED(r)) cover_monitor();
    return r;
}

static HRESULT WINAPI h_ResetEx(IDirect3DDevice9Ex *dev, D3DPRESENT_PARAMETERS *pp, D3DDISPLAYMODEEX *fm) {
    to_windowed(pp, NULL);
    HRESULT r = o_ResetEx(dev, pp, g_borderless ? NULL : fm);
    if (SUCCEEDED(r)) cover_monitor();
    return r;
}

static void hook_device(IDirect3DDevice9 *dev, int ex) {
    void **vt = *(void ***)dev;
    if (!o_Reset) { o_Reset = (Reset_t)vt[16]; }
    if (vt[16] != (void *)h_Reset) put_ptr(&vt[16], (void *)h_Reset);
    if (ex) {
        if (!o_ResetEx) o_ResetEx = (ResetEx_t)vt[132];
        if (vt[132] != (void *)h_ResetEx) put_ptr(&vt[132], (void *)h_ResetEx);
    }
}

static HRESULT WINAPI h_CreateDevice(IDirect3D9Ex *d, UINT ad, D3DDEVTYPE t, HWND focus, DWORD fl,
                                     D3DPRESENT_PARAMETERS *pp, IDirect3DDevice9 **out) {
    to_windowed(pp, focus);
    HRESULT r = o_CreateDevice(d, ad, t, focus, fl, pp, out);
    if (SUCCEEDED(r) && out && *out) { hook_device(*out, 0); cover_monitor(); }
    else hlog("video: CreateDevice falhou (0x%08lx)", (unsigned long)r);
    return r;
}

static HRESULT WINAPI h_CreateDeviceEx(IDirect3D9Ex *d, UINT ad, D3DDEVTYPE t, HWND focus, DWORD fl,
                                       D3DPRESENT_PARAMETERS *pp, D3DDISPLAYMODEEX *fm, IDirect3DDevice9Ex **out) {
    to_windowed(pp, focus);
    HRESULT r = o_CreateDeviceEx(d, ad, t, focus, fl, pp, g_borderless ? NULL : fm, out);   // windowed: no full-screen mode
    if (SUCCEEDED(r) && out && *out) { hook_device((IDirect3DDevice9 *)*out, 1); cover_monitor(); }
    else hlog("video: CreateDeviceEx falhou (0x%08lx)", (unsigned long)r);
    return r;
}


// ---------------------------------------------------------------- Direct3D 10 / DXGI
// DXUT loads dxgi.dll and d3d10.dll itself and asks for CreateDXGIFactory / D3D10CreateDevice* with
// GetProcAddress, so the loader wraps what GetProcAddress hands the exe. Vtable slots:
//   IDXGIFactory: 7 EnumAdapters, 10 CreateSwapChain, 12 EnumAdapters1 (IDXGIFactory1)
//   IDXGIAdapter: 7 EnumOutputs      IDXGIOutput: 8 GetDisplayModeList
//   IDXGISwapChain: 10 SetFullscreenState
typedef HRESULT (WINAPI *CreateFactory_t)(REFIID, void **);
typedef HRESULT (WINAPI *EnumAdapters_t)(void *, UINT, void **);
typedef HRESULT (WINAPI *EnumOutputs_t)(void *, UINT, void **);
typedef HRESULT (WINAPI *ModeList_t)(void *, DXGI_FORMAT, UINT, UINT *, DXGI_MODE_DESC *);
typedef HRESULT (WINAPI *CreateSwapChain_t)(void *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, void **);
typedef HRESULT (WINAPI *SetFullscreen_t)(void *, BOOL, void *);
typedef HRESULT (WINAPI *D3D10DevSwap_t)(void *, UINT, HMODULE, UINT, UINT, DXGI_SWAP_CHAIN_DESC *, void **, void **);
typedef HRESULT (WINAPI *D3D10DevSwap1_t)(void *, UINT, HMODULE, UINT, UINT, UINT, DXGI_SWAP_CHAIN_DESC *, void **, void **);

static CreateFactory_t o_CreateDXGIFactory, o_CreateDXGIFactory1;
static EnumAdapters_t o_EnumAdapters, o_EnumAdapters1;
static EnumOutputs_t o_EnumOutputs;
static ModeList_t o_GetDisplayModeList;
static CreateSwapChain_t o_CreateSwapChain;
static SetFullscreen_t o_SetFullscreenState;
static D3D10DevSwap_t o_D3D10CreateDeviceAndSwapChain;
static D3D10DevSwap1_t o_D3D10CreateDeviceAndSwapChain1;

// Builds the list the game sees: what the monitor lists for that format; when it lists none (some
// Windows 11 drivers give no modes for R8G8B8A8_UNORM_SRGB, the format the game asks for first),
// the modes of a plain 8-bit format with the format rewritten, or else the desktop size; plus
// 1360x768 when it's missing. DXUT finds "no compatible devices" when every list is empty (#1).
static int mode_list(void *out, DXGI_FORMAT f, UINT flags, DXGI_MODE_DESC **res) {
    static const DXGI_FORMAT alt[] = { DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM,
                                       DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB };
    int eight = f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    UINT n = 0; DXGI_MODE_DESC *all = NULL; const char *from = "monitor";
    for (int k = -1; k < 4 && !n; k++) {
        DXGI_FORMAT q = k < 0 ? f : alt[k];
        if (k >= 0 && (!eight || q == f)) continue;
        UINT c = 0;
        if (FAILED(o_GetDisplayModeList(out, q, flags, &c, NULL)) || !c) continue;
        all = calloc(c + 1, sizeof *all);
        if (!all) return -1;
        if (FAILED(o_GetDisplayModeList(out, q, flags, &c, all)) || !c) { free(all); all = NULL; continue; }
        for (UINT i = 0; i < c; i++) all[i].Format = f;
        n = c; if (k >= 0) from = "outro formato";
    }
    if (!n && eight) {                              // nothing at all: the desktop size, at 60 Hz
        DXGI_OUTPUT_DESC od; memset(&od, 0, sizeof od);
        typedef HRESULT (WINAPI *GetDesc_t)(void *, DXGI_OUTPUT_DESC *);
        if (SUCCEEDED(((GetDesc_t)(*(void ***)out)[7])(out, &od))) {
            all = calloc(2, sizeof *all);
            if (!all) return -1;
            all[0].Width = od.DesktopCoordinates.right - od.DesktopCoordinates.left;
            all[0].Height = od.DesktopCoordinates.bottom - od.DesktopCoordinates.top;
            all[0].RefreshRate.Numerator = 60; all[0].RefreshRate.Denominator = 1; all[0].Format = f;
            n = 1; from = "area de trabalho";
        }
    }
    if (!n) return -1;
    int has = 0, pick = n - 1;
    for (UINT i = 0; i < n; i++) {
        if (all[i].Width == GAME_W && all[i].Height == GAME_H) has = 1;
        if (all[i].RefreshRate.Denominator && all[i].RefreshRate.Numerator / all[i].RefreshRate.Denominator == 60) pick = i;
    }
    if (!has) {
        all[n] = all[pick]; all[n].Width = GAME_W; all[n].Height = GAME_H;
        if (!all[n].RefreshRate.Denominator) { all[n].RefreshRate.Numerator = 60; all[n].RefreshRate.Denominator = 1; }
        n++;
    }
    static int said[128];
    if ((unsigned)f < 128 && !said[f]++)
        hlog("video: modos DXGI do formato %d: %u (%s%s)", (int)f, n, from, has ? "" : ", 1360x768 acrescentado");
    *res = all;
    return (int)n;
}

static HRESULT WINAPI h_GetDisplayModeList(void *out, DXGI_FORMAT f, UINT flags, UINT *num, DXGI_MODE_DESC *d) {
    if (!num) return o_GetDisplayModeList(out, f, flags, num, d);
    DXGI_MODE_DESC *all = NULL;
    int n = mode_list(out, f, flags, &all);
    if (n < 0) return o_GetDisplayModeList(out, f, flags, num, d);
    HRESULT r = S_OK;
    if (d) {
        UINT k = *num < (UINT)n ? *num : (UINT)n;
        memcpy(d, all, k * sizeof *d);
        if (k < (UINT)n) r = DXGI_ERROR_MORE_DATA;
        *num = k;
    } else *num = (UINT)n;
    free(all);
    return r;
}

static void hook_output(void *o) {
    void **vt = *(void ***)o;
    if (vt[8] == (void *)h_GetDisplayModeList) return;
    o_GetDisplayModeList = (ModeList_t)vt[8]; put_ptr(&vt[8], (void *)h_GetDisplayModeList);
}
static void adapter_name(void *ad, char *buf, int n) {
    DXGI_ADAPTER_DESC d; memset(&d, 0, sizeof d);
    typedef HRESULT (WINAPI *GetDesc_t)(void *, DXGI_ADAPTER_DESC *);
    buf[0] = 0;
    if (SUCCEEDED(((GetDesc_t)(*(void ***)ad)[8])(ad, &d)))
        snprintf(buf, n, "%ls (%04x:%04x)", d.Description, d.VendorId, d.DeviceId);
}
// An adapter with no monitor of its own (the fast graphics card of a laptop with two cards, a card
// whose monitor is plugged into the motherboard): DXUT finds no display modes there and, when no
// adapter has a monitor, says "Could not find any compatible Direct3D devices" (#1). Such an adapter
// is handed the first monitor of another adapter: Windows shows the picture across cards.
static int borrowed;
static HRESULT borrow_output(void *ad, void **out) {
    void *fac = NULL;
    typedef HRESULT (WINAPI *GetParent_t)(void *, REFIID, void **);
    if (FAILED(((GetParent_t)(*(void ***)ad)[6])(ad, &IID_IDXGIFactory, &fac)) || !fac) return DXGI_ERROR_NOT_FOUND;
    HRESULT r = DXGI_ERROR_NOT_FOUND;
    for (UINT j = 0; j < 8 && FAILED(r); j++) {
        void *other = NULL;
        if (FAILED(o_EnumAdapters(fac, j, &other)) || !other) break;
        if (other != ad) {
            r = o_EnumOutputs(other, 0, out);
            if (SUCCEEDED(r) && !borrowed++) {
                char a[200], b[200]; adapter_name(ad, a, sizeof a); adapter_name(other, b, sizeof b);
                hlog("video: %s nao tem monitor; usando o monitor de %s", a, b);
            }
        }
        IUnknown_Release((IUnknown *)other);
    }
    IUnknown_Release((IUnknown *)fac);
    return r;
}
static HRESULT WINAPI h_EnumOutputs(void *ad, UINT i, void **out) {
    HRESULT r = o_EnumOutputs(ad, i, out);
    if (r == DXGI_ERROR_NOT_FOUND && i == 0 && out && o_EnumAdapters && cfg_int("Video", "BorrowMonitor", 1))
        r = borrow_output(ad, out);
    static int said;
    if (said < 16 && i == 0) {
        char a[200]; adapter_name(ad, a, sizeof a);
        hlog("video: placa %s, monitor 0: %s", a, SUCCEEDED(r) ? "sim" : "nenhum"); said++;
    }
    if (SUCCEEDED(r) && out && *out) hook_output(*out);
    return r;
}
static void hook_adapter(void *a) {
    void **vt = *(void ***)a;
    if (vt[7] == (void *)h_EnumOutputs) return;
    o_EnumOutputs = (EnumOutputs_t)vt[7]; put_ptr(&vt[7], (void *)h_EnumOutputs);
}
static HRESULT WINAPI h_EnumAdapters(void *fac, UINT i, void **out) {
    HRESULT r = o_EnumAdapters(fac, i, out);
    if (SUCCEEDED(r) && out && *out) hook_adapter(*out);
    return r;
}
static HRESULT WINAPI h_EnumAdapters1(void *fac, UINT i, void **out) {
    HRESULT r = o_EnumAdapters1(fac, i, out);
    if (SUCCEEDED(r) && out && *out) hook_adapter(*out);
    return r;
}

// Full screen stays a borderless window: the game asking for exclusive full screen is a no-op.
static void sc_windowed(DXGI_SWAP_CHAIN_DESC *d);
static HRESULT WINAPI h_SetFullscreenState(void *sc, BOOL fs, void *target) {
    if (fs && !g_borderless) {
        HRESULT r = o_SetFullscreenState(sc, fs, target);
        if (SUCCEEDED(r)) return r;
        hlog("video: tela cheia exclusiva falhou (0x%08lx); passando para janela sem borda", (unsigned long)r);
        g_borderless = 1;
        cover_monitor();
        return S_OK;
    }
    if (fs) { static int said; if (!said++) hlog("video: pedido de tela cheia exclusiva ignorado (janela sem borda)"); return S_OK; }
    return o_SetFullscreenState(sc, fs, target);
}
// The back buffer stays 1360x768 and DXGI stretches it to the window. DXUT resizes it to the window's
// size on WM_SIZE, but the game keeps drawing a 1360x768 picture in the corner of it (#10).
typedef HRESULT (WINAPI *ResizeBuffers_t)(void *, UINT, UINT, UINT, DXGI_FORMAT, UINT);
static ResizeBuffers_t o_ResizeBuffers;
static HRESULT WINAPI h_ResizeBuffers(void *sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    if (!g_borderless) return o_ResizeBuffers(sc, n, w, h, f, fl);
    return o_ResizeBuffers(sc, n, GAME_W, GAME_H, f, fl);
}
static void hook_swapchain(void *sc) {
    void **vt = *(void ***)sc;
    if (vt[10] == (void *)h_SetFullscreenState) return;
    o_SetFullscreenState = (SetFullscreen_t)vt[10]; put_ptr(&vt[10], (void *)h_SetFullscreenState);
    o_ResizeBuffers = (ResizeBuffers_t)vt[13]; put_ptr(&vt[13], (void *)h_ResizeBuffers);
}
static void sc_windowed(DXGI_SWAP_CHAIN_DESC *d) {
    if (!d) return;
    if (d->OutputWindow) game_wnd = d->OutputWindow;
    if (!g_borderless) {
        hlog("video: swap chain %ux%u %s (tela cheia exclusiva; a placa de video ajusta ao monitor)",
             d->BufferDesc.Width, d->BufferDesc.Height, d->Windowed ? "janela" : "tela cheia");
        return;
    }
    hlog("video: swap chain %ux%u %s %u/%u Hz", d->BufferDesc.Width, d->BufferDesc.Height,
         d->Windowed ? "janela" : "tela cheia", d->BufferDesc.RefreshRate.Numerator, d->BufferDesc.RefreshRate.Denominator);
    if (!d->Windowed) {
        static int said;
        if (!said++) hlog("video: tela cheia sem trocar a resolucao do monitor (%ux%u esticado)",
                          d->BufferDesc.Width, d->BufferDesc.Height);
    }
    d->Windowed = TRUE;
    d->BufferDesc.RefreshRate.Numerator = 0; d->BufferDesc.RefreshRate.Denominator = 0;
    if (d->OutputWindow) game_wnd = d->OutputWindow;
}
static HRESULT WINAPI h_CreateSwapChain(void *fac, IUnknown *dev, DXGI_SWAP_CHAIN_DESC *d, void **out) {
    sc_windowed(d);
    HRESULT r = o_CreateSwapChain(fac, dev, d, out);
    if (FAILED(r) && !g_borderless && d && !d->Windowed) {
        hlog("video: swap chain em tela cheia exclusiva falhou (0x%08lx); passando para janela sem borda", (unsigned long)r);
        g_borderless = 1;
        sc_windowed(d);
        r = o_CreateSwapChain(fac, dev, d, out);
    }
    if (SUCCEEDED(r) && out && *out) { hook_swapchain(*out); cover_monitor(); }
    else hlog("video: CreateSwapChain falhou (0x%08lx)", (unsigned long)r);
    return r;
}
static void hook_factory(void *f, int v1) {
    void **vt = *(void ***)f;
    static int said; if (!said++) hlog("video: fabrica DXGI criada (%s)", v1 ? "DXGI 1.1" : "DXGI 1.0");
    if (vt[7] != (void *)h_EnumAdapters) { o_EnumAdapters = (EnumAdapters_t)vt[7]; put_ptr(&vt[7], (void *)h_EnumAdapters); }
    if (vt[10] != (void *)h_CreateSwapChain) { o_CreateSwapChain = (CreateSwapChain_t)vt[10]; put_ptr(&vt[10], (void *)h_CreateSwapChain); }
    if (v1 && vt[12] != (void *)h_EnumAdapters1) { o_EnumAdapters1 = (EnumAdapters_t)vt[12]; put_ptr(&vt[12], (void *)h_EnumAdapters1); }
}
static HRESULT WINAPI h_CreateDXGIFactory(REFIID iid, void **out) {
    HRESULT r = o_CreateDXGIFactory(iid, out);
    if (SUCCEEDED(r) && out && *out) hook_factory(*out, IsEqualGUID(iid, &IID_IDXGIFactory1));
    return r;
}
static HRESULT WINAPI h_CreateDXGIFactory1(REFIID iid, void **out) {
    HRESULT r = o_CreateDXGIFactory1(iid, out);
    if (SUCCEEDED(r) && out && *out) hook_factory(*out, 1);
    return r;
}
static HRESULT WINAPI h_D3D10CreateDeviceAndSwapChain(void *a, UINT t, HMODULE sw, UINT fl, UINT sdk,
                                                      DXGI_SWAP_CHAIN_DESC *d, void **sc, void **dev) {
    sc_windowed(d);
    HRESULT r = o_D3D10CreateDeviceAndSwapChain(a, t, sw, fl, sdk, d, sc, dev);
    if (FAILED(r) && !g_borderless && d && !d->Windowed) {
        g_borderless = 1; sc_windowed(d);
        r = o_D3D10CreateDeviceAndSwapChain(a, t, sw, fl, sdk, d, sc, dev);
    }
    if (SUCCEEDED(r) && sc && *sc) { hook_swapchain(*sc); cover_monitor(); }
    if (SUCCEEDED(r) && dev && *dev) agdx_hook_d3d10_points(*dev);
    return r;
}
static HRESULT WINAPI h_D3D10CreateDeviceAndSwapChain1(void *a, UINT t, HMODULE sw, UINT fl, UINT lvl, UINT sdk,
                                                       DXGI_SWAP_CHAIN_DESC *d, void **sc, void **dev) {
    sc_windowed(d);
    HRESULT r = o_D3D10CreateDeviceAndSwapChain1(a, t, sw, fl, lvl, sdk, d, sc, dev);
    if (FAILED(r) && !g_borderless && d && !d->Windowed) {
        g_borderless = 1; sc_windowed(d);
        r = o_D3D10CreateDeviceAndSwapChain1(a, t, sw, fl, lvl, sdk, d, sc, dev);
    }
    if (SUCCEEDED(r) && sc && *sc) { hook_swapchain(*sc); cover_monitor(); }
    if (SUCCEEDED(r) && dev && *dev) agdx_hook_d3d10_points(*dev);
    return r;
}

// Diagnostico (#1): o que o Direct3D 10 responde na enumeracao do DXUT, e as placas e monitores.
typedef HRESULT (WINAPI *D3D10Dev_t)(void *, UINT, HMODULE, UINT, UINT, void **);
typedef HRESULT (WINAPI *D3D10Dev1_t)(void *, UINT, HMODULE, UINT, UINT, UINT, void **);
static D3D10Dev_t o_D3D10CreateDevice;
static D3D10Dev1_t o_D3D10CreateDevice1;
// No Direct3D 10 graphics driver (a virtual machine, Remote Desktop, Windows' basic display driver):
// the hardware device can't be made and DXUT says "Could not find any compatible Direct3D devices".
// Then the device is made with WARP, Windows' software renderer (slow, but the game starts).
#define DRV_HARDWARE 0
#define DRV_WARP 5
static int warp_used;
static void warp_note(HRESULT r) {
    if (!warp_used++) hlog("video: placa de video sem Direct3D 10 (0x%08lx); usando WARP, o renderizador de software "
                           "do Windows (lento). Instale o driver da placa de video.", (unsigned long)r);
}
static HRESULT WINAPI h_D3D10CreateDevice(void *a, UINT t, HMODULE sw, UINT fl, UINT sdk, void **dev) {
    HRESULT r = o_D3D10CreateDevice(a, t, sw, fl, sdk, dev);
    static int n; if (n++ < 12) hlog("video: D3D10CreateDevice(tipo %u, flags %x) = 0x%08lx", t, fl, (unsigned long)r);
    if (FAILED(r) && t == DRV_HARDWARE && cfg_int("Video", "WarpFallback", 1)) {
        HRESULT w = o_D3D10CreateDevice(NULL, DRV_WARP, NULL, fl, sdk, dev);
        if (SUCCEEDED(w)) {
            warp_note(r);
            if (dev && *dev) agdx_hook_d3d10_points(*dev);
            return w;
        }
    }
    if (SUCCEEDED(r) && dev && *dev) agdx_hook_d3d10_points(*dev);
    return r;
}
static HRESULT WINAPI h_D3D10CreateDevice1(void *a, UINT t, HMODULE sw, UINT fl, UINT lvl, UINT sdk, void **dev) {
    HRESULT r = o_D3D10CreateDevice1(a, t, sw, fl, lvl, sdk, dev);
    static int n; if (n++ < 12) hlog("video: D3D10CreateDevice1(tipo %u, nivel %x) = 0x%08lx", t, lvl, (unsigned long)r);
    if (FAILED(r) && t == DRV_HARDWARE && cfg_int("Video", "WarpFallback", 1)) {
        HRESULT w = o_D3D10CreateDevice1(NULL, DRV_WARP, NULL, fl, lvl, sdk, dev);
        if (SUCCEEDED(w)) {
            warp_note(r);
            if (dev && *dev) agdx_hook_d3d10_points(*dev);
            return w;
        }
    }
    if (SUCCEEDED(r) && dev && *dev) agdx_hook_d3d10_points(*dev);
    return r;
}
static int (WINAPI *o_MessageBoxW)(HWND, LPCWSTR, LPCWSTR, UINT);
static int WINAPI h_MessageBoxW(HWND w, LPCWSTR text, LPCWSTR cap, UINT fl) {
    hlog("mensagem do jogo: %ls", text ? text : L"");
    return o_MessageBoxW(w, text, cap, fl);
}

static FARPROC (WINAPI *o_GetProcAddress)(HMODULE, LPCSTR);
static FARPROC WINAPI h_GetProcAddress(HMODULE m, LPCSTR name) {
    FARPROC p = o_GetProcAddress(m, name);
    if (!p || !HIWORD(name)) return p;
#define WRAP(fn, T) if (!strcmp(name, #fn)) { if (!o_##fn) o_##fn = (T)p; if ((T)p == o_##fn) return (FARPROC)h_##fn; }
    WRAP(CreateDXGIFactory, CreateFactory_t)
    WRAP(CreateDXGIFactory1, CreateFactory_t)
    WRAP(D3D10CreateDeviceAndSwapChain, D3D10DevSwap_t)
    WRAP(D3D10CreateDeviceAndSwapChain1, D3D10DevSwap1_t)
    WRAP(D3D10CreateDevice, D3D10Dev_t)
    WRAP(D3D10CreateDevice1, D3D10Dev1_t)
    WRAP(D3DX10CreateEffectFromFileA, agdx_effect_a_t)
    WRAP(D3DX10CreateEffectFromFileW, agdx_effect_w_t)
#undef WRAP
    return p;
}

// The borderless window keeps covering the monitor when the game moves or resizes its window.
static BOOL (WINAPI *o_SetWindowPos)(HWND, HWND, int, int, int, int, UINT);
static BOOL WINAPI h_SetWindowPos(HWND w, HWND after, int x, int y, int cx, int cy, UINT fl) {
    if (g_borderless && w && w == game_wnd) {
        if (after == HWND_TOPMOST) after = HWND_NOTOPMOST;    // never always-on-top (#33)
        if (!(fl & SWP_NOSIZE)) {
            RECT r;
            game_rect(MonitorFromWindow(w, MONITOR_DEFAULTTOPRIMARY), &r);
            x = r.left; y = r.top; cx = r.right - r.left; cy = r.bottom - r.top;
            fl &= ~SWP_NOMOVE;
        }
    }
    return o_SetWindowPos(w, after, x, y, cx, cy, fl);
}
// DXUT marks its full-screen window WS_EX_TOPMOST: keep that bit off the borderless window (#33)
static LONG (WINAPI *o_SetWindowLongW)(HWND, int, LONG);
static LONG WINAPI h_SetWindowLongW(HWND w, int i, LONG v) {
    if (g_borderless && w && w == game_wnd && i == GWL_EXSTYLE) v &= ~WS_EX_TOPMOST;
    return o_SetWindowLongW(w, i, v);
}
static LONG (WINAPI *o_SetWindowLongA)(HWND, int, LONG);
static LONG WINAPI h_SetWindowLongA(HWND w, int i, LONG v) {
    if (g_borderless && w && w == game_wnd && i == GWL_EXSTYLE) v &= ~WS_EX_TOPMOST;
    return o_SetWindowLongA(w, i, v);
}

static HRESULT WINAPI h_Direct3DCreate9Ex(UINT sdk, IDirect3D9Ex **out) {
    HRESULT r = o_Direct3DCreate9Ex(sdk, out);
    if (FAILED(r) || !out || !*out) return r;
    void **vt = *(void ***)*out;
    if (vt[6] != (void *)h_ModeCount) {
        o_ModeCount = (ModeCount_t)vt[6];       put_ptr(&vt[6], (void *)h_ModeCount);
        o_EnumModes = (EnumModes_t)vt[7];       put_ptr(&vt[7], (void *)h_EnumModes);
        o_CreateDevice = (CreateDev_t)vt[16];   put_ptr(&vt[16], (void *)h_CreateDevice);
        o_ModeCountEx = (ModeCountEx_t)vt[17];  put_ptr(&vt[17], (void *)h_ModeCountEx);
        o_EnumModesEx = (EnumModesEx_t)vt[18];  put_ptr(&vt[18], (void *)h_EnumModesEx);
        o_CreateDeviceEx = (CreateDevEx_t)vt[20]; put_ptr(&vt[20], (void *)h_CreateDeviceEx);
    }
    return r;
}

static int running_on_wine(void) {
    HMODULE nt = GetModuleHandleA("ntdll.dll");
    return nt && GetProcAddress(nt, "wine_get_version");
}

void video_hooks(HMODULE exe) {
    iat_hook_quiet(exe, "USER32.dll", "MessageBoxW", (void *)h_MessageBoxW, (void **)&o_MessageBoxW);
    char b[16];
    GetPrivateProfileStringA("Video", "Borderless", "auto", b, sizeof b, g_ini);
    int is_auto = !(b[0] >= '0' && b[0] <= '9');
    if (is_auto && running_on_wine()) return;   // Wine / gamescope handle the mode
    g_borderless = is_auto || atoi(b) != 0;
    g_keep_aspect = GetPrivateProfileIntA("Video", "KeepAspect", 1, g_ini) != 0;
    // DPI aware: on a scaled monitor (4K at 200%...) Windows would otherwise draw the game at a
    // fraction of the screen (#10)
    {   HMODULE u = GetModuleHandleA("user32.dll");
        BOOL (WINAPI *ctx)(HANDLE) = u ? (void *)GetProcAddress(u, "SetProcessDpiAwarenessContext") : NULL;
        BOOL (WINAPI *old)(void) = u ? (void *)GetProcAddress(u, "SetProcessDPIAware") : NULL;
        if (!(ctx && (ctx((HANDLE)-4) || ctx((HANDLE)-3))) && old) old();
    }
    int d9 = iat_hook_quiet(exe, "d3d9.dll", "Direct3DCreate9Ex", (void *)h_Direct3DCreate9Ex, (void **)&o_Direct3DCreate9Ex);
    // Direct3D 10: through GetProcAddress (DXUT) and, if the exe imports them, directly
    int gp = iat_hook_quiet(exe, "KERNEL32.dll", "GetProcAddress", (void *)h_GetProcAddress, (void **)&o_GetProcAddress);
    iat_hook_quiet(exe, "dxgi.dll", "CreateDXGIFactory", (void *)h_CreateDXGIFactory, (void **)&o_CreateDXGIFactory);
    iat_hook_quiet(exe, "dxgi.dll", "CreateDXGIFactory1", (void *)h_CreateDXGIFactory1, (void **)&o_CreateDXGIFactory1);
    iat_hook_quiet(exe, "d3d10.dll", "D3D10CreateDeviceAndSwapChain", (void *)h_D3D10CreateDeviceAndSwapChain,
                   (void **)&o_D3D10CreateDeviceAndSwapChain);
    iat_hook_quiet(exe, "d3d10_1.dll", "D3D10CreateDeviceAndSwapChain1", (void *)h_D3D10CreateDeviceAndSwapChain1,
                   (void **)&o_D3D10CreateDeviceAndSwapChain1);
    iat_hook_quiet(exe, "d3d10.dll", "D3D10CreateDevice", (void *)h_D3D10CreateDevice,
                   (void **)&o_D3D10CreateDevice);
    iat_hook_quiet(exe, "d3d10_1.dll", "D3D10CreateDevice1", (void *)h_D3D10CreateDevice1,
                   (void **)&o_D3D10CreateDevice1);
    iat_hook_quiet(exe, "d3dx10_43.dll", "D3DX10CreateEffectFromFileA",
                   (void *)h_D3DX10CreateEffectFromFileA, (void **)&o_D3DX10CreateEffectFromFileA);
    iat_hook_quiet(exe, "d3dx10_43.dll", "D3DX10CreateEffectFromFileW",
                   (void *)h_D3DX10CreateEffectFromFileW, (void **)&o_D3DX10CreateEffectFromFileW);
    iat_hook_quiet(exe, "USER32.dll", "SetWindowPos", (void *)h_SetWindowPos, (void **)&o_SetWindowPos);
    iat_hook_quiet(exe, "USER32.dll", "SetWindowLongW", (void *)h_SetWindowLongW, (void **)&o_SetWindowLongW);
    iat_hook_quiet(exe, "USER32.dll", "SetWindowLongA", (void *)h_SetWindowLongA, (void **)&o_SetWindowLongA);
    hlog("video: modo 1360x768 garantido, %s (Direct3D 9 %s, Direct3D 10 %s)",
         g_borderless ? "tela cheia em janela sem borda" : "tela cheia exclusiva",
         d9 ? "sim" : "nao importado", gp ? "sim" : "GetProcAddress nao importado");
}
