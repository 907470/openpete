/* openpete_ios_touch.h - the iOS on-screen controller and MENU button.
 *
 * Drawn on ImGui's foreground list (crisp vector shapes and lettering, with a
 * fade-out when untouched) and fed by SDL finger events. Everything is a
 * no-op off iOS. */
#ifndef OPENPETE_IOS_TOUCH_H
#define OPENPETE_IOS_TOUCH_H

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__APPLE__) && TARGET_OS_IOS

/** @brief Start listening for touches. Safe to call more than once. */
void openpete_ios_touch_install(void);
/** @brief Nonzero while the touch layer wants an ImGui frame (always, on iOS). */
int  openpete_ios_touch_ui_wanted(void);
/** @brief Draw the touch layer. Call between ImGui::NewFrame and ImGui::Render. */
void openpete_ios_touch_ui_draw(void);
/** @brief Merge the touch controller into a pad sample.
 *
 * @param bits In/out: active-low PSX button bits.
 * @param axes In/out: right X, right Y, left X, left Y (128 = centre). */
void openpete_ios_touch_apply_pad(unsigned short* bits, unsigned char axes[4]);

#else

static inline void openpete_ios_touch_install(void) {}
static inline int  openpete_ios_touch_ui_wanted(void) { return 0; }
static inline void openpete_ios_touch_ui_draw(void) {}
static inline void openpete_ios_touch_apply_pad(unsigned short* b, unsigned char a[4]) { (void)b; (void)a; }

#endif

#ifdef __cplusplus
}
#endif
#endif
