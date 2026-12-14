/* What is on screen, reported by the game for the keyboard layout (cellPad.c). */
#ifndef CELLPAD_UI_H
#define CELLPAD_UI_H
#ifdef __cplusplus
extern "C" {
#endif
/* HOST: the port's own page, over a menu or the pause menu. */
enum { CELLPAD_UI_DRIVING = 0, CELLPAD_UI_MENU = 1, CELLPAD_UI_PAUSED = 2, CELLPAD_UI_HOST = 3 };
#ifdef _WIN32
extern int (*volatile cellPad_host_ui_state)(void);
/* Nonzero while a race event is loaded (its results and pause menu included).
 * There, W/S in a menu state also send the driving button (GitHub #19). */
extern int (*volatile cellPad_host_in_race)(void);
#endif

/* Keyboard bindings of the driving layout: two virtual-key codes per action,
 * 0 = none. The first key of ACCEL, BRAKE and PAUSE follows what is on screen
 * (menus: d-pad Up/Down and Circle); the second always sends its button.
 * Defaults are the layout cellPad.c documents; the port may change them at any
 * time (src/keybinds.h reads them from launcher.ini). */
enum {
    CELLPAD_KB_ACCEL, CELLPAD_KB_BRAKE, CELLPAD_KB_STEER_L, CELLPAD_KB_STEER_R,
    CELLPAD_KB_CROSS, CELLPAD_KB_CIRCLE, CELLPAD_KB_SQUARE, CELLPAD_KB_TRIANGLE,
    CELLPAD_KB_L1, CELLPAD_KB_R1, CELLPAD_KB_L3, CELLPAD_KB_R3,
    CELLPAD_KB_PAUSE, CELLPAD_KB_SELECT,
    CELLPAD_KB_UP, CELLPAD_KB_DOWN, CELLPAD_KB_LEFT, CELLPAD_KB_RIGHT,
    CELLPAD_KB_LOOK_U, CELLPAD_KB_LOOK_D, CELLPAD_KB_LOOK_L, CELLPAD_KB_LOOK_R,
    CELLPAD_KB_COUNT
};
#ifdef _WIN32
extern volatile int cellPad_kb_bind[CELLPAD_KB_COUNT][2];
#endif

/* Controller bindings: for each game button, bit i of CELL_PAD_CTRL_* (0
 * Select ... 15 Square), the bit of the physical button that presses it; the
 * identity is the pad as it is. A pressure (triggers, face buttons) moves with
 * its button. Real pads only: the keyboard and wheels have their own layouts.
 * cellPad_host_pad_raw is port 0's physical buttons before this, for a page
 * that asks for a button. */
enum { CELLPAD_PB_COUNT = 16 };
extern volatile int cellPad_pad_bind[CELLPAD_PB_COUNT];
extern volatile unsigned cellPad_host_pad_raw;
#ifdef __cplusplus
}
#endif
#endif
