/* What is on screen, reported by the game for the keyboard layout (cellPad.c). */
#ifndef CELLPAD_UI_H
#define CELLPAD_UI_H
/* Split screen on several monitors, each player's own button icons and the keyboard as a player
 * of its own. 0: split screen on one screen, as the game has it, and the keyboard joins player 1. */
#ifndef MS_SPLIT_EXTRAS
#define MS_SPLIT_EXTRAS 1
#endif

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

/* Which player the keyboard is beside controllers: 0 = auto (player 1 alone,
 * else the player after the controllers), 1-4 = that player, the controllers
 * taking the others in order. Never leaves a gap: player 3 with one controller
 * is player 2. launcher.ini kb_player; may change at any time. */
extern volatile int cellPad_kb_player;
/* Set by the game: is a split-screen game being set up or played? Only then is the keyboard a
 * player of its own; otherwise it drives player 1 together with the first controller, and the
 * port it would have reads as a connected, idle pad (so split screen can be chosen). 0 = always. */
extern int (*volatile cellPad_split_on)(void);
extern volatile unsigned cellPad_host_pad_raw;
/* Who plays which player (src/settings_menu.cpp split-screen pop-up). Each poll lists the
 * connected controllers: a key that stays with the controller (XInput slot 0-3, else 16 +
 * its place among the other pads) and its buttons (Cross = 0x4000). cellPad_claim[p] is the
 * key of the controller that plays player p+1, -1 none: claimed controllers go to their
 * players' ports, the others fill the free ports in order. Key -2 is the keyboard, which then plays cellPad_kb_player. */
#define CELLPAD_CTL_MAX 8
extern volatile int cellPad_ctl_n;
extern volatile int cellPad_ctl_key[CELLPAD_CTL_MAX];
extern volatile unsigned cellPad_ctl_btn[CELLPAD_CTL_MAX];
extern volatile int cellPad_claim[4];
extern volatile unsigned cellPad_ctl_kb;     /* the keyboard's buttons, 0 when it is not in use */
extern volatile int cellPad_host_hold;      /* split-screen race waits: 1 a player's controller is gone, 2/3 it is back, press a button */
extern volatile int cellPad_block_others;    /* the pop-up is open: ports 1-3 read idle */
extern volatile unsigned cellPad_file_btn[4];  /* tests: PAD_FILE presses held now, per port */
#ifdef __cplusplus
}
#endif
#endif
