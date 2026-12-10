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
#ifdef __cplusplus
}
#endif
#endif
