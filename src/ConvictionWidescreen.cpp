// ConvictionWidescreen - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe
// retail 1.04 and Ubisoft Connect 2015; addresses in comments are retail).
// HUD, PiP, cutscenes and videos for any screen shape (16:9, 16:10, 21:9, 32:9, 4:3). View only: nothing here
// touches the co-op simulation. Design and addresses in notes\widescreen.md.
//
//   HUD box     the device's multi-monitor HUD rect (+0x110 on, +0x114 rect) becomes a centred 16:9 box, so the
//               3D view fills the screen and Flash keeps a 16:9 stage. Triple-screen INI fields are neutralised,
//               fullscreen no longer boxes the backbuffer to the desktop aspect (0x46E582), the PiP viewport is
//               not squeezed by the generic remap (0x789E1A) but laid out by us inside the HUD area.
//   HUD spread  HUD movies get a full-screen GViewport; _root is scaled back so the stage still maps to the box,
//               then edge clips move out to the HudAspect area and full-screen effects are stretched.
//   FOV         0x87C271: Hor+ below 16:9 too; cutscenes below 16:9 keep 16:9 framing (letterbox).
//   Bars        LeadD3DRender Flash pass (+0x2620): clears letter/pillarbox bars during cutscenes, and the pass
//               is no longer clipped to the HUD rect.
//   Videos      boot/loading videos (0x411B5D) and in-game videos (LeadD3DRender +0x3E5A) keep their aspect.
//
// Steps aside when another installed mod does widescreen. In split screen (two viewports) the HUD box is
// switched off and FOV / bars / HUD spread pass through, so the split layout stays the game's own.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <share.h>
#define SCC_LOG_LOCK
#include "scc.h"

using scc::g_log;
using scc::g_logLock;
using scc::g_ini;
using scc::OpenLog;
using scc::Log;
using scc::IniTime;
using scc::CheckBytes;
using scc::WriteCodeAtomic;
using scc::PatchSlot;
using scc::WaitModuleReady;

namespace {

// ---------------------------------------------------------------------------------------------
// Addresses (retail 1.04, Ubisoft Connect 2015; 0 on any other build). Struct offsets and the
// LeadD3DRender RVAs are the same in both builds.
// ---------------------------------------------------------------------------------------------
using scc::VA;
const DWORD FN_GetEngine = VA(0x00792C63, 0x00792ECC);
const DWORD G_Device = VA(0x014291C8, 0x0142A288);           // UD3DRenderDevice*
const DWORD CALL_SetupMM = VA(0x0046ED4D, 0x0046F301), FN_SetupMM = VA(0x0046E1DF, 0x0046E78E);
const DWORD SITE_FsAspect = VA(0x0046E582, 0x0046EB31);      // jz in the fullscreen aspect setup 0x46E571
const DWORD CALL_Fov = VA(0x0087C271, 0x0087C16B), FN_Fov = VA(0x0087B6B6, 0x0087B5B0);
const DWORD CALL_PipRemap = VA(0x00789E1A, 0x0078A0E0), FN_IsMultiMon = VA(0x00787857, 0x00787B67);
const DWORD VT_PipHidden = VA(0x010A9A18, 0x010A9A70), FN_PipHidden = VA(0x0076BF34, 0x0076C288);
const DWORD VT_PipShown = VA(0x010A9A1C, 0x010A9A74), FN_PipShown = VA(0x0076C0D3, 0x0076C427);
const DWORD CALL_VpLoop = VA(0x00858F12, 0x0085917F), CALL_VpOne = VA(0x00858FB8, 0x00859225);
const DWORD FN_GViewport = VA(0x00858264, 0x008584DA);
const DWORD FN_FlashLock = VA(0x0085830D, 0x00858583), FN_FlashUnlock = VA(0x00858342, 0x008585B8);
const DWORD CALL_CamStep = VA(0x005BA5A4, 0x005BA763), FN_CamStep = VA(0x005B32D0, 0x005B3484);
const DWORD CALL_BootDraw = VA(0x00411B5D, 0x00411F3D), FN_BootDraw = VA(0x004117DC, 0x00411BBC);
// Checked bytes that hold a global's address (fullscreen aspect setup; boot video caller)
const bool kRetail = scc::GameBuild() == scc::BUILD_RETAIL;
const char* const HEX_FsAspect = kRetail ? "74 73 39 3D 7C 21 3A 01 F3 0F 2A 86" : "74 73 39 3D 3C 32 3A 01 F3 0F 2A 86";
const char* const HEX_BootCall = kRetail ? "FF 35 90 3D 38 01 E8" : "FF 35 10 4E 38 01 E8";

constexpr DWORD RVA_FlashClip = 0x2620;          // cmp byte [eax+1F8h],bl ; je +2Eh
constexpr DWORD RVA_VideoDraw = 0x3E5A;

// Device
constexpr DWORD D_W = 0xD4, D_H = 0xD8, D_ForceMM = 0x104, D_MinTriple = 0x108, D_Eyefinity = 0x10C;
constexpr DWORD D_MM = 0x110, D_RX = 0x114, D_RY = 0x118, D_RW = 0x11C, D_RH = 0x120;
// Engine / viewport
constexpr DWORD E_Client = 0x44, E_FlashMgr = 0x58, E_Flags = 0x1FC, E_Vp2 = 0x210;
constexpr DWORD VF_ClientVp = 0x94;
constexpr DWORD VP_W = 0xD8, VP_H = 0xDC, VP_X = 0xE8, VP_Y = 0xEC;
// PiP (UEPLGameplayManager)
constexpr DWORD PIP_Vp = 0x4BC, PIP_Slide = 0x4D0, PIP_H = 0x4D4, PIP_Y = 0x4D8, PIP_X = 0x4DC;
// Flash movie (game wrapper) / GFxMovieView
constexpr DWORD MV_Path = 0x04, MV_Desc = 0x20, MV_View = 0x28;
constexpr DWORD GFX_SetVar = 0x2C, GFX_GetVar = 0x30;

constexpr float k169 = 16.0f / 9.0f;

// ---------------------------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------------------------
inline DWORD U32(const void* p, DWORD off) { return *reinterpret_cast<const DWORD*>(static_cast<const BYTE*>(p) + off); }
inline int I32(const void* p, DWORD off) { return *reinterpret_cast<const int*>(static_cast<const BYTE*>(p) + off); }
inline BYTE* PTR(const void* p, DWORD off) { return reinterpret_cast<BYTE*>(U32(p, off)); }
inline DWORD& R32(void* p, DWORD off) { return *reinterpret_cast<DWORD*>(static_cast<BYTE*>(p) + off); }
inline float& RF(void* p, DWORD off) { return *reinterpret_cast<float*>(static_cast<BYTE*>(p) + off); }
inline void* VF(const void* obj, DWORD off) { return reinterpret_cast<void*>(U32(PTR(obj, 0), off)); }
DWORD CallTarget(DWORD site) { return site + 5 + *reinterpret_cast<int*>(site + 1); }
bool CallIs(DWORD site, DWORD target) { return *reinterpret_cast<BYTE*>(site) == 0xE8 && CallTarget(site) == target; }

bool RedirectCall(DWORD site, const void* fn) {
    BYTE b[5] = {0xE8};
    *reinterpret_cast<DWORD*>(b + 1) = reinterpret_cast<DWORD>(fn) - (site + 5);
    return WriteCodeAtomic(site, b, 5);
}

bool ExeOk() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) return false;
    return scc::GameBuild() != scc::BUILD_UNKNOWN;
}

float Clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

// ---------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------
char g_dir[MAX_PATH];
FILETIME g_iniTime{};

struct Settings {
    float hudAspect = 0.f;  // 0 = whole screen
    bool stretch = true;    // full-screen effects cover the screen
    bool horPlus = true;    // below 16:9 keep the vertical FOV
    int borders = 3;        // 1 letterbox below 16:9, 2 pillarbox above
    bool videoFit = true;
};
volatile Settings g_s;

float ParseAspect(const char* v) {
    if (!*v || !_stricmp(v, "Auto")) return 0.f;
    const char* c = strchr(v, ':');
    float a = c ? static_cast<float>(atof(v) / (atof(c + 1) > 0 ? atof(c + 1) : 1.0)) : static_cast<float>(atof(v));
    return a > 0.f ? Clampf(a, 4.0f / 3.0f, 32.0f / 9.0f) : 0.f;
}

void LoadSettings(const char* why) {
    char b[32];
    GetPrivateProfileStringA("Widescreen", "HudAspect", "Auto", b, sizeof(b), g_ini);
    scc::Trim(b);
    g_s.hudAspect = ParseAspect(b);
    g_s.stretch = GetPrivateProfileIntA("Widescreen", "StretchEffects", 1, g_ini) != 0;
    g_s.horPlus = GetPrivateProfileIntA("Widescreen", "HorPlus", 1, g_ini) != 0;
    g_s.borders = GetPrivateProfileIntA("Widescreen", "CutsceneBorders", 3, g_ini) & 3;
    g_s.videoFit = GetPrivateProfileIntA("Widescreen", "VideoFit", 1, g_ini) != 0;
    Log("Settings (%s): HudAspect=%s (%.3f) StretchEffects=%d HorPlus=%d CutsceneBorders=%d VideoFit=%d", why, b,
        g_s.hudAspect, g_s.stretch, g_s.horPlus, g_s.borders, g_s.videoFit);
}

// ---------------------------------------------------------------------------------------------
// Shared view state
// ---------------------------------------------------------------------------------------------
volatile bool g_split = false;       // two viewports or the split URL flag
volatile DWORD g_cineTick = 0;       // last tick a cinematic camera was seen
volatile bool g_setupSeen = false;   // our SetupMM ran (the device rect is ours to keep)

BYTE* Engine() { return reinterpret_cast<BYTE* (__cdecl*)()>(FN_GetEngine)(); }
BYTE* Device() { return *reinterpret_cast<BYTE**>(G_Device); }

void UpdateSplit() {
    __try {
        BYTE* e = Engine();
        g_split = e && (U32(e, E_Vp2) != 0 || (U32(e, E_Flags) & 0x100) != 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool CineActive() { return g_cineTick && GetTickCount() - g_cineTick < 250; }

struct Rect {
    int x, y, w, h;
};

// Centred box of aspect a inside w x h.
Rect Box(int w, int h, float a) {
    Rect r{0, 0, w, h};
    if (w <= 0 || h <= 0) return r;
    if (static_cast<float>(w) / h > a) r.w = static_cast<int>(h * a + 0.5f);
    else r.h = static_cast<int>(w / a + 0.5f);
    r.x = (w - r.w) / 2;
    r.y = (h - r.h) / 2;
    return r;
}

// The area edge HUD clips and the PiP move to.
Rect SafeRect(int w, int h) {
    float a = g_s.hudAspect;
    return a > 0.f ? Box(w, h, a) : Rect{0, 0, w, h};
}

// ---------------------------------------------------------------------------------------------
// HUD box (device multi-monitor rect)
// ---------------------------------------------------------------------------------------------
void SetDeviceRect(BYTE* d) {
    int w = I32(d, D_W), h = I32(d, D_H);
    if (w <= 0 || h <= 0) return;
    Rect r = g_split ? Rect{0, 0, w, h} : Box(w, h, k169);
    DWORD mm = g_split ? 0u : 1u;
    if (U32(d, D_MM) != mm || I32(d, D_RX) != r.x || I32(d, D_RY) != r.y || I32(d, D_RW) != r.w || I32(d, D_RH) != r.h) {
        R32(d, D_MM) = mm;
        R32(d, D_RX) = static_cast<DWORD>(r.x);
        R32(d, D_RY) = static_cast<DWORD>(r.y);
        R32(d, D_RW) = static_cast<DWORD>(r.w);
        R32(d, D_RH) = static_cast<DWORD>(r.h);
        Log("HUD rect: %dx%d -> %s %d,%d %dx%d", w, h, mm ? "box" : "off (split)", r.x, r.y, r.w, r.h);
    }
}

using ThisFn = void(__fastcall*)(void*, void*);

// SetRes -> multi-monitor setup (thiscall(device)).
void __fastcall Hook_SetupMM(BYTE* d, void* edx) {
    R32(d, D_ForceMM) = 0;
    RF(d, D_MinTriple) = 99.0f;
    R32(d, D_Eyefinity) = 0;
    reinterpret_cast<ThisFn>(FN_SetupMM)(d, edx);
    __try {
        UpdateSplit();
        g_setupSeen = true;
        SetDeviceRect(d);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("SetupMM faulted (%08lX)", GetExceptionCode());
    }
}

// ---------------------------------------------------------------------------------------------
// FOV (projection call 0x87C271: float cdecl(angle, w, h), 16:9 horizontal degrees in, degrees out)
// ---------------------------------------------------------------------------------------------
using FovFn = float(__cdecl*)(float, int, int);

float __cdecl Hook_Fov(float a, int w, int h) {
    if (h <= 0 || w <= 0 || g_split) return reinterpret_cast<FovFn>(FN_Fov)(a, w, h);
    float aspect = static_cast<float>(w) / h;
    if (aspect > k169) return reinterpret_cast<FovFn>(FN_Fov)(a, w, h);  // native Hor+
    if (CineActive() && (g_s.borders & 1)) return a;                       // 16:9 framing, letterboxed
    if (!g_s.horPlus) return a;                                            // vanilla
    const double d2r = 3.14159265358979323846 / 360.0;
    return static_cast<float>(atan(tan(a * d2r) * 0.5625 * aspect) / d2r);
}

// The caller reads EAX again after the call (the game's function leaves it alone): keep it.
__declspec(naked) void Thunk_Fov() {
    __asm {
        push eax
        push dword ptr [esp + 16]
        push dword ptr [esp + 16]
        push dword ptr [esp + 16]
        call Hook_Fov
        add esp, 12
        pop eax
        ret
    }
}

// ---------------------------------------------------------------------------------------------
// Cinematic camera (camera mode step, thiscall(camera)); camera+0x28 = mode entity, +8 type (7 = cinematic)
// ---------------------------------------------------------------------------------------------
void __fastcall Hook_CamStep(BYTE* cam, void* edx) {
    reinterpret_cast<ThisFn>(FN_CamStep)(cam, edx);
    __try {
        BYTE* ent = PTR(cam, 0x28);
        if (ent && I32(ent, 8) == 7) g_cineTick = GetTickCount() | 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// ---------------------------------------------------------------------------------------------
// PiP (sticky-cam / camera remote): native layout is relative to the whole viewport; move it into the HUD area
// ---------------------------------------------------------------------------------------------
void PipRemap(BYTE* m, bool shown) {
    if (g_split) return;
    __try {
        BYTE* e = Engine();
        BYTE* cl = e ? PTR(e, E_Client) : nullptr;
        BYTE* vp1 = cl ? reinterpret_cast<BYTE* (__fastcall*)(void*, void*)>(VF(cl, VF_ClientVp))(cl, nullptr) : nullptr;
        BYTE* pv = PTR(m, PIP_Vp);
        if (!vp1 || !pv) return;
        int W = I32(vp1, VP_W), H = I32(vp1, VP_H);
        if (W <= 0 || H <= 0) return;
        Rect t = SafeRect(W, H);
        float sx = static_cast<float>(t.w) / W, sy = static_cast<float>(t.h) / H;
        float w = (RF(m, PIP_Slide) - 4.0f) * sx;  // the setup adds 4 px to the width for the slide distance
        float x = t.x + RF(m, PIP_X) * sx;
        float y = t.y + RF(m, PIP_Y) * sy;
        float h = RF(m, PIP_H) * sy;
        RF(m, PIP_X) = x;
        RF(m, PIP_Y) = y;
        RF(m, PIP_H) = h;
        RF(m, PIP_Slide) = w + 4.0f;
        R32(pv, VP_W) = static_cast<DWORD>(static_cast<int>(w));
        R32(pv, VP_H) = static_cast<DWORD>(static_cast<int>(h));
        R32(pv, VP_Y) = static_cast<DWORD>(static_cast<int>(y));
        R32(pv, VP_X) = static_cast<DWORD>(static_cast<int>(shown ? x : -w));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("PiP layout faulted (%08lX)", GetExceptionCode());
    }
}

void __fastcall Hook_PipHidden(BYTE* m, void* edx) {
    reinterpret_cast<ThisFn>(FN_PipHidden)(m, edx);
    PipRemap(m, false);
}

void __fastcall Hook_PipShown(BYTE* m, void* edx) {
    reinterpret_cast<ThisFn>(FN_PipShown)(m, edx);
    PipRemap(m, true);
}

// ---------------------------------------------------------------------------------------------
// HUD spread (Flash variables)
// ---------------------------------------------------------------------------------------------
struct GVal {
    DWORD type;  // 3 = number; 0x13 asks GetVariable to convert to a number
    DWORD pad;
    double num;
};
using GetVarFn = bool(__fastcall*)(void* view, void*, GVal* out, const char* path);
using SetVarFn = bool(__fastcall*)(void* view, void*, const char* path, const GVal* v, int how);

struct Clip {
    const char* name;  // under _root
    signed char ax, ay;  // -1 left/top, 0 centre, 1 right/bottom
    bool stretch;      // full-screen effect: scaled to cover the screen
};
const Clip kClips[] = {
    {"", 0, 0, false},  // _root itself: maps the stage back onto the 16:9 box
    {"HUDBar", 1, 1, false},
    {"CosteReload", 1, 1, false},
    {"HUD_GameMessage", 1, 0, false},
    {"Challenge", 1, 0, false},
    {"CoopObjectives", 1, 0, false},
    {"EMPHealthObjectives", 1, 0, false},
    {"InstructionMessage", -1, 0, false},
    {"CameraInformation", -1, -1, false},
    {"HudTimer", 0, -1, false},
    {"GodModeFeedback", 0, -1, false},
    {"PiP_Bar", -1, -1, false},  // follows the PiP, which sits in the top-left of the HUD area
    {"HunterMod.HunterStatus", 1, -1, false},
    {"LastStandMod.HunterStatus", 1, -1, false},
    {"HudSubtitle", 0, 1, false},
    {"BlackFlash", 0, 0, true},
    {"SuppressionHalo", 0, 0, true},
    {"HealthFeedback", 0, 0, true},
};
constexpr int kNumClips = sizeof(kClips) / sizeof(kClips[0]);
const char* const kProps[4] = {"_x", "_y", "_xscale", "_yscale"};

struct PropState {
    double orig, wrote;
    bool have;
};
struct MovieState {
    BYTE* movie;
    bool active;
    PropState p[kNumClips][4];
};
MovieState g_movies[4];

// Our value is gone (the game set a new one): take the game's as the new original.
bool Track(void* view, const char* path, PropState& st) {
    GVal v{0x13, 0, 0.0};
    if (!reinterpret_cast<GetVarFn>(VF(view, GFX_GetVar))(view, nullptr, &v, path) || (v.type & 0x0F) != 3) {
        st.have = false;
        return false;
    }
    if (!st.have || fabs(v.num - st.wrote) > 0.01) {
        st.orig = v.num;
        st.wrote = v.num;
        st.have = true;
    }
    return true;
}

void Put(void* view, const char* path, PropState& st, double val) {
    if (fabs(val - st.wrote) < 0.001) return;
    GVal v{3, 0, val};
    reinterpret_cast<SetVarFn>(VF(view, GFX_SetVar))(view, nullptr, path, &v, 1);
    st.wrote = val;
}

void PropPath(char* out, size_t n, const Clip& c, int prop) {
    if (c.name[0]) snprintf(out, n, "_root.%s.%s", c.name, kProps[prop]);
    else snprintf(out, n, "_root.%s", kProps[prop]);
}

bool IsHudMovie(const BYTE* movie) {
    const char* p = reinterpret_cast<const char*>(U32(movie, MV_Path));
    if (!p) return false;
    char low[128];
    size_t i = 0;
    for (; p[i] && i < sizeof(low) - 1; ++i) low[i] = static_cast<char>(tolower(static_cast<unsigned char>(p[i])));
    low[i] = 0;
    return (strstr(low, "hud_single") || strstr(low, "hud_multi")) && !strstr(low, "split");
}

bool IsMenuReset(const BYTE* movie) {
    const char* p = reinterpret_cast<const char*>(U32(movie, MV_Path));
    return p && (strstr(p, "3d_sp_pause") || strstr(p, "3d_mainmenu_1024"));
}

MovieState* StateFor(BYTE* movie) {
    for (MovieState& m : g_movies)
        if (m.movie == movie) return &m;
    for (MovieState& m : g_movies)
        if (!m.movie) {
            memset(&m, 0, sizeof(m));
            m.movie = movie;
            return &m;
        }
    memset(&g_movies[0], 0, sizeof(g_movies[0]));  // more HUD movies than slots: reuse the first
    g_movies[0].movie = movie;
    return &g_movies[0];
}

// GViewport fields: BufferWidth, BufferHeight, Left, Top, Width, Height, scissor x4, scale, aspect, flags.
struct GViewport {
    int bw, bh, left, top, width, height;
};

// Puts every tracked value back (spread switched off).
void Restore(void* view, MovieState& ms) {
    char path[96];
    for (int c = 0; c < kNumClips; ++c)
        for (int p = 0; p < 4; ++p)
            if (ms.p[c][p].have) {
                PropPath(path, sizeof(path), kClips[c], p);
                if (Track(view, path, ms.p[c][p])) Put(view, path, ms.p[c][p], ms.p[c][p].orig);
            }
    ms.active = false;
}

void Spread(BYTE* movie, GViewport* vp) {
    void* view = PTR(movie, MV_View);
    BYTE* desc = PTR(movie, MV_Desc);
    if (!view || !desc) return;
    double SW = I32(desc, 8), SH = I32(desc, 0xC);
    if (SW <= 0 || SH <= 0 || vp->width <= 0 || vp->height <= 0 || vp->bw <= 0 || vp->bh <= 0) return;
    MovieState& ms = *StateFor(movie);

    // Stage pixels per root unit and the safe area in root units.
    double L = vp->left, T = vp->top, w = vp->width, h = vp->height, BW = vp->bw, BH = vp->bh;
    Rect s = SafeRect(vp->bw, vp->bh);
    double exl = (s.x - L) * SW / w, exr = (s.x + s.w - L) * SW / w - SW;
    double eyt = (s.y - T) * SH / h, eyb = (s.y + s.h - T) * SH / h - SH;
    bool want = !g_split && (g_s.stretch || fabs(exl) > 0.5 || fabs(exr) > 0.5 || fabs(eyt) > 0.5 || fabs(eyb) > 0.5) &&
                (fabs(w - BW) > 0.5 || fabs(h - BH) > 0.5 || g_s.hudAspect > 0.f);
    char path[96];
    PropPath(path, sizeof(path), kClips[0], 0);
    if (!want || !Track(view, path, ms.p[0][0])) {  // no _root: never stretch the viewport
        if (ms.active) Restore(view, ms);
        return;
    }
    // Full-screen viewport (ExactFit); _root scaled so root units still land on the old box.
    vp->left = vp->top = 0;
    vp->width = vp->bw;
    vp->height = vp->bh;
    double cx = w / BW, cy = h / BH, dx = L * SW / BW, dy = T * SH / BH;
    double kx = BW / w, ky = BH / h;
    double mx = (BW / 2 - L) * SW / w, my = (BH / 2 - T) * SH / h;  // screen centre in root units
    for (int c = 0; c < kNumClips; ++c) {
        const Clip& k = kClips[c];
        if (k.stretch && !g_s.stretch) {
            for (int p = 0; p < 4; ++p)
                if (ms.p[c][p].have) {
                    PropPath(path, sizeof(path), k, p);
                    if (Track(view, path, ms.p[c][p])) Put(view, path, ms.p[c][p], ms.p[c][p].orig);
                }
            continue;
        }
        int props = (c == 0 || k.stretch) ? 4 : 2;
        for (int p = 0; p < props; ++p) {
            PropPath(path, sizeof(path), k, p);
            PropState& st = ms.p[c][p];
            if (!Track(view, path, st)) {
                if (p == 0) break;  // no such clip in this movie
                continue;
            }
            double o = st.orig, v = o;
            if (c == 0) {
                v = p == 0 ? dx + o * cx : p == 1 ? dy + o * cy : p == 2 ? o * cx : o * cy;
            } else if (k.stretch) {
                v = p == 0 ? mx + (o - SW / 2) * kx : p == 1 ? my + (o - SH / 2) * ky : p == 2 ? o * kx : o * ky;
            } else if (p == 0) {
                v = o + (k.ax < 0 ? exl : k.ax > 0 ? exr : 0.0);
            } else {
                v = o + (k.ay < 0 ? eyt : k.ay > 0 ? eyb : 0.0);
            }
            Put(view, path, st, v);
        }
    }
    ms.active = true;
}

// GViewport ctor at the two SetViewport sites (thiscall, 7 args, edi = movie). The naked stubs run the
// next hook in the chain (or the ctor) with edi intact, then this.
BYTE* g_curMovie = nullptr;

void __cdecl AfterViewport(GViewport* vp) {
    BYTE* movie = g_curMovie;
    __try {
        UpdateSplit();
        if (g_setupSeen)
            if (BYTE* d = Device()) SetDeviceRect(d);
        if (!movie) return;
        if (IsMenuReset(movie)) g_cineTick = 0;
        if (!IsHudMovie(movie)) return;
        BYTE* e = Engine();
        BYTE* mgr = e ? PTR(e, E_FlashMgr) : nullptr;
        if (mgr) reinterpret_cast<int(__fastcall*)(void*, void*, int)>(FN_FlashLock)(mgr, nullptr, 1);
        Spread(movie, vp);
        if (mgr) reinterpret_cast<ThisFn>(FN_FlashUnlock)(mgr, nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("HUD spread faulted (%08lX)", GetExceptionCode());
    }
}

}  // namespace

static void* s_nextVpLoop = reinterpret_cast<void*>(FN_GViewport);
static void* s_nextVpOne = reinterpret_cast<void*>(FN_GViewport);
static void* s_afterViewport = reinterpret_cast<void*>(&AfterViewport);

#define VIEWPORT_STUB(name, next)                                         \
    __declspec(naked) static void name() {                                \
        __asm { push ecx }                                                \
        __asm { push dword ptr [esp + 0x20] }                             \
        __asm { push dword ptr [esp + 0x20] }                             \
        __asm { push dword ptr [esp + 0x20] }                             \
        __asm { push dword ptr [esp + 0x20] }                             \
        __asm { push dword ptr [esp + 0x20] }                             \
        __asm { push dword ptr [esp + 0x20] }                             \
        __asm { push dword ptr [esp + 0x20] }                             \
        __asm { call dword ptr [next] }                                   \
        __asm { mov g_curMovie, edi }                                     \
        __asm { call dword ptr [s_afterViewport] }                        \
        __asm { pop eax }                                                 \
        __asm { ret 0x1C }                                                \
    }
VIEWPORT_STUB(Stub_VpLoop, s_nextVpLoop)
VIEWPORT_STUB(Stub_VpOne, s_nextVpOne)
#undef VIEWPORT_STUB

namespace {

// ---------------------------------------------------------------------------------------------
// Boot / loading videos (cdecl(dev, a2, videoW, videoH, x, y, sx, sy, 1.0, 0)): fit to the whole screen
// ---------------------------------------------------------------------------------------------
using BootFn = void(__cdecl*)(void*, DWORD, int, int, float, float, float, float, float, DWORD);

void __cdecl Hook_BootDraw(void* dev, DWORD a2, int vw, int vh, float x, float y, float sx, float sy, float one, DWORD z) {
    __try {
        BYTE* d = Device();
        int W = d ? I32(d, D_W) : 0, H = d ? I32(d, D_H) : 0;
        if (g_s.videoFit && vw > 0 && vh > 0 && W > 0 && H > 0) {
            float s = static_cast<float>(W) / vw < static_cast<float>(H) / vh ? static_cast<float>(W) / vw
                                                                             : static_cast<float>(H) / vh;
            x = (W - vw * s) * 0.5f;
            y = (H - vh * s) * 0.5f;
            sx = sy = s;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    reinterpret_cast<BootFn>(FN_BootDraw)(dev, a2, vw, vh, x, y, sx, sy, one, z);
}

// ---------------------------------------------------------------------------------------------
// LeadD3DRender: Flash pass (bars, no HUD-rect clip) and in-game video quad
// ---------------------------------------------------------------------------------------------
struct D3DVP {
    DWORD x, y, w, h;
    float zmin, zmax;
};
struct D3DRect {
    LONG x1, y1, x2, y2;
};
constexpr DWORD DV_GetRT = 0x98, DV_Clear = 0xAC, DV_SetVP = 0xBC, DV_GetVP = 0xC0, SF_GetDesc = 0x30, UN_Release = 0x08;

// Runs on the render thread right before the Flash pass, after the 3D frame.
void __stdcall BarsClear(void* dev) {
    int bits = g_s.borders;
    if (!dev || !bits || g_split || !CineActive()) return;
    __try {
        void* rt = nullptr;
        if (reinterpret_cast<HRESULT(__stdcall*)(void*, DWORD, void**)>(VF(dev, DV_GetRT))(dev, 0, &rt) < 0 || !rt) return;
        DWORD desc[8] = {};
        HRESULT hr = reinterpret_cast<HRESULT(__stdcall*)(void*, DWORD*)>(VF(rt, SF_GetDesc))(rt, desc);
        reinterpret_cast<ULONG(__stdcall*)(void*)>(VF(rt, UN_Release))(rt);
        LONG W = static_cast<LONG>(desc[6]), H = static_cast<LONG>(desc[7]);
        if (hr < 0 || W <= 0 || H <= 0) return;
        D3DRect r[2];
        float a = static_cast<float>(W) / H;
        if (a < k169 - 0.01f && (bits & 1)) {
            LONG b = (H - static_cast<LONG>(W * 9 / 16)) / 2;
            r[0] = {0, 0, W, b};
            r[1] = {0, H - b, W, H};
        } else if (a > k169 + 0.01f && (bits & 2)) {
            LONG b = (W - static_cast<LONG>(H * 16 / 9)) / 2;
            r[0] = {0, 0, b, H};
            r[1] = {W - b, 0, W, H};
        } else {
            return;
        }
        D3DVP old{}, full{0, 0, static_cast<DWORD>(W), static_cast<DWORD>(H), 0.f, 1.f};
        reinterpret_cast<HRESULT(__stdcall*)(void*, D3DVP*)>(VF(dev, DV_GetVP))(dev, &old);
        reinterpret_cast<HRESULT(__stdcall*)(void*, const D3DVP*)>(VF(dev, DV_SetVP))(dev, &full);
        reinterpret_cast<HRESULT(__stdcall*)(void*, DWORD, const D3DRect*, DWORD, DWORD, float, DWORD)>(VF(dev, DV_Clear))(
            dev, 2, r, 1 /*TARGET*/, 0xFF000000, 1.f, 0);
        reinterpret_cast<HRESULT(__stdcall*)(void*, const D3DVP*)>(VF(dev, DV_SetVP))(dev, &old);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

}  // namespace

static void* s_barsClear = reinterpret_cast<void*>(&BarsClear);

// Replaces "cmp byte [eax+1F8h],bl / je" at +0x2620: esi = device holder; continues past the HUD-rect clip.
__declspec(naked) static void Stub_FlashPass() {
    __asm {
        pushad
        pushfd
        mov eax, [esi]
        push eax
        call dword ptr [s_barsClear]
        popfd
        popad
        ret
    }
}

namespace {

using VideoFn = void(__fastcall*)(BYTE*, void*, float*);
VideoFn g_videoTramp = nullptr;

// D3DVideoRenderer draw (thiscall(renderer, float* quad)): quad[0..3] = l, t, r, b in clip space, quad[5] = target.
void __fastcall Hook_VideoDraw(BYTE* r, void* edx, float* q) {
    float save[4];
    bool fit = false;
    __try {
        BYTE* d = Device();
        int W = d ? I32(d, D_W) : 0, H = d ? I32(d, D_H) : 0;
        int vw = I32(r, 0x1C), vh = I32(r, 0x20);
        if (g_s.videoFit && q && U32(q, 0x14) == 0 && W > 0 && H > 0 && vw > 0 && vh > 0) {
            float pw = fabsf(q[2] - q[0]) * 0.5f * W, ph = fabsf(q[1] - q[3]) * 0.5f * H;
            float va = static_cast<float>(vw) / vh;
            if (pw > 0.f && ph > 0.f && fabsf(pw / ph - va) > 0.01f) {
                memcpy(save, q, sizeof(save));
                fit = true;
                if (pw / ph > va) {
                    float c = (q[0] + q[2]) * 0.5f, k = va * ph / pw;
                    q[0] = c + (q[0] - c) * k;
                    q[2] = c + (q[2] - c) * k;
                } else {
                    float c = (q[1] + q[3]) * 0.5f, k = pw / (va * ph);
                    q[1] = c + (q[1] - c) * k;
                    q[3] = c + (q[3] - c) * k;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_videoTramp(r, edx, q);
    if (fit) memcpy(q, save, sizeof(save));
}

bool InstallRender(HMODULE m) {
    BYTE* base = reinterpret_cast<BYTE*>(m);
    int rb = scc::RenderBuild(m);
    if (!rb) {
        Log("LeadD3DRender.dll is an unknown build; Flash pass and in-game videos left alone");
        return false;
    }
    Log("LeadD3DRender.dll: %s", scc::BuildName(rb));
    DWORD b = reinterpret_cast<DWORD>(base);
    bool any = false;

    DWORD clip = b + RVA_FlashClip;
    if (CheckBytes(clip, "38 98 F8 01 00 00 74 2E D9 E8")) {
        BYTE code[8] = {0xE8, 0, 0, 0, 0, 0xEB, 0x2F, 0x90};  // call stub ; jmp +0x2656
        *reinterpret_cast<DWORD*>(code + 1) = reinterpret_cast<DWORD>(&Stub_FlashPass) - (clip + 5);
        if (WriteCodeAtomic(clip, code, sizeof(code))) {
            Log("Flash pass hooked at LeadD3DRender+0x%lX (full viewport, cutscene bars)", RVA_FlashClip);
            any = true;
        }
    } else {
        Log("Unexpected bytes at LeadD3DRender+0x%lX; Flash pass left alone (no bars)", RVA_FlashClip);
    }

    DWORD vid = b + RVA_VideoDraw;
    if (CheckBytes(vid, "55 8D 6C 24 8C 81 EC 74 01 00 00 53 56 57 89 4D 28 E8")) {
        BYTE* t = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (t) {
            memcpy(t, reinterpret_cast<void*>(vid), 11);  // push ebp / lea ebp,[esp-74h] / sub esp,174h
            t[11] = 0xE9;
            *reinterpret_cast<DWORD*>(t + 12) = (vid + 11) - (reinterpret_cast<DWORD>(t) + 16);
            FlushInstructionCache(GetCurrentProcess(), t, 32);
            g_videoTramp = reinterpret_cast<VideoFn>(t);
            BYTE j[5] = {0xE9};
            *reinterpret_cast<DWORD*>(j + 1) = reinterpret_cast<DWORD>(&Hook_VideoDraw) - (vid + 5);
            if (WriteCodeAtomic(vid, j, 5)) {
                Log("Video draw hooked at LeadD3DRender+0x%lX", RVA_VideoDraw);
                any = true;
            }
        }
    } else {
        Log("Unexpected bytes at LeadD3DRender+0x%lX; in-game videos left alone", RVA_VideoDraw);
    }
    return any;
}

DWORD WINAPI Worker(LPVOID) {
    HMODULE render = nullptr;
    for (int i = 0; i < 60000 && !(render = GetModuleHandleA("LeadD3DRender.dll")); ++i) Sleep(5);
    if (!render) {
        Log("LeadD3DRender.dll never loaded");
    } else {
        WaitModuleReady(render);
        InstallRender(render);
    }
    bool live = GetPrivateProfileIntA("MAIN", "LiveReload", 1, g_ini) != 0;
    while (live) {
        Sleep(500);
        FILETIME t;
        if (IniTime(&t) && CompareFileTime(&t, &g_iniTime) != 0) {
            g_iniTime = t;
            LoadSettings("file changed");
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------------------------
// Exe hooks
// ---------------------------------------------------------------------------------------------
bool SlotIs(DWORD vt, DWORD fn) { return *reinterpret_cast<const DWORD*>(vt) == fn; }

void InstallExe() {
    scc::PatchLock lock;
    // HUD box: multi-monitor setup + fullscreen aspect + generic viewport remap.
    if (CallIs(CALL_SetupMM, FN_SetupMM) && CheckBytes(FN_SetupMM, "55 8B EC 83 EC 20 53 56 8B F1 8B 86 D4 00 00 00 33 DB") &&
        CheckBytes(SITE_FsAspect, HEX_FsAspect) && CallIs(CALL_PipRemap, FN_IsMultiMon) &&
        CheckBytes(CALL_PipRemap + 5, "3B C3 89 45 3C 0F 84")) {
        const BYTE jmp = 0xEB, noRemap[5] = {0x33, 0xC0, 0x90, 0x90, 0x90};  // xor eax,eax
        bool ok = RedirectCall(CALL_SetupMM, reinterpret_cast<void*>(&Hook_SetupMM)) &&
                  WriteCodeAtomic(SITE_FsAspect, &jmp, 1) && WriteCodeAtomic(CALL_PipRemap, noRemap, 5);
        if (ok)
            Log("HUD box hooks installed (SetupMM 0x%lX, fullscreen aspect 0x%lX, viewport remap 0x%lX)", CALL_SetupMM,
                SITE_FsAspect, CALL_PipRemap);
        else
            Log("HUD box patch failed");
        if (ok && SlotIs(VT_PipHidden, FN_PipHidden) && SlotIs(VT_PipShown, FN_PipShown) &&
            CheckBytes(FN_PipShown, "55 8B EC 51 51 53 56 57 8B F1 E8") &&
            CheckBytes(FN_PipHidden, "55 8B EC 51 51 53 56 57 8B F1 E8") &&
            PatchSlot(VT_PipHidden, 0, reinterpret_cast<void*>(&Hook_PipHidden)) &&
            PatchSlot(VT_PipShown, 0, reinterpret_cast<void*>(&Hook_PipShown)))
            Log("PiP layout hooks installed");
        else if (ok)
            Log("PiP setup code differs; PiP keeps the native layout");
    } else {
        Log("Multi-monitor setup code differs; no HUD box (and no HUD spread)");
    }

    if (CallIs(CALL_Fov, FN_Fov) &&
        CheckBytes(CALL_Fov - 19, "FF B0 DC 00 00 00 D9 45 28 FF B0 D8 00 00 00 51 D9 1C 24 E8") &&
        CheckBytes(FN_Fov, "55 8B EC F3 0F 2A 45 0C D9 45 08 F3 0F 2A 4D 10 F3 0F 5E C1") &&
        RedirectCall(CALL_Fov, reinterpret_cast<void*>(&Thunk_Fov)))
        Log("FOV hook installed (0x%lX)", CALL_Fov);
    else
        Log("Projection code differs; FOV left alone");

    if (CallIs(CALL_CamStep, FN_CamStep) && CheckBytes(CALL_CamStep - 2, "8B CB E8") &&
        CheckBytes(FN_CamStep, "55 8B EC 83 EC 1C 53 8B D9 8B 4B 28 8B 01 FF 90 B4 00 00 00 83 F8 01") &&
        RedirectCall(CALL_CamStep, reinterpret_cast<void*>(&Hook_CamStep)))
        Log("Cinematic camera hook installed (0x%lX)", CALL_CamStep);
    else
        Log("Camera step code differs; no cutscene borders");

    {
        bool a = CheckBytes(CALL_VpLoop - 3, "8D 4D C0 E8") &&
                 CheckBytes(CALL_VpLoop + 5, "8B 4F 28 8B 01 8D 55 C0 52 FF 50 50");
        bool b = CheckBytes(CALL_VpOne - 3, "8D 4D C4 E8") &&
                 CheckBytes(CALL_VpOne + 5, "8B 4F 28 8B 01 6A 02 FF 50 58");
        bool locks = CheckBytes(FN_FlashLock, "56 57 33 FF 8B F1 FF B6 2C 01 00 00") &&
                     CheckBytes(FN_FlashUnlock, "FF B1 2C 01 00 00 FF 89 30 01 00 00");
        if (a && b && locks &&
            scc::ChainCall5(CALL_VpLoop, FN_GViewport, reinterpret_cast<void*>(&Stub_VpLoop), &s_nextVpLoop) > 0 &&
            scc::ChainCall5(CALL_VpOne, FN_GViewport, reinterpret_cast<void*>(&Stub_VpOne), &s_nextVpOne) > 0)
            Log("HUD viewport hooks installed (0x%lX, 0x%lX)", CALL_VpLoop, CALL_VpOne);
        else
            Log("Flash viewport code differs; HUD stays in the 16:9 box");
    }

    if (CallIs(CALL_BootDraw, FN_BootDraw) && CheckBytes(CALL_BootDraw - 6, HEX_BootCall) &&
        CheckBytes(FN_BootDraw, "55 8B EC F3 0F 10 4D 28 83 EC 70 53 56 57 8B 7D 2C 85 FF 74 05") &&
        RedirectCall(CALL_BootDraw, reinterpret_cast<void*>(&Hook_BootDraw)))
        Log("Boot video hook installed (0x%lX)", CALL_BootDraw);
    else
        Log("Boot video code differs; boot videos left alone");
}

}  // namespace

// Re-reads the INI (Conviction.Sync, game thread). Every key but Enable applies at once.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    IniTime(&g_iniTime);
    LoadSettings("Conviction.Sync");
    return 1;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(module);
    InitializeCriticalSection(&g_logLock);
    GetModuleFileNameA(module, g_dir, MAX_PATH);
    if (char* slash = strrchr(g_dir, '\\')) *slash = '\0';
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionWidescreen.ini", g_dir);
    if (!scc::IsGameProcess()) return TRUE;
    if (GetPrivateProfileIntA("MAIN", "Log", 1, g_ini) != 0) g_log = OpenLog(g_dir, "ConvictionWidescreen");
    Log("ConvictionWidescreen loaded (game build: %s)", scc::BuildName(scc::GameBuild()));
    if (GetPrivateProfileIntA("Widescreen", "Enable", 1, g_ini) == 0) {
        Log("Enable=0: nothing installed");
        return TRUE;
    }
    if (const char* other = scc::DoneByOther(scc::Job::Widescreen)) {
        Log("%s does widescreen itself, this mod steps aside", other);
        return TRUE;
    }
    if (!ExeOk()) {
        Log("Conviction_game.exe is not retail 1.04 or Ubisoft Connect 2015; nothing installed");
        return TRUE;
    }
    IniTime(&g_iniTime);
    LoadSettings("start");
    InstallExe();
    if (HANDLE h = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(h);
    return TRUE;
}
