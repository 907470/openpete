// core/ui/ios_touch.cpp - the on-screen controller and MENU button of the iOS build.
//
// Drawn on ImGui's foreground list as vector shapes with a small stroked
// lettering of our own (so it stays crisp at any scale and needs no font
// file), in the gold and deep purple of the game's menu. Everything fades to a
// faint minimum after a few seconds without a touch, and comes back on the next
// one, to keep the picture clean.
//
// Input comes from SDL finger events (multi-touch). The left stick floats: it
// is centred wherever a finger lands on the left side of the screen. Controls
// sit inside the safe area. With a physical controller connected the touch pad
// is switched off and only the MENU button stays.

#include "openpete_ios_touch.h"

#if defined(__APPLE__) && TARGET_OS_IOS

#include "imgui.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <string.h>

extern "C" {
#include "openpete_host_mouse.h"
#include "openpete_menu.h"
#include "openpete_native_render.h"
}

namespace {

enum Btn {
    B_CROSS, B_CIRCLE, B_SQUARE, B_TRIANGLE,
    B_L1, B_L2, B_R1, B_R2, B_START, B_SELECT, B_MENU,
    B_COUNT
};

/* Active-low PSX bits, same values the pad decode uses. */
const unsigned short kMask[B_COUNT] = {
    0x4000, 0x2000, 0x8000, 0x1000,   /* cross circle square triangle */
    0x0400, 0x0100, 0x0800, 0x0200,   /* L1 L2 R1 R2 */
    0x0008, 0x0001, 0x0000,           /* start select (menu has no bit) */
};

struct Rect { float x0, y0, x1, y1; };
struct Layout {
    bool valid = false;
    float W = 0, H = 0;
    Rect  btn[B_COUNT];       /* hit boxes (circles use their bounding box) */
    float face_r = 0;         /* face button radius */
    float stick_r = 0;        /* stick travel radius */
    float stick_idle_x = 0, stick_idle_y = 0;
    float left_zone_x1 = 0;   /* a finger left of this may start the stick */
    float left_zone_y0 = 0;
};

struct Finger { bool used; SDL_FingerID id; float x, y; int owner; };
enum { OWN_NONE = 0, OWN_STICK = 1, OWN_MENU = 2 };

SDL_Mutex* g_mu = nullptr;
Layout     g_lay;
Finger     g_f[10];
float      g_stick_ox = 0, g_stick_oy = 0;   /* floating stick origin, px */
Uint64     g_last_touch_ms = 0;
bool       g_installed = false;

bool in_rect(const Rect& r, float x, float y) {
    return x >= r.x0 && x <= r.x1 && y >= r.y0 && y <= r.y1;
}
Rect rect_c(float cx, float cy, float hw, float hh) { return { cx - hw, cy - hh, cx + hw, cy + hh }; }

Finger* find_finger(SDL_FingerID id) {
    for (auto& f : g_f) if (f.used && f.id == id) return &f;
    return nullptr;
}

SDL_Window* the_window() {
    static SDL_Window* w = nullptr;
    if (!w) {
        int n = 0;
        SDL_Window** list = SDL_GetWindows(&n);
        if (list && n > 0) w = list[0];
        SDL_free(list);
    }
    return w;
}

bool pad_connected() {
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    SDL_free(ids);
    return n > 0;
}

bool menu_open() { return openpete_menu_is_open() != 0; }

/* Build the layout for a window of W x H points. The safe area keeps every
 * control clear of the rounded corners, the Dynamic Island and the home bar. */
void build_layout(Layout& L, float W, float H) {
    float sl = 0, sr = 0, st = 0, sb = 0;
    SDL_Rect sa; int pw = 0, ph = 0;
    SDL_Window* win = the_window();
    if (win && SDL_GetWindowSafeArea(win, &sa) && SDL_GetWindowSize(win, &pw, &ph) && pw > 0) {
        sl = (float)sa.x; sr = (float)(pw - sa.x - sa.w);
        st = (float)sa.y; sb = (float)(ph - sa.y - sa.h);
        /* SDL reports window points; ImGui's display size is the same space. */
        const float k = W / (float)pw;
        sl *= k; sr *= k; st *= k; sb *= k;
    }
    const float m = 0.02f * H;                  /* edge margin */
    const float R = W - sr - m, Lf = sl + m;    /* usable x range */
    const float T = st + m,     Bt = H - sb - m;

    L.W = W; L.H = H;
    L.face_r = 0.072f * H;
    const float d = 0.105f * H;                 /* face diamond spacing */
    const float fcx = R - 0.17f * H - d * 0.5f, fcy = Bt - 0.24f * H;
    L.btn[B_TRIANGLE] = rect_c(fcx,     fcy - d, L.face_r, L.face_r);
    L.btn[B_CROSS]    = rect_c(fcx,     fcy + d, L.face_r, L.face_r);
    L.btn[B_SQUARE]   = rect_c(fcx - d, fcy,     L.face_r, L.face_r);
    L.btn[B_CIRCLE]   = rect_c(fcx + d, fcy,     L.face_r, L.face_r);

    const float pw_ = 0.17f * H, ph_ = 0.075f * H;   /* shoulder pill */
    L.btn[B_L2] = { Lf,        T + 0.10f * H, Lf + pw_,   T + 0.10f * H + ph_ };
    L.btn[B_L1] = { Lf,        T + 0.20f * H, Lf + pw_,   T + 0.20f * H + ph_ };
    L.btn[B_R2] = { R - pw_,   T + 0.10f * H, R,          T + 0.10f * H + ph_ };
    L.btn[B_R1] = { R - pw_,   T + 0.20f * H, R,          T + 0.20f * H + ph_ };
    L.btn[B_MENU]   = { R - 0.22f * H, T + 0.075f * H, R, T + 0.155f * H };  /* below the FPS counter */
    const float sw = 0.15f * H, sh = 0.065f * H;
    L.btn[B_SELECT] = { W * 0.5f - 0.02f * H - sw, Bt - sh, W * 0.5f - 0.02f * H, Bt };
    L.btn[B_START]  = { W * 0.5f + 0.02f * H,      Bt - sh, W * 0.5f + 0.02f * H + sw, Bt };

    L.stick_r = 0.14f * H;
    L.stick_idle_x = Lf + 0.20f * H;
    L.stick_idle_y = Bt - 0.24f * H;
    L.left_zone_x1 = W * 0.42f;
    L.left_zone_y0 = T + 0.32f * H;
    L.valid = true;
}

bool pressed_by(const Finger& f, int b) {
    const Rect& r = g_lay.btn[b];
    if (b <= B_TRIANGLE) {   /* round: generous radius so a thumb can slide */
        const float cx = 0.5f * (r.x0 + r.x1), cy = 0.5f * (r.y0 + r.y1);
        const float dx = f.x - cx, dy = f.y - cy, rr = g_lay.face_r * 1.3f;
        return dx * dx + dy * dy <= rr * rr;
    }
    const float pad = 0.012f * g_lay.H;
    return f.x >= r.x0 - pad && f.x <= r.x1 + pad && f.y >= r.y0 - pad && f.y <= r.y1 + pad;
}

bool g_down[B_COUNT];

/* Recompute which buttons are held from the current finger positions. */
void recompute_down() {
    memset(g_down, 0, sizeof g_down);
    if (!g_lay.valid) return;
    for (auto& f : g_f) {
        if (!f.used || f.owner != OWN_NONE) continue;
        for (int b = 0; b < B_COUNT; b++)
            if (b != B_MENU && pressed_by(f, b)) g_down[b] = true;
    }
}

bool SDLCALL touch_watch(void* ud, SDL_Event* e) {
    (void)ud;
    const Uint32 t = e->type;
    if (t != SDL_EVENT_FINGER_DOWN && t != SDL_EVENT_FINGER_MOTION &&
        t != SDL_EVENT_FINGER_UP && t != SDL_EVENT_FINGER_CANCELED)
        return true;
    if (!g_mu) return true;
    SDL_LockMutex(g_mu);
    g_last_touch_ms = SDL_GetTicks();
    const float px = e->tfinger.x * g_lay.W, py = e->tfinger.y * g_lay.H;
    if (t == SDL_EVENT_FINGER_DOWN) {
        Finger* f = nullptr;
        for (auto& s : g_f) if (!s.used) { f = &s; break; }
        if (f && g_lay.valid) {
            f->used = true; f->id = e->tfinger.fingerID; f->x = px; f->y = py; f->owner = OWN_NONE;
            if (in_rect(g_lay.btn[B_MENU], px, py)) {
                f->owner = OWN_MENU;
                openpete_host_mouse_request_menu(menu_open() ? 0 : 1);
            } else if (!menu_open() && !pad_connected() && px < g_lay.left_zone_x1 &&
                       py > g_lay.left_zone_y0) {
                bool on_btn = false;
                for (int b = 0; b < B_COUNT; b++) if (pressed_by(*f, b)) on_btn = true;
                bool stick_taken = false;
                for (auto& s : g_f) if (s.used && s.owner == OWN_STICK) stick_taken = true;
                if (!on_btn && !stick_taken) {
                    f->owner = OWN_STICK;
                    g_stick_ox = px; g_stick_oy = py;
                }
            }
        }
    } else if (Finger* f = find_finger(e->tfinger.fingerID)) {
        if (t == SDL_EVENT_FINGER_MOTION) { f->x = px; f->y = py; }
        else f->used = false;
    }
    recompute_down();
    SDL_UnlockMutex(g_mu);
    return true;
}

/* ---- drawing ------------------------------------------------------------ */

const ImU32 kGoldRGB  = IM_COL32(236, 200, 72, 255);
const ImU32 kDeepRGB  = IM_COL32(26, 18, 52, 255);

ImU32 with_alpha(ImU32 c, float a) {
    const float base = (float)((c >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
    int v = (int)(base * a * 255.0f + 0.5f);
    if (v < 0) v = 0; if (v > 255) v = 255;
    return (c & ~IM_COL32_A_MASK) | ((ImU32)v << IM_COL32_A_SHIFT);
}

/* One stroke of a letter: points on a 0..1 grid (x right, y down). */
struct Stroke { int n; float p[16][2]; };
struct Glyph  { int ns; Stroke s[3]; };

const Glyph* glyph_for(char c) {
    static const Glyph M{1, {{5, {{0,1},{0,0},{.5f,.55f},{1,0},{1,1}}}}};
    static const Glyph E{2, {{4, {{1,0},{0,0},{0,1},{1,1}}}, {2, {{0,.5f},{.7f,.5f}}}}};
    static const Glyph N{1, {{4, {{0,1},{0,0},{1,1},{1,0}}}}};
    static const Glyph U{1, {{7, {{0,0},{0,.7f},{.2f,.95f},{.5f,1},{.8f,.95f},{1,.7f},{1,0}}}}};
    static const Glyph C{1, {{10, {{1,.15f},{.8f,.02f},{.5f,0},{.2f,.05f},{0,.3f},{0,.7f},{.2f,.95f},{.5f,1},{.8f,.98f},{1,.85f}}}}};
    static const Glyph L{1, {{3, {{0,0},{0,1},{1,1}}}}};
    static const Glyph O{1, {{9, {{.5f,0},{.15f,.1f},{0,.5f},{.15f,.9f},{.5f,1},{.85f,.9f},{1,.5f},{.85f,.1f},{.5f,0}}}}};
    static const Glyph S{1, {{13, {{1,.15f},{.8f,.02f},{.5f,0},{.2f,.05f},{0,.25f},{.2f,.45f},{.5f,.5f},{.8f,.55f},{1,.75f},{.8f,.95f},{.5f,1},{.2f,.98f},{0,.85f}}}}};
    static const Glyph T{2, {{2, {{0,0},{1,0}}}, {2, {{.5f,0},{.5f,1}}}}};
    static const Glyph A{2, {{3, {{0,1},{.5f,0},{1,1}}}, {2, {{.2f,.65f},{.8f,.65f}}}}};
    static const Glyph R{2, {{7, {{0,1},{0,0},{.7f,0},{1,.15f},{1,.4f},{.7f,.55f},{0,.55f}}}, {2, {{.6f,.55f},{1,1}}}}};
    static const Glyph D1{2, {{3, {{.2f,.2f},{.55f,0},{.55f,1}}}, {2, {{.2f,1},{.9f,1}}}}};
    static const Glyph D2{1, {{8, {{0,.2f},{.2f,.03f},{.5f,0},{.8f,.03f},{1,.25f},{.85f,.5f},{0,1},{1,1}}}}};
    switch (c) {
    case 'M': return &M; case 'E': return &E; case 'N': return &N; case 'U': return &U;
    case 'C': return &C; case 'L': return &L; case 'O': return &O; case 'S': return &S;
    case 'T': return &T; case 'A': return &A; case 'R': return &R;
    case '1': return &D1; case '2': return &D2;
    default: return nullptr;
    }
}

/* Draw `text` centred at (cx, cy) with letter height `h`, gold with a dark
 * outline, at overall alpha `a`. */
void draw_label(ImDrawList* dl, const char* text, float cx, float cy, float h, float a) {
    const float gw = h * 0.62f, gap = h * 0.22f;
    const int n = (int)strlen(text);
    const float total = n * gw + (n - 1) * gap;
    float x = cx - total * 0.5f;
    const float y = cy - h * 0.5f;
    for (int pass = 0; pass < 2; pass++) {
        const float th = pass == 0 ? h * 0.26f : h * 0.15f;
        const ImU32 col = pass == 0 ? with_alpha(kDeepRGB, a) : with_alpha(kGoldRGB, a);
        float gx = x;
        for (int i = 0; i < n; i++, gx += gw + gap) {
            const Glyph* g = glyph_for(text[i]);
            if (!g) continue;
            for (int si = 0; si < g->ns; si++) {
                ImVec2 pts[16];
                const Stroke& s = g->s[si];
                for (int k = 0; k < s.n; k++)
                    pts[k] = ImVec2(gx + s.p[k][0] * gw, y + s.p[k][1] * h);
                dl->AddPolyline(pts, s.n, col, th, ImDrawFlags_RoundCornersAll);
            }
        }
    }
}

void draw_pill(ImDrawList* dl, const Rect& r, const char* label, bool down, float a) {
    const float h = r.y1 - r.y0;
    const ImVec2 p0(r.x0, r.y0), p1(r.x1, r.y1);
    dl->AddRectFilled(p0, p1, with_alpha(down ? IM_COL32(120, 84, 200, 230) : IM_COL32(26, 18, 52, 190), a), h * 0.5f);
    dl->AddRect(p0, p1, with_alpha(kGoldRGB, a), h * 0.5f, h * 0.07f, 0);
    draw_label(dl, label, 0.5f * (r.x0 + r.x1), 0.5f * (r.y0 + r.y1), h * 0.46f, a);
}

void draw_face(ImDrawList* dl, int b, bool down, float a) {
    const Rect& r = g_lay.btn[b];
    const float cx = 0.5f * (r.x0 + r.x1), cy = 0.5f * (r.y0 + r.y1), R = g_lay.face_r;
    dl->AddCircleFilled(ImVec2(cx, cy), R, with_alpha(down ? IM_COL32(120, 84, 200, 235) : IM_COL32(26, 18, 52, 190), a), 40);
    dl->AddCircle(ImVec2(cx, cy), R, with_alpha(kGoldRGB, a), 40, R * 0.08f);
    const float s = R * 0.42f, th = R * 0.13f;
    ImU32 col;
    switch (b) {
    case B_CROSS:    col = IM_COL32(120, 160, 245, 255); break;
    case B_CIRCLE:   col = IM_COL32(245, 110, 110, 255); break;
    case B_SQUARE:   col = IM_COL32(240, 140, 215, 255); break;
    default:         col = IM_COL32(110, 225, 150, 255); break;
    }
    col = with_alpha(col, a);
    if (b == B_CROSS) {
        dl->AddLine(ImVec2(cx - s, cy - s), ImVec2(cx + s, cy + s), col, th);
        dl->AddLine(ImVec2(cx - s, cy + s), ImVec2(cx + s, cy - s), col, th);
    } else if (b == B_CIRCLE) {
        dl->AddCircle(ImVec2(cx, cy), s * 1.05f, col, 28, th);
    } else if (b == B_SQUARE) {
        dl->AddRect(ImVec2(cx - s, cy - s), ImVec2(cx + s, cy + s), col, 0.0f, th, 0);
    } else {
        const ImVec2 t0(cx, cy - s * 1.1f), t1(cx - s * 1.05f, cy + s * 0.8f), t2(cx + s * 1.05f, cy + s * 0.8f);
        dl->AddTriangle(t0, t1, t2, col, th);
    }
}

float current_alpha() {
    /* Full while in use, then a slow fade to a faint minimum. */
    const float kHold = 3000.0f, kFade = 1200.0f, kMin = 0.16f, kMax = 0.92f;
    const float idle = (float)(SDL_GetTicks() - g_last_touch_ms);
    if (g_last_touch_ms == 0 || idle <= kHold) return g_last_touch_ms ? kMax : kMin + 0.30f;
    const float k = (idle - kHold) / kFade;
    return k >= 1.0f ? kMin : kMax + (kMin - kMax) * k;
}

} // namespace

extern "C" {

void openpete_ios_touch_install(void) {
    if (g_installed) return;
    g_mu = SDL_CreateMutex();
    SDL_AddEventWatch(touch_watch, nullptr);
    g_installed = true;
}

int openpete_ios_touch_ui_wanted(void) { return g_installed ? 1 : 0; }

void openpete_ios_touch_ui_draw(void) {
    if (!g_installed || !g_mu) return;
    ImGuiIO& io = ImGui::GetIO();
    const float W = io.DisplaySize.x, H = io.DisplaySize.y;
    if (W <= 0 || H <= 0) return;

    SDL_LockMutex(g_mu);
    if (!g_lay.valid || g_lay.W != W || g_lay.H != H) {
        build_layout(g_lay, W, H);
        recompute_down();
    }
    const Layout L = g_lay;
    bool down[B_COUNT];
    memcpy(down, g_down, sizeof down);
    float ox = g_stick_ox, oy = g_stick_oy, kx = 0, ky = 0;
    bool stick_on = false;
    for (auto& f : g_f)
        if (f.used && f.owner == OWN_STICK) { stick_on = true; kx = f.x; ky = f.y; }
    SDL_UnlockMutex(g_mu);

    const bool menu = menu_open();
    const bool pad  = !menu && !pad_connected();
    const float a = current_alpha();
    ImDrawList* dl = ImGui::GetForegroundDrawList();

    draw_pill(dl, L.btn[B_MENU], menu ? "CLOSE" : "MENU", false, a);
    if (!pad) return;

    draw_pill(dl, L.btn[B_L1], "L1", down[B_L1], a);
    draw_pill(dl, L.btn[B_L2], "L2", down[B_L2], a);
    draw_pill(dl, L.btn[B_R1], "R1", down[B_R1], a);
    draw_pill(dl, L.btn[B_R2], "R2", down[B_R2], a);
    draw_pill(dl, L.btn[B_SELECT], "SELECT", down[B_SELECT], a);
    draw_pill(dl, L.btn[B_START],  "START",  down[B_START],  a);
    for (int b = B_CROSS; b <= B_TRIANGLE; b++) draw_face(dl, b, down[b], a);

    /* Stick: a ring where it would start, a knob that follows the thumb. */
    const float cx = stick_on ? ox : L.stick_idle_x, cy = stick_on ? oy : L.stick_idle_y;
    dl->AddCircleFilled(ImVec2(cx, cy), L.stick_r, with_alpha(IM_COL32(26, 18, 52, 120), a), 48);
    dl->AddCircle(ImVec2(cx, cy), L.stick_r, with_alpha(kGoldRGB, a), 48, L.stick_r * 0.05f);
    float dx = stick_on ? kx - ox : 0.0f, dy = stick_on ? ky - oy : 0.0f;
    const float len = sqrtf(dx * dx + dy * dy);
    if (len > L.stick_r) { dx *= L.stick_r / len; dy *= L.stick_r / len; }
    dl->AddCircleFilled(ImVec2(cx + dx, cy + dy), L.stick_r * 0.42f,
                        with_alpha(stick_on ? IM_COL32(120, 84, 200, 235) : IM_COL32(60, 44, 110, 200), a), 32);
    dl->AddCircle(ImVec2(cx + dx, cy + dy), L.stick_r * 0.42f, with_alpha(kGoldRGB, a), 32, L.stick_r * 0.05f);
}

void openpete_ios_touch_apply_pad(unsigned short* bits, unsigned char axes[4]) {
    if (!g_installed || !g_mu || !bits || menu_open() || pad_connected()) return;
    SDL_LockMutex(g_mu);
    for (int b = 0; b < B_COUNT; b++)
        if (g_down[b] && kMask[b]) *bits = (unsigned short)(*bits & ~kMask[b]);
    for (auto& f : g_f) {
        if (!f.used || f.owner != OWN_STICK || !g_lay.valid) continue;
        float dx = (f.x - g_stick_ox) / g_lay.stick_r, dy = (f.y - g_stick_oy) / g_lay.stick_r;
        const float len = sqrtf(dx * dx + dy * dy);
        if (len > 1.0f) { dx /= len; dy /= len; }
        const float dead = 0.18f;
        if (len > dead) {
            axes[2] = (unsigned char)(128.0f + dx * 127.0f);
            axes[3] = (unsigned char)(128.0f + dy * 127.0f);
            if (dx < -0.5f) *bits = (unsigned short)(*bits & ~0x0080u);   /* left  */
            if (dx >  0.5f) *bits = (unsigned short)(*bits & ~0x0020u);   /* right */
            if (dy < -0.5f) *bits = (unsigned short)(*bits & ~0x0010u);   /* up    */
            if (dy >  0.5f) *bits = (unsigned short)(*bits & ~0x0040u);   /* down  */
        }
    }
    SDL_UnlockMutex(g_mu);
}

} // extern "C"

#endif
