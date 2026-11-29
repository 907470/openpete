// core/ui/ios_touch.c - the on-screen touch buttons of the iOS build.
//
// A phone has no keyboard, so the in-game settings menu (the M key on a
// desktop) gets a MENU button in the top-right corner. It is drawn through the
// mod draw service, i.e. with the game's own gold text-moby font, and kept
// inside the screen's safe area (clear of the rounded corners and the notch).
// A tap on it asks the host loop to open or close the menu.
//
// Overlay space: x in units of window height spanning [0, aspect], y [0,1]
// over the window height, origin top-left.

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#if defined(__APPLE__) && TARGET_OS_IOS

#include "openpete_mods.h"
#include "openpete_mod_api.h"
#include "openpete_native_render.h"
#include "openpete_host_mouse.h"
#include "openpete_menu.h"

#include <SDL3/SDL.h>

#define BTN_CAP_H   0.055f   /* glyph cap height, window-height units */
#define BTN_PAD     0.018f   /* tap target padding around the text */
#define BTN_MARGIN  0.020f   /* gap to the safe-area edge */
#define BTN_CHARS   4        /* "MENU" */
#define BTN_ADVANCE 1.05f    /* glyph advance as a multiple of cap height */

static volatile float s_x0, s_y0, s_x1, s_y1;   /* tap rect, overlay space */
static volatile float s_aspect = 1.0f;
static volatile int   s_rect_valid;
static int            s_watch_added;

static bool SDLCALL touch_watch(void* ud, SDL_Event* e)
{
    (void)ud;
    if (e->type != SDL_EVENT_FINGER_DOWN || !s_rect_valid) return true;
    const float ox = e->tfinger.x * s_aspect;   /* normalized window x -> overlay */
    const float oy = e->tfinger.y;
    if (ox >= s_x0 && ox <= s_x1 && oy >= s_y0 && oy <= s_y1)
        openpete_host_mouse_request_menu(openpete_menu_is_open() ? 0 : 1);
    return true;
}

static void menu_button_present(const openpete_present_ctx_t* ctx)
{
    if (!s_watch_added) {
        SDL_AddEventWatch(touch_watch, NULL);
        s_watch_added = 1;
    }
    float sl = 0.0f, sr = 0.0f, st = 0.0f, sb = 0.0f;
    openpete_native_safe_area_overlay(&sl, &sr, &st, &sb);
    (void)sl; (void)sb;

    const float w  = BTN_CHARS * BTN_CAP_H * BTN_ADVANCE;
    const float x1 = ctx->aspect - sr - BTN_MARGIN;
    const float x0 = x1 - w;
    const float y0 = st + BTN_MARGIN + BTN_PAD;

    s_aspect = ctx->aspect;
    s_x0 = x0 - BTN_PAD; s_x1 = x1 + BTN_PAD;
    s_y0 = y0 - BTN_PAD; s_y1 = y0 + BTN_CAP_H + BTN_PAD;
    s_rect_valid = 1;

    openpete_mods_draw_text(x0, y0, BTN_CAP_H,
                            openpete_menu_is_open() ? 0xFFFFFFu : 0xFFD060u,
                            openpete_menu_is_open() ? "CLOSE" : "MENU");
}

void openpete_ios_touch_install(void)
{
    openpete_mods_register_present_hook(menu_button_present, "ios-touch");
}

#endif
