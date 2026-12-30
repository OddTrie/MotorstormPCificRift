/*
 * ps3recomp - Windows host input beyond plain XInput (included by cellPad.c)
 *
 *  - Steam Input filter: XInput slots whose device is Steam's virtual pad
 *    (VID 0x28DE) are ignored, so a controller wrapped by Steam is read once,
 *    from the real device, not again through Steam's remapped copy.
 *  - Direct HID pads: DualShock 4, DualSense (+Edge), Switch Pro and generic
 *    HID gamepads/joysticks fill the ports XInput left empty. XInput-class HID
 *    devices ("IG_" in the path) and Valve devices are skipped.
 *    Rumble: DualShock 4, DualSense, Switch Pro and pads that declare two
 *    motors in their HID descriptor (Stadia) from here (pad_hid_rumble_send),
 *    other generic pads through DirectInput (pad_ff_thread, pad_wheel_win.inc).
 *  - Keyboard through a low-level hook that drops injected key events
 *    (Steam's desktop/keyboard bindings, macro tools). PAD_ALLOW_INJECTED=1
 *    accepts them again.
 *  - The last device the player touched decides the button glyphs:
 *    cellPad_host_glyph_kind() = 0 keyboard, 1 Xbox, 2 PlayStation,
 *    3 Nintendo, 4 generic. PAD_GLYPHS=kbm|xbox|ps|switch|generic pins it.
 */

#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <math.h>
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")

enum { GK_KBM = 0, GK_XBOX = 1, GK_PS = 2, GK_SWITCH = 3, GK_GENERIC = 4 };
static volatile LONG s_glyph_kind = -1;    /* -1 = nothing seen yet */
static int s_glyph_forced = -2;

/* The device used last, for everything that is not one player's own (cellPad_host_glyph_kind_player).
 * Two devices in use at once do not take turns: the shown one stays until it has been idle a moment. */
static void pad_glyph_touch(int kind)
{
    static volatile LONGLONG at;
    const LONGLONG now = (LONGLONG)GetTickCount64();
    if (s_glyph_kind != kind && s_glyph_kind >= 0 && now - at < 700) return;
    at = now;
    InterlockedExchange(&s_glyph_kind, kind);
}

/* --------------------------------------------------------------- Steam filter */

typedef struct {
    XINPUT_CAPABILITIES caps;
    WORD vid, pid, ver, unk1;
    DWORD unk2;
} PadXiCapsEx;
typedef DWORD (WINAPI *pad_xi_caps_ex_fn)(DWORD, DWORD, DWORD, PadXiCapsEx*);
static pad_xi_caps_ex_fn p_xi_caps_ex;
static int s_xi_steam[PAD_MAX_HOST_PORTS];      /* -1 unknown, 0 real, 1 Steam virtual */

static void pad_steamfilter_load(void)
{
    HMODULE m = LoadLibraryExW(L"XInput1_4.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (m) p_xi_caps_ex = (pad_xi_caps_ex_fn)(void (*)(void))GetProcAddress(m, (LPCSTR)108);
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++) s_xi_steam[i] = -1;
    if (!p_xi_caps_ex)
        printf("[cellPad] XInputGetCapabilitiesEx missing: Steam's virtual pads cannot be told apart\n");
}

/* Steam's virtual pad is 28DE:11FF. Under Proton, a Steam Deck's own
 * controls (28DE:1205) are an XInput pad too, next to the virtual pad that
 * Steam Input feeds from them: one press would arrive twice, the raw copy on
 * another port and in Proton's button order (A pressed Start on the Deck). */
#define PAD_STEAM_VIRTUAL_PID 0x11FF
static int pad_xi_steam_virtual_present(void)
{
    for (int j = 0; j < PAD_MAX_HOST_PORTS; j++) {
        PadXiCapsEx c; memset(&c, 0, sizeof c);
        if (p_xi_caps_ex(1, (DWORD)j, 0, &c) == ERROR_SUCCESS &&
            c.vid == 0x28DE && c.pid == PAD_STEAM_VIRTUAL_PID) return 1;
    }
    return 0;
}

/* 1 if XInput slot i is to be ignored: Steam's virtual controller (unless
 * PAD_ALLOW_STEAM), or with PAD_ALLOW_STEAM, another Valve device while the
 * virtual pad is there. The device is asked once per connection.
 *
 * Without PAD_ALLOW_STEAM (Windows), Steam's virtual pad is ignored only while
 * another controller is connected: an Xbox pad (XInput) or a pad read directly
 * (HID). Steam wraps those, and the real device is read instead. A Steam
 * Controller (or a Steam Deck running Windows) reaches games only through the
 * virtual pad, so with nothing else connected the virtual pad is used: before,
 * a Steam Controller did nothing at all. Decided again on every poll, so
 * plugging in another pad later switches back without a double input. */
static WORD s_xi_vid[PAD_MAX_HOST_PORTS], s_xi_pid[PAD_MAX_HOST_PORTS];
static int pad_hid_any_live(void);   /* after s_hid */
static int pad_other_pad_present(int i)
{
    for (int j = 0; j < PAD_MAX_HOST_PORTS; j++)
        if (j != i && s_xi_steam[j] >= 0 && s_xi_vid[j] != 0x28DE) return 1;
    return pad_hid_any_live();
}
static int pad_xi_is_steam(int i)
{
    const int allow = getenv("PAD_ALLOW_STEAM") != NULL;
    if (s_xi_steam[i] < 0) {
        s_xi_steam[i] = 0; s_xi_vid[i] = s_xi_pid[i] = 0;
        PadXiCapsEx c; memset(&c, 0, sizeof c);
        if (p_xi_caps_ex && p_xi_caps_ex(1, (DWORD)i, 0, &c) == ERROR_SUCCESS) {
            s_xi_vid[i] = c.vid; s_xi_pid[i] = c.pid;
            const char* why = "";
            if (c.vid == 0x28DE && !allow) {
                s_xi_steam[i] = 1; why = " (Steam virtual pad: used only with no other controller)";
            } else if (c.vid == 0x28DE && allow && c.pid != PAD_STEAM_VIRTUAL_PID &&
                       pad_xi_steam_virtual_present()) {
                s_xi_steam[i] = 1; why = " (raw Valve controller, Steam's virtual pad has it: ignored)";
            }
            printf("[cellPad] XInput %d: VID %04X PID %04X%s\n", i, c.vid, c.pid, why);
            fflush(stdout);
        } else if (allow) {
            printf("[cellPad] XInput %d connected\n", i);
            fflush(stdout);
        }
    }
    if (s_xi_steam[i] != 1 || allow) return s_xi_steam[i];
    /* Windows, a Valve XInput device. A raw one (not the virtual 11FF) next to
     * the virtual pad stays out, as under PAD_ALLOW_STEAM. */
    if (s_xi_pid[i] != PAD_STEAM_VIRTUAL_PID && pad_xi_steam_virtual_present()) return 1;
    const int skip = pad_other_pad_present(i);
    static int last[PAD_MAX_HOST_PORTS];   /* 0 unknown, 1 used, 2 ignored */
    if (last[i] != skip + 1) {
        printf("[cellPad] XInput %d: Steam pad %s\n", i,
               skip ? "ignored (another controller is read directly)" : "used (no other controller)");
        fflush(stdout);
        last[i] = skip + 1;
    }
    return skip;
}

/* ------------------------------------------------------------------ HID pads */

enum { HK_DS4 = 1, HK_DS5, HK_SWITCH, HK_GENERIC };
#define PAD_HID_MAX 8

typedef struct {
    volatile LONG live;           /* reader thread running */
    int   kind;
    WCHAR path[260];
    HANDLE h;
    USHORT in_len, out_len;
    PHIDP_PREPARSED_DATA pp;      /* generic only */
    CRITICAL_SECTION cs;
    PadHostState st;              /* last parsed report */
    short mot[4]; int has_mot;    /* SIXAXIS words from the last report (pad_motion.h) */
    u16   prev_btn;
    u8    prev_lx, prev_ly;
    int   sw_bt;
    u8    sw_cnt;
    int   xlayout;                /* generic: Xbox/Android button numbering (A1 B2 X4 Y5 ...) */
    USHORT vid, pid;
    volatile LONG rumble;         /* wanted motors: large << 8 | small, 0-255 each (Sony pads) */
    volatile LONGLONG rumble_at;  /* when the pad poll last asked (GetTickCount64) */
    USHORT act_link; u8 act_id;   /* generic: the two motors' output report (HID page 0x0F, usage 0x97), id 0 = none */
    volatile LONG gen;            /* counts the devices this slot has held */
    LONG  rumble_sent;
    ULONGLONG rumble_sent_at;
    u8    rumble_seq;
    OVERLAPPED wov;               /* the rumble report on its way; its event is NULL until used */
    int   wbusy;
    u8    wbuf[1024];
} PadHidDev;

static PadHidDev s_hid[PAD_HID_MAX];
static int pad_wheel_claims_hid(USHORT vid, USHORT pid);   /* pad_wheel_win.inc */
static void pad_ff_start(void);                            /* pad_wheel_win.inc */
static CRITICAL_SECTION s_hid_list_cs;
static int s_hid_off;
static int pad_hid_any_live(void)
{
    for (int k = 0; k < PAD_HID_MAX; k++)
        if (s_hid[k].live && !pad_wheel_claims_hid(s_hid[k].vid, s_hid[k].pid)) return 1;
    return 0;
}

static u8 pad_hat_to_dpad(int hat)
{
    static const u8 m[8] = { 1, 1|2, 2, 2|4, 4, 4|8, 8, 8|1 };  /* up,right,down,left bits */
    return (hat >= 0 && hat < 8) ? m[hat] : 0;
}
static u16 pad_dpad_btns(u8 d)
{
    u16 b = 0;
    if (d & 1) b |= CELL_PAD_CTRL_UP;
    if (d & 2) b |= CELL_PAD_CTRL_RIGHT;
    if (d & 4) b |= CELL_PAD_CTRL_DOWN;
    if (d & 8) b |= CELL_PAD_CTRL_LEFT;
    return b;
}
static u8 pad_dz8(u8 v)    /* small deadzone around 128 for 8-bit sticks */
{
    int d = (int)v - 128;
    return (d > -10 && d < 10) ? 128 : v;
}

/* DS4-layout block: p[0..3] sticks, p[4] hat+face, p[5] shoulders/menu, p[6] PS. */
static void pad_parse_sony(PadHostState* s, const u8* sticks, const u8* b, u8 l2, u8 r2)
{
    u16 x = pad_dpad_btns(pad_hat_to_dpad(b[0] & 0x0F));
    if (b[0] & 0x10) x |= CELL_PAD_CTRL_SQUARE;
    if (b[0] & 0x20) x |= CELL_PAD_CTRL_CROSS;
    if (b[0] & 0x40) x |= CELL_PAD_CTRL_CIRCLE;
    if (b[0] & 0x80) x |= CELL_PAD_CTRL_TRIANGLE;
    if (b[1] & 0x01) x |= CELL_PAD_CTRL_L1;
    if (b[1] & 0x02) x |= CELL_PAD_CTRL_R1;
    if (b[1] & 0x10) x |= CELL_PAD_CTRL_SELECT;   /* Share / Create */
    if (b[1] & 0x20) x |= CELL_PAD_CTRL_START;    /* Options */
    if (b[1] & 0x40) x |= CELL_PAD_CTRL_L3;
    if (b[1] & 0x80) x |= CELL_PAD_CTRL_R3;
    if (b[2] & 0x02) x |= CELL_PAD_CTRL_SELECT;   /* touchpad click = Select */
    if (l2 > PAD_TRIGGER_THRESHOLD) x |= CELL_PAD_CTRL_L2;
    if (r2 > PAD_TRIGGER_THRESHOLD) x |= CELL_PAD_CTRL_R2;
    s->buttons = x;
    s->analog_lx = pad_dz8(sticks[0]); s->analog_ly = pad_dz8(sticks[1]);
    s->analog_rx = pad_dz8(sticks[2]); s->analog_ry = pad_dz8(sticks[3]);
    s->trigger_l2 = l2; s->trigger_r2 = r2;
}

static u8 pad_sw_axis(int v, int invert)   /* 12-bit, centre ~2048, reach ~1400 */
{
    float f = (float)(v - 2048) / 1400.0f;
    if (invert) f = -f;
    if (f > -0.1f && f < 0.1f) f = 0.0f;
    int r = (int)(f * 127.0f) + 128;
    return (u8)(r < 0 ? 0 : r > 255 ? 255 : r);
}

/* Nintendo buttons are mapped by position: B (bottom) = Cross, A = Circle,
 * Y = Square, X = Triangle. The glyphs then show the Nintendo letters. */
static void pad_parse_switch30(PadHostState* s, const u8* d)
{
    u16 x = 0;
    if (d[3] & 0x01) x |= CELL_PAD_CTRL_SQUARE;    /* Y */
    if (d[3] & 0x02) x |= CELL_PAD_CTRL_TRIANGLE;  /* X */
    if (d[3] & 0x04) x |= CELL_PAD_CTRL_CROSS;     /* B */
    if (d[3] & 0x08) x |= CELL_PAD_CTRL_CIRCLE;    /* A */
    if (d[3] & 0x40) x |= CELL_PAD_CTRL_R1;
    if (d[3] & 0x80) x |= CELL_PAD_CTRL_R2;
    if (d[4] & 0x01) x |= CELL_PAD_CTRL_SELECT;
    if (d[4] & 0x02) x |= CELL_PAD_CTRL_START;
    if (d[4] & 0x04) x |= CELL_PAD_CTRL_R3;
    if (d[4] & 0x08) x |= CELL_PAD_CTRL_L3;
    if (d[5] & 0x01) x |= CELL_PAD_CTRL_DOWN;
    if (d[5] & 0x02) x |= CELL_PAD_CTRL_UP;
    if (d[5] & 0x04) x |= CELL_PAD_CTRL_RIGHT;
    if (d[5] & 0x08) x |= CELL_PAD_CTRL_LEFT;
    if (d[5] & 0x40) x |= CELL_PAD_CTRL_L1;
    if (d[5] & 0x80) x |= CELL_PAD_CTRL_L2;
    s->buttons = x;
    s->analog_lx = pad_sw_axis(d[6] | ((d[7] & 0x0F) << 8), 0);
    s->analog_ly = pad_sw_axis((d[7] >> 4) | (d[8] << 4), 1);
    s->analog_rx = pad_sw_axis(d[9] | ((d[10] & 0x0F) << 8), 0);
    s->analog_ry = pad_sw_axis((d[10] >> 4) | (d[11] << 4), 1);
    s->trigger_l2 = (x & CELL_PAD_CTRL_L2) ? 255 : 0;
    s->trigger_r2 = (x & CELL_PAD_CTRL_R2) ? 255 : 0;
}

/* Bluetooth "simple" 0x3F report, until the 0x30 mode switch takes. */
static void pad_parse_switch3f(PadHostState* s, const u8* d)
{
    u16 x = pad_dpad_btns(pad_hat_to_dpad(d[3] & 0x0F));
    if (d[1] & 0x01) x |= CELL_PAD_CTRL_CROSS;     /* B */
    if (d[1] & 0x02) x |= CELL_PAD_CTRL_CIRCLE;    /* A */
    if (d[1] & 0x04) x |= CELL_PAD_CTRL_SQUARE;    /* Y */
    if (d[1] & 0x08) x |= CELL_PAD_CTRL_TRIANGLE;  /* X */
    if (d[1] & 0x10) x |= CELL_PAD_CTRL_L1;
    if (d[1] & 0x20) x |= CELL_PAD_CTRL_R1;
    if (d[1] & 0x40) x |= CELL_PAD_CTRL_L2;
    if (d[1] & 0x80) x |= CELL_PAD_CTRL_R2;
    if (d[2] & 0x01) x |= CELL_PAD_CTRL_SELECT;
    if (d[2] & 0x02) x |= CELL_PAD_CTRL_START;
    if (d[2] & 0x04) x |= CELL_PAD_CTRL_L3;
    if (d[2] & 0x08) x |= CELL_PAD_CTRL_R3;
    s->buttons = x;
    s->analog_lx = pad_dz8(d[5]); s->analog_ly = pad_dz8(d[7]);
    s->analog_rx = pad_dz8(d[9]); s->analog_ry = pad_dz8(d[11]);
    s->trigger_l2 = (x & CELL_PAD_CTRL_L2) ? 255 : 0;
    s->trigger_r2 = (x & CELL_PAD_CTRL_R2) ? 255 : 0;
}

static u8 pad_generic_axis(PadHidDev* dv, USAGE u, char* rep, ULONG len, int* ok)
{
    ULONG v = 0;
    *ok = 0;
    if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, u, &v, dv->pp, rep, len)
            != HIDP_STATUS_SUCCESS) return 128;
    HIDP_VALUE_CAPS vc; USHORT n = 1;
    if (HidP_GetSpecificValueCaps(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, u, &vc, &n, dv->pp)
            != HIDP_STATUS_SUCCESS || !n) return 128;
    LONG lo = vc.LogicalMin, hi = vc.LogicalMax;
    if (hi <= lo) { lo = 0; hi = (LONG)((1u << vc.BitSize) - 1); }
    *ok = 1;
    float f = ((float)(LONG)v - (float)lo) / (float)(hi - lo);
    int r = (int)(f * 255.0f + 0.5f);
    return pad_dz8((u8)(r < 0 ? 0 : r > 255 ? 255 : r));
}

static void pad_parse_generic(PadHidDev* dv, char* rep, ULONG len)
{
    PadHostState* s = &dv->st;
    USAGE us[64]; ULONG n = 64;
    u16 x = 0;
    static const u16 bmap[12] = {
        CELL_PAD_CTRL_CROSS, CELL_PAD_CTRL_CIRCLE, CELL_PAD_CTRL_SQUARE, CELL_PAD_CTRL_TRIANGLE,
        CELL_PAD_CTRL_L1, CELL_PAD_CTRL_R1, CELL_PAD_CTRL_L2, CELL_PAD_CTRL_R2,
        CELL_PAD_CTRL_SELECT, CELL_PAD_CTRL_START, CELL_PAD_CTRL_L3, CELL_PAD_CTRL_R3 };
    /* Xbox (Bluetooth), Stadia and other Android-standard pads: A1 B2 X4 Y5 LB7 RB8
       L2 9, R2 10 (digital), Back/View 11, Start/Menu 12, Guide 13, LS 14, RS 15.
       Placed by position, like XInput: A=Cross B=Circle X=Square Y=Triangle. */
    static const u16 xmap[15] = {
        CELL_PAD_CTRL_CROSS, CELL_PAD_CTRL_CIRCLE, 0, CELL_PAD_CTRL_SQUARE,
        CELL_PAD_CTRL_TRIANGLE, 0, CELL_PAD_CTRL_L1, CELL_PAD_CTRL_R1,
        CELL_PAD_CTRL_L2, CELL_PAD_CTRL_R2, CELL_PAD_CTRL_SELECT, CELL_PAD_CTRL_START,
        0, CELL_PAD_CTRL_L3, CELL_PAD_CTRL_R3 };
    if (HidP_GetUsages(HidP_Input, HID_USAGE_PAGE_BUTTON, 0, us, &n, dv->pp, rep, len)
            == HIDP_STATUS_SUCCESS)
        for (ULONG i = 0; i < n; i++) {
            if (dv->xlayout) { if (us[i] >= 1 && us[i] <= 15) x |= xmap[us[i] - 1]; }
            else if (us[i] >= 1 && us[i] <= 12) x |= bmap[us[i] - 1];
        }
    int ok, okz, okrz;
    s->analog_lx = pad_generic_axis(dv, HID_USAGE_GENERIC_X, rep, len, &ok);
    s->analog_ly = pad_generic_axis(dv, HID_USAGE_GENERIC_Y, rep, len, &ok);
    u8 z  = pad_generic_axis(dv, HID_USAGE_GENERIC_Z,  rep, len, &okz);
    u8 rz = pad_generic_axis(dv, HID_USAGE_GENERIC_RZ, rep, len, &okrz);
    if (okz && okrz) { s->analog_rx = z; s->analog_ry = rz; }
    else {
        s->analog_rx = pad_generic_axis(dv, HID_USAGE_GENERIC_RX, rep, len, &ok);
        s->analog_ry = pad_generic_axis(dv, HID_USAGE_GENERIC_RY, rep, len, &ok);
    }
    ULONG hat = 0;
    HIDP_VALUE_CAPS vc; USHORT nv = 1;
    if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_GENERIC, 0, HID_USAGE_GENERIC_HATSWITCH,
                           &hat, dv->pp, rep, len) == HIDP_STATUS_SUCCESS
        && HidP_GetSpecificValueCaps(HidP_Input, HID_USAGE_PAGE_GENERIC, 0,
                                     HID_USAGE_GENERIC_HATSWITCH, &vc, &nv, dv->pp)
               == HIDP_STATUS_SUCCESS && nv)
        x |= pad_dpad_btns(pad_hat_to_dpad((int)hat - (int)vc.LogicalMin));
    int tl = (x & CELL_PAD_CTRL_L2) ? 255 : 0, tr = (x & CELL_PAD_CTRL_R2) ? 255 : 0;
    if (dv->xlayout) {   /* analog triggers: Simulation Brake (L2) / Accelerator (R2) */
        ULONG v;
        if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_SIMULATION, 0, 0xC5, &v, dv->pp,
                               rep, len) == HIDP_STATUS_SUCCESS) tl = v > 255 ? 255 : (int)v;
        if (HidP_GetUsageValue(HidP_Input, HID_USAGE_PAGE_SIMULATION, 0, 0xC4, &v, dv->pp,
                               rep, len) == HIDP_STATUS_SUCCESS) tr = v > 255 ? 255 : (int)v;
        if (tl > PAD_TRIGGER_THRESHOLD) x |= CELL_PAD_CTRL_L2;
        if (tr > PAD_TRIGGER_THRESHOLD) x |= CELL_PAD_CTRL_R2;
    }
    s->buttons = x;
    s->trigger_l2 = (u8)tl;
    s->trigger_r2 = (u8)tr;
}

/* Xbox/Android numbering has gaps at buttons 3 and 6 (C and Z on old Android pads). */
static int pad_hid_xlayout(PHIDP_PREPARSED_DATA pp)
{
    HIDP_BUTTON_CAPS bc[32]; USHORT nb = 32;
    if (HidP_GetButtonCaps(HidP_Input, bc, &nb, pp) != HIDP_STATUS_SUCCESS) return 0;
    int have[32] = { 0 };
    for (int i = 0; i < nb; i++) {
        if (bc[i].UsagePage != HID_USAGE_PAGE_BUTTON) continue;
        int lo = bc[i].IsRange ? bc[i].Range.UsageMin : bc[i].NotRange.Usage;
        int hi = bc[i].IsRange ? bc[i].Range.UsageMax : bc[i].NotRange.Usage;
        for (int u = lo; u <= hi && u < 32; u++) if (u >= 0) have[u] = 1;
    }
    return have[1] && have[2] && have[4] && have[5] && !have[3] && !have[6];
}

static void pad_hid_write(PadHidDev* dv, const u8* data, size_t n)
{
    u8 buf[128];
    size_t len = dv->out_len ? dv->out_len : n;
    if (len > sizeof buf) len = sizeof buf;
    memset(buf, 0, sizeof buf);
    memcpy(buf, data, n < len ? n : len);
    OVERLAPPED ov; memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    DWORD wr = 0;
    if (!WriteFile(dv->h, buf, (DWORD)len, &wr, &ov) && GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ov.hEvent, 200) != WAIT_OBJECT_0) CancelIo(dv->h);
        GetOverlappedResult(dv->h, &ov, &wr, FALSE);
    }
    CloseHandle(ov.hEvent);
}

static void pad_switch_subcmd(PadHidDev* dv, u8 cmd, u8 arg)
{
    u8 r[12] = { 0x01, (u8)(dv->sw_cnt++ & 0x0F),
                 0x00, 0x01, 0x40, 0x40, 0x00, 0x01, 0x40, 0x40, cmd, arg };
    pad_hid_write(dv, r, sizeof r);
}

static void pad_switch_init(PadHidDev* dv)
{
    if (!dv->sw_bt) {            /* USB: handshake, then stop the USB timeout */
        static const u8 c1[] = { 0x80, 0x02 }, c2[] = { 0x80, 0x04 };
        pad_hid_write(dv, c1, 2); Sleep(20);
        pad_hid_write(dv, c2, 2); Sleep(20);
    }
    pad_switch_subcmd(dv, 0x03, 0x30); Sleep(20);   /* full input report mode */
    pad_switch_subcmd(dv, 0x30, 0x01); Sleep(20);   /* player 1 light */
    pad_switch_subcmd(dv, 0x40, 0x01); Sleep(20);   /* motion sensors on */
    pad_switch_subcmd(dv, 0x48, 0x01);              /* vibration on */
}

/* Rumble for DualShock 4 and DualSense, in the report each takes over its
 * cable or Bluetooth. A Bluetooth report ends in a CRC32 over 0xA2 (HID
 * output) + the report; the pad ignores one that is wrong. */
static u32 pad_crc32(u32 c, const u8* d, size_t n)
{
    while (n--) {
        c ^= *d++;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c;
}

/* Fills r (at least 78 bytes, zeroed) and returns the report's length. */
static size_t pad_rumble_report(int kind, int bt, u8 seq, u8 large, u8 small_m, u8* r)
{
    size_t n;
    if (kind == HK_DS5) {
        u8* c = r + 1;                       /* the part both reports share */
        if (bt) { r[0] = 0x31; r[1] = (u8)(seq << 4); r[2] = 0x10; c = r + 3; }
        else r[0] = 0x02;
        c[0] = 0x03;                         /* motors like a DualShock's, not the haptics' sound */
        c[2] = small_m; c[3] = large;        /* lights, triggers: flags left 0 = not touched */
        n = bt ? 78 : 48;
    } else {
        u8* c = r + 1;
        if (bt) { r[0] = 0x11; r[1] = 0xC4; c = r + 3; }   /* HID + CRC, a report every 4 ms */
        else r[0] = 0x05;
        c[0] = 0x01;                         /* motors only */
        c[3] = small_m; c[4] = large;
        n = bt ? 78 : 32;
    }
    if (bt) {
        const u8 hdr = 0xA2;
        const u32 crc = ~pad_crc32(pad_crc32(0xFFFFFFFFu, &hdr, 1), r, 74);
        r[74] = (u8)crc; r[75] = (u8)(crc >> 8); r[76] = (u8)(crc >> 16); r[77] = (u8)(crc >> 24);
    }
    return n;
}

/* Switch Pro: both sides get the same wave, large motor -> the low band, small
 * -> the high band at half strength. The amplitude code stops at 100 (1.0);
 * higher ones exist and can damage the actuators. */
static u8 pad_switch_amp(float a)
{
    if (a <= 0.0f) return 0;
    if (a > 1.0f) a = 1.0f;
    const float c = a > 0.23f ? log2f(a * 8.7f) * 32.0f : a > 0.12f ? log2f(a * 17.0f) * 16.0f : a / 0.12f * 16.0f;
    return c < 1.0f ? 1 : c > 100.0f ? 100 : (u8)(c + 0.5f);
}
static size_t pad_rumble_switch(u8 cnt, u8 large, u8 small_m, u8* r)
{
    r[0] = 0x10; r[1] = cnt & 0x0F;
    u8 s[4] = { 0x00, 0x01, 0x40, 0x40 };                     /* neutral */
    if (large || small_m) {
        const u8 lo = pad_switch_amp((float)large / 255.0f), hi = pad_switch_amp((float)small_m / 510.0f);
        s[0] = 0x74; s[1] = (u8)(hi * 2);                     /* high band */
        s[2] = (u8)(0x3D | ((lo & 1) << 7)); s[3] = (u8)(0x40 + lo / 2);
    }
    memcpy(r + 2, s, 4); memcpy(r + 6, s, 4);
    return 10;
}

/* A generic pad whose descriptor has the "DC Enable Actuators" output, two
 * 16-bit levels, as the Stadia pad's does. */
static void pad_hid_find_motors(PadHidDev* dv)
{
    HIDP_VALUE_CAPS vc[32]; USHORT nv = 32;
    dv->act_id = 0;
    if (HidP_GetValueCaps(HidP_Output, vc, &nv, dv->pp) != HIDP_STATUS_SUCCESS) return;
    for (int i = 0; i < nv; i++) {
        const USAGE u = vc[i].IsRange ? vc[i].Range.UsageMin : vc[i].NotRange.Usage;
        if (vc[i].UsagePage != 0x0F || u != 0x97 || vc[i].BitSize != 16 || vc[i].ReportCount != 2) continue;
        dv->act_id = vc[i].ReportID; dv->act_link = vc[i].LinkCollection;
        return;
    }
}

static int pad_hid_has_motors(const PadHidDev* dv)
{
    return dv->kind == HK_DS4 || dv->kind == HK_DS5 || (dv->kind == HK_SWITCH && dv->pid == 0x2009)
        || (dv->kind == HK_GENERIC && dv->act_id);
}

/* From the reader thread, after each report and while it waits for one. The
 * write is not waited for, so input is never held up; a new level goes out
 * once the last one is through. Renewed while it runs (a Switch pad stops
 * within a moment, a DualShock 4 after some seconds) and stopped when the
 * title has not polled for PAD_RUMBLE_HOLD_MS. */
static volatile LONG s_hid_quit;
static void pad_hid_rumble_send(PadHidDev* dv)
{
    static volatile LONG said_ok, said_bad;
    if (!pad_hid_has_motors(dv)) return;
    const int sw = dv->kind == HK_SWITCH;
    const ULONGLONG now = GetTickCount64();
    LONG want = s_hid_quit ? 0 : dv->rumble;
    if (want && (LONGLONG)now - dv->rumble_at > PAD_RUMBLE_HOLD_MS) want = 0;
    if (want == dv->rumble_sent && !(want && now - dv->rumble_sent_at > (sw ? 45u : 2000u))) return;
    if (now - dv->rumble_sent_at < (sw ? 30u : 10u)) return;
    DWORD err = 0;
    if (dv->wbusy) {
        DWORD wr;
        if (!GetOverlappedResult(dv->h, &dv->wov, &wr, FALSE)) {
            err = GetLastError();
            if (err == ERROR_IO_INCOMPLETE) return;
        }
        dv->wbusy = 0;
    }
    if (!dv->wov.hEvent) dv->wov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!dv->wov.hEvent) return;
    memset(dv->wbuf, 0, sizeof dv->wbuf);
    const u8 large = (u8)(want >> 8), small_m = (u8)want;
    size_t n;
    if (sw) n = pad_rumble_switch(dv->sw_cnt++, large, small_m, dv->wbuf);
    else if (dv->kind == HK_GENERIC) {
        USHORT v[2] = { (USHORT)(large * 257u), (USHORT)(small_m * 257u) };
        n = dv->out_len;
        if (!n || n > sizeof dv->wbuf) return;
        dv->wbuf[0] = dv->act_id;
        if (HidP_SetUsageValueArray(HidP_Output, 0x0F, dv->act_link, 0x97, (PCHAR)v, sizeof v, dv->pp,
                                    (PCHAR)dv->wbuf, (ULONG)n) != HIDP_STATUS_SUCCESS) return;
    } else n = pad_rumble_report(dv->kind, dv->sw_bt, dv->rumble_seq++ & 15, large, small_m, dv->wbuf);
    if (dv->out_len > n && dv->out_len <= sizeof dv->wbuf) n = dv->out_len;   /* Windows wants the longest report's length */
    dv->rumble_sent = want;
    dv->rumble_sent_at = now;
    ResetEvent(dv->wov.hEvent);
    if (WriteFile(dv->h, dv->wbuf, (DWORD)n, NULL, &dv->wov)) dv->wbusy = 1;
    else { const DWORD e = GetLastError(); dv->wbusy = e == ERROR_IO_PENDING; if (!dv->wbusy) err = e; }
    if (dv->wbusy && !InterlockedExchange(&said_ok, 1)) {
        printf("[cellPad] rumble to the %s (%s)\n", dv->kind == HK_DS5 ? "DualSense" : dv->kind == HK_DS4 ? "DualShock 4" :
               sw ? "Switch Pro" : "generic pad's motors", dv->sw_bt || wcsstr(dv->path, L"00001812") ? "Bluetooth" : "USB");
        fflush(stdout);
    }
    if (err && err != ERROR_OPERATION_ABORTED && !InterlockedExchange(&said_bad, 1)) {
        printf("[cellPad] rumble to the controller failed (error %lu)\n", (unsigned long)err);
        fflush(stdout);
    }
}

/* WaitForSingleObject, with the rumble kept going: some pads report only when
 * something changes. */
static DWORD pad_hid_wait(PadHidDev* dv, HANDLE ev, DWORD ms)
{
    if (!pad_hid_has_motors(dv)) return WaitForSingleObject(ev, ms);
    const ULONGLONG end = GetTickCount64() + ms;
    for (;;) {
        const DWORD w = WaitForSingleObject(ev, 15);
        if (w != WAIT_TIMEOUT || GetTickCount64() >= end) return w;
        pad_hid_rumble_send(dv);
    }
}

/* Process exit: a Sony pad keeps its motors at what they were last sent. */
static void pad_hid_rumble_exit(void)
{
    InterlockedExchange(&s_hid_quit, 1);
    int on = 0;
    for (int i = 0; i < PAD_HID_MAX; i++) on |= s_hid[i].live && s_hid[i].rumble_sent;
    if (on) Sleep(60);      /* the reader threads send the stop */
}

static DWORD WINAPI pad_hid_reader(LPVOID arg)
{
    PadHidDev* dv = (PadHidDev*)arg;
    u8 buf[512];
    OVERLAPPED ov; memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (dv->kind == HK_SWITCH) pad_switch_init(dv);
    unsigned long long last_report = GetTickCount64(), sw_retry = GetTickCount64();
    int quiet_said = 0, quiet_now = 0;
    int sw_got30 = 0;
    for (;;) {
        DWORD rd = 0;
        ResetEvent(ov.hEvent);
        DWORD len = dv->in_len && dv->in_len <= sizeof buf ? dv->in_len : (DWORD)sizeof buf;
        if (!ReadFile(dv->h, buf, len, &rd, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            DWORD w = pad_hid_wait(dv, ov.hEvent, 500);
            /* A generic pad may report only when something changes (the Stadia pad over
             * Bluetooth sends nothing while held still), so its silence never means "let
             * go": keep the last report and keep waiting on the same read. Taken for idle
             * after 1.5 s, it lost every trigger and stick held steady. A pad that is
             * switched off ends the read with an error. */
            while (w == WAIT_TIMEOUT && dv->kind == HK_GENERIC) {
                if (!quiet_now && quiet_said < 20 && GetTickCount64() - last_report > 1500) {
                    EnterCriticalSection(&dv->cs);
                    const PadHostState q = dv->st;
                    LeaveCriticalSection(&dv->cs);
                    quiet_now = 1;
                    if (q.buttons || q.analog_lx != 128 || q.analog_ly != 128 || q.trigger_l2 || q.trigger_r2) {
                        quiet_said++;
                        printf("[cellPad] controller held still, no reports: kept (buttons 0x%04X, stick %d,%d, triggers %d,%d)\n",
                               q.buttons, q.analog_lx, q.analog_ly, q.trigger_l2, q.trigger_r2);
                        fflush(stdout);
                    }
                }
                w = pad_hid_wait(dv, ov.hEvent, 500);
            }
            if (w == WAIT_TIMEOUT) {
                CancelIo(dv->h);
                /* A report that came in just as the wait ran out is a report. */
                if (GetOverlappedResult(dv->h, &ov, &rd, TRUE) && rd >= 10) goto got;
                if (GetTickCount64() - last_report > 1500) {   /* silent: show as idle */
                    EnterCriticalSection(&dv->cs);
                    pad_host_release(&dv->st); dv->st.connected = 1; dv->has_mot = 0;
                    LeaveCriticalSection(&dv->cs);
                }
                if (dv->kind == HK_SWITCH && !sw_got30 && GetTickCount64() - sw_retry > 1000) {
                    sw_retry = GetTickCount64(); pad_switch_init(dv);
                }
                continue;
            }
            if (!GetOverlappedResult(dv->h, &ov, &rd, FALSE)) break;
        }
        if (rd < 10) continue;
    got:
        last_report = GetTickCount64();
        quiet_now = 0;
        PadHostState s = dv->st;
        int ok = 1;
        const u8 id = buf[0];
        short mot[4]; int has_mot = 0;
        switch (dv->kind) {
        case HK_DS4:
            if (id == 0x01 && rd >= 25)       has_mot = pad_motion_sony(buf + 13, mot);
            else if (id == 0x11 && rd >= 27)  has_mot = pad_motion_sony(buf + 15, mot);
            if (id == 0x01)       pad_parse_sony(&s, buf + 1, buf + 5, buf[8], buf[9]);
            else if (id == 0x11)  pad_parse_sony(&s, buf + 3, buf + 7, buf[10], buf[11]);
            else ok = 0;
            break;
        case HK_DS5:
            if (id == 0x01 && rd >= 64)       has_mot = pad_motion_sony(buf + 16, mot);
            else if (id == 0x31 && rd >= 29)  has_mot = pad_motion_sony(buf + 17, mot);
            if (id == 0x01 && rd >= 64) pad_parse_sony(&s, buf + 1, buf + 8, buf[5], buf[6]);
            else if (id == 0x01)        pad_parse_sony(&s, buf + 1, buf + 5, buf[8], buf[9]);
            else if (id == 0x31)        pad_parse_sony(&s, buf + 2, buf + 9, buf[6], buf[7]);
            else ok = 0;
            break;
        case HK_SWITCH:
            if (id == 0x30 && rd >= 25)       has_mot = pad_motion_switch(buf + 13, mot);
            if (id == 0x30 || id == 0x21) { pad_parse_switch30(&s, buf); sw_got30 = 1; }
            else if (id == 0x3F)          pad_parse_switch3f(&s, buf);
            else ok = 0;
            break;
        default:
            EnterCriticalSection(&dv->cs);
            pad_parse_generic(dv, (char*)buf, rd);
            LeaveCriticalSection(&dv->cs);
            pad_hid_rumble_send(dv);
            continue;
        }
        if (!ok) continue;
        s.connected = 1;
        EnterCriticalSection(&dv->cs);
        dv->st = s;
        if (has_mot) { memcpy(dv->mot, mot, sizeof mot); dv->has_mot = 1; }
        LeaveCriticalSection(&dv->cs);
        pad_hid_rumble_send(dv);
    }
    CloseHandle(ov.hEvent);
    if (dv->wbusy) { DWORD wr; CancelIoEx(dv->h, &dv->wov); GetOverlappedResult(dv->h, &dv->wov, &wr, TRUE); dv->wbusy = 0; }
    if (dv->wov.hEvent) { CloseHandle(dv->wov.hEvent); dv->wov.hEvent = NULL; }
    CloseHandle(dv->h); dv->h = INVALID_HANDLE_VALUE;
    if (dv->pp) { HidD_FreePreparsedData(dv->pp); dv->pp = NULL; }
    printf("[cellPad] HID pad gone: %ls\n", dv->path); fflush(stdout);
    InterlockedExchange(&dv->live, 0);
    return 0;
}

static int pad_hid_classify(USHORT vid, USHORT pid, const WCHAR* path, USHORT page, USHORT usage)
{
    if (vid == 0x28DE) return 0;                         /* Valve / Steam virtual */
    if (pad_wheel_claims_hid(vid, pid)) return 0;        /* read as a wheel (MS_WHEEL=1) */
    if (wcsstr(path, L"IG_") || wcsstr(path, L"ig_")) return 0;   /* XInput pad: read there */
    if (vid == 0x054C) {
        if (pid == 0x05C4 || pid == 0x09CC || pid == 0x0BA0) return HK_DS4;
        if (pid == 0x0CE6 || pid == 0x0DF2) return HK_DS5;
    }
    if (vid == 0x057E && (pid == 0x2009 || pid == 0x2017 || pid == 0x2069)) return HK_SWITCH;
    if (page == HID_USAGE_PAGE_GENERIC &&
        (usage == HID_USAGE_GENERIC_GAMEPAD || usage == HID_USAGE_GENERIC_JOYSTICK))
        return HK_GENERIC;
    return 0;
}

static void pad_hid_scan(void)
{
    GUID g; HidD_GetHidGuid(&g);
    HDEVINFO di = SetupDiGetClassDevsW(&g, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) return;
    SP_DEVICE_INTERFACE_DATA ifd; ifd.cbSize = sizeof ifd;
    for (DWORD k = 0; SetupDiEnumDeviceInterfaces(di, NULL, &g, k, &ifd); k++) {
        union { SP_DEVICE_INTERFACE_DETAIL_DATA_W d; u8 raw[sizeof(DWORD) + 600 * sizeof(WCHAR)]; } det;
        det.d.cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(di, &ifd, &det.d, sizeof det, NULL, NULL)) continue;
        const WCHAR* path = det.d.DevicePath;
        if (wcslen(path) >= 260) continue;
        int known = 0;
        for (int i = 0; i < PAD_HID_MAX; i++)
            if (s_hid[i].live && !_wcsicmp(s_hid[i].path, path)) { known = 1; break; }
        if (known) continue;

        HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED, NULL);
        if (h == INVALID_HANDLE_VALUE)        /* some pads refuse write access */
            h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                            OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES at; at.Size = sizeof at;
        PHIDP_PREPARSED_DATA pp = NULL; HIDP_CAPS caps; memset(&caps, 0, sizeof caps);
        int kind = 0;
        if (HidD_GetAttributes(h, &at) && HidD_GetPreparsedData(h, &pp)) {
            HidP_GetCaps(pp, &caps);
            kind = pad_hid_classify(at.VendorID, at.ProductID, path, caps.UsagePage, caps.Usage);
        }
        if (!kind) { if (pp) HidD_FreePreparsedData(pp); CloseHandle(h); continue; }
        int slot = -1;
        for (int i = 0; i < PAD_HID_MAX; i++) if (!s_hid[i].live) { slot = i; break; }
        if (slot < 0) { HidD_FreePreparsedData(pp); CloseHandle(h); break; }
        PadHidDev* dv = &s_hid[slot];
        EnterCriticalSection(&dv->cs);
        wcscpy(dv->path, path);
        dv->kind = kind; dv->h = h;
        dv->vid = at.VendorID; dv->pid = at.ProductID;
        dv->in_len = caps.InputReportByteLength; dv->out_len = caps.OutputReportByteLength;
        dv->xlayout = 0; dv->has_mot = 0;
        if (kind == HK_GENERIC) {
            dv->pp = pp;
            const char* xl = getenv("PAD_HID_XLAYOUT");   /* 0 = old 1..12 map, 1 = force */
            pad_hid_find_motors(dv);
            dv->xlayout = xl ? atoi(xl) != 0 : pad_hid_xlayout(pp);
        } else { HidD_FreePreparsedData(pp); dv->pp = NULL; }
        dv->sw_bt = (wcsstr(path, L"00001124") || wcsstr(path, L"{00001124")) ? 1 : 0;
        if ((kind == HK_DS4 || kind == HK_DS5) && caps.InputReportByteLength > 64) dv->sw_bt = 1;   /* Wine's paths do not say */
        if (kind == HK_SWITCH && caps.InputReportByteLength != 64) dv->sw_bt = 1;
        pad_host_release(&dv->st); dv->st.connected = 1; dv->has_mot = 0;
        InterlockedIncrement(&dv->gen);
        dv->rumble = 0; dv->rumble_sent = 0; dv->rumble_sent_at = 0; dv->wbusy = 0;
        dv->prev_btn = 0; dv->prev_lx = dv->prev_ly = 128;
        LeaveCriticalSection(&dv->cs);
        InterlockedExchange(&dv->live, 1);
        static const char* const kn[] = { "", "DualShock 4", "DualSense", "Switch Pro", "generic HID" };
        printf("[cellPad] HID pad: %s%s (VID %04X PID %04X)\n", kn[kind],
               dv->xlayout ? ", Xbox layout" : "", at.VendorID, at.ProductID);
        fflush(stdout);
        HANDLE th = CreateThread(NULL, 0, pad_hid_reader, dv, 0, NULL);
        if (th) CloseHandle(th); else InterlockedExchange(&dv->live, 0);
        if (kind == HK_GENERIC && !dv->act_id) pad_ff_start();
    }
    SetupDiDestroyDeviceInfoList(di);
}

static DWORD WINAPI pad_hid_manager(LPVOID arg)
{
    (void)arg;
    for (;;) { pad_hid_scan(); Sleep(2000); }
    return 0;
}

/* --------------------------------------------------------------- keyboard */

static volatile u8 s_kb_down[256];
static volatile LONG s_kb_hooked;

static int pad_allow_injected(void)
{
    static int allow = -1;
    if (allow < 0) allow = getenv("PAD_ALLOW_INJECTED") ? 1 : 0;
    return allow;
}

/* True while one of our windows is the foreground window. Controller mappers
 * (Steam Input's desktop layout, DS4Windows, ...) turn the pad into synthetic
 * mouse/keyboard events system-wide; while the game is focused those events
 * would drive Windows (cursor, clicks, Win/Alt keys) behind the game, so the
 * hooks swallow them then. Real devices are never touched. */
static int pad_game_foreground(void)
{
    HWND w = GetForegroundWindow();
    DWORD pid = 0;
    if (w) GetWindowThreadProcessId(w, &pid);
    return pid != 0 && pid == GetCurrentProcessId();
}

static LRESULT CALLBACK pad_kb_hook(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        const KBDLLHOOKSTRUCT* k = (const KBDLLHOOKSTRUCT*)lp;
        const int allow = pad_allow_injected();
        if (!allow && (k->flags & LLKHF_INJECTED) && pad_game_foreground())
            return 1;
        if (k->vkCode < 256 && (allow || !(k->flags & LLKHF_INJECTED))) {
            const int down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            s_kb_down[k->vkCode] = (u8)down;
            /* Generic VK_SHIFT/CONTROL/MENU too, the key map uses them. */
            if (k->vkCode == VK_LSHIFT || k->vkCode == VK_RSHIFT) s_kb_down[VK_SHIFT] = (u8)down;
            if (k->vkCode == VK_LCONTROL || k->vkCode == VK_RCONTROL) s_kb_down[VK_CONTROL] = (u8)down;
            if (k->vkCode == VK_LMENU || k->vkCode == VK_RMENU) s_kb_down[VK_MENU] = (u8)down;
        }
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static LRESULT CALLBACK pad_mouse_hook(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION) {
        const MSLLHOOKSTRUCT* m = (const MSLLHOOKSTRUCT*)lp;
        if ((m->flags & LLMHF_INJECTED) && !pad_allow_injected() && pad_game_foreground())
            return 1;
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static DWORD WINAPI pad_kb_thread(LPVOID arg)
{
    (void)arg;
    HHOOK hk = SetWindowsHookExW(WH_KEYBOARD_LL, pad_kb_hook, GetModuleHandleW(NULL), 0);
    if (!hk) { printf("[cellPad] keyboard hook failed: injected keys are not filtered\n"); return 0; }
    HHOOK hm = SetWindowsHookExW(WH_MOUSE_LL, pad_mouse_hook, GetModuleHandleW(NULL), 0);
    if (!hm) printf("[cellPad] mouse hook failed: injected mouse input is not filtered\n");
    InterlockedExchange(&s_kb_hooked, 1);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    if (hm) UnhookWindowsHookEx(hm);
    UnhookWindowsHookEx(hk);
    InterlockedExchange(&s_kb_hooked, 0);
    return 0;
}

/* Key state for the keyboard fallback: from the hook when it runs (physical
 * keys only), else GetAsyncKeyState. */
static int pad_key_down(int vk)
{
    if (s_kb_hooked) return s_kb_down[vk & 0xFF] != 0;
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

/* --------------------------------------------------------------- glue */

static void pad_host_ext_init(void)
{
    static int done = 0;
    if (done) return;
    done = 1;
    pad_steamfilter_load();
    atexit(pad_hid_rumble_exit);
    InitializeCriticalSection(&s_hid_list_cs);
    for (int i = 0; i < PAD_HID_MAX; i++) {
        InitializeCriticalSection(&s_hid[i].cs);
        s_hid[i].h = INVALID_HANDLE_VALUE;
    }
    s_hid_off = getenv("PAD_NO_HID") ? 1 : 0;
    if (!s_hid_off) { HANDLE t = CreateThread(NULL, 0, pad_hid_manager, NULL, 0, NULL); if (t) CloseHandle(t); }
    if (!getenv("PAD_NO_KEYBOARD")) {
        HANDLE t = CreateThread(NULL, 0, pad_kb_thread, NULL, 0, NULL); if (t) CloseHandle(t);
    }
    const char* g = getenv("PAD_GLYPHS");
    s_glyph_forced = -1;
    if (g) {
        if (!_stricmp(g, "kbm")) s_glyph_forced = GK_KBM;
        else if (!_stricmp(g, "xbox")) s_glyph_forced = GK_XBOX;
        else if (!_stricmp(g, "ps")) s_glyph_forced = GK_PS;
        else if (!_stricmp(g, "switch")) s_glyph_forced = GK_SWITCH;
        else if (!_stricmp(g, "generic")) s_glyph_forced = GK_GENERIC;
    }
}

static int pad_state_active(const PadHostState* s, u16 prev_btn)
{
    if ((s->buttons & ~prev_btn) != 0) return 1;     /* a new press */
    int d = (int)s->analog_lx - 128, e = (int)s->analog_ly - 128;
    int f = (int)s->analog_rx - 128, g = (int)s->analog_ry - 128;
    return d * d > 60 * 60 || e * e > 60 * 60 || f * f > 60 * 60 || g * g > 60 * 60
        || s->trigger_l2 > 100 || s->trigger_r2 > 100;
}

static int pad_hid_glyph(const PadHidDev* dv)
{
    int kind = dv->kind;
    if (kind == HK_GENERIC && dv->xlayout) return GK_XBOX;
    return kind == HK_DS4 || kind == HK_DS5 ? GK_PS : kind == HK_SWITCH ? GK_SWITCH : GK_GENERIC;
}

/* HID pads into the ports XInput left empty, in slot order. */
static void pad_poll_hid(void)
{
    if (s_hid_off) return;
    int port = 0;
    for (int i = 0; i < PAD_HID_MAX; i++) {
        PadHidDev* dv = &s_hid[i];
        if (!dv->live) continue;
        if (pad_wheel_claims_hid(dv->vid, dv->pid)) continue;   /* claimed by the wheel since */
        while (port < PAD_MAX_HOST_PORTS && s_host_state[port].connected && !s_port_stale[port]) port++;
        if (port >= PAD_MAX_HOST_PORTS) return;
        PadHostState s;
        EnterCriticalSection(&dv->cs);
        s = dv->st;
        LeaveCriticalSection(&dv->cs);
        if (pad_state_active(&s, dv->prev_btn)) pad_glyph_touch(pad_hid_glyph(dv));
        dv->prev_btn = s.buttons;
        const u16 b = s.buttons;
        s.press_up = (b & CELL_PAD_CTRL_UP) ? 255 : 0;
        s.press_down = (b & CELL_PAD_CTRL_DOWN) ? 255 : 0;
        s.press_left = (b & CELL_PAD_CTRL_LEFT) ? 255 : 0;
        s.press_right = (b & CELL_PAD_CTRL_RIGHT) ? 255 : 0;
        s.press_triangle = (b & CELL_PAD_CTRL_TRIANGLE) ? 255 : 0;
        s.press_circle = (b & CELL_PAD_CTRL_CIRCLE) ? 255 : 0;
        s.press_cross = (b & CELL_PAD_CTRL_CROSS) ? 255 : 0;
        s.press_square = (b & CELL_PAD_CTRL_SQUARE) ? 255 : 0;
        s.press_l1 = (b & CELL_PAD_CTRL_L1) ? 255 : 0;
        s.press_r1 = (b & CELL_PAD_CTRL_R1) ? 255 : 0;
        s.connected = 1;
        s_host_state[port] = s;
        s_raw_gk[port] = pad_hid_glyph(dv);
        s_port_slot[port] = PAD_SLOT_HID + i;
        s_port_stale[port] = 0;
        port++;
    }
}

/* The end of a poll, the controllers in their places: each HID pad gets the
 * rumble of the port it plays, none if it plays none. */
/* The motion words of the HID pad that plays port p; 0 = it has none. */
static int pad_hid_motion(int p, short out[4])
{
    const int i = s_port_slot[p] - PAD_SLOT_HID;
    if (s_port_xi[p] || i < 0 || i >= PAD_HID_MAX || !s_hid[i].live) return 0;
    EnterCriticalSection(&s_hid[i].cs);
    const int ok = s_hid[i].has_mot;
    if (ok) memcpy(out, s_hid[i].mot, sizeof s_hid[i].mot);
    LeaveCriticalSection(&s_hid[i].cs);
    return ok;
}

static void pad_hid_rumble_poll(void)
{
    LONG want[PAD_HID_MAX] = {0};
    for (int p = 0; p < PAD_MAX_HOST_PORTS; p++) {
        const int i = s_port_slot[p] - PAD_SLOT_HID;
        if (s_port_xi[p] || i < 0 || i >= PAD_HID_MAX || !s_host_state[p].connected) continue;
        want[i] = ((s_rumble[p].lo >> 8) << 8) | (s_rumble[p].hi >> 8);
    }
    for (int i = 0; i < PAD_HID_MAX; i++) {
        s_hid[i].rumble_at = (LONGLONG)GetTickCount64();
        s_hid[i].rumble = want[i];
    }
}

/* Keyboard state merged into port 0: a pad there keeps working, and the
 * keyboard is usable beside it. Stick values from keys win only when a key
 * steers; buttons are OR'd. */
static void pad_merge_keyboard(PadHostState* pad, const PadHostState* kb)
{
    pad->buttons |= kb->buttons;
    if (kb->analog_lx != 128) pad->analog_lx = kb->analog_lx;
    if (kb->analog_ly != 128) pad->analog_ly = kb->analog_ly;
    if (kb->trigger_l2 > pad->trigger_l2) pad->trigger_l2 = kb->trigger_l2;
    if (kb->trigger_r2 > pad->trigger_r2) pad->trigger_r2 = kb->trigger_r2;
    const u16 b = kb->buttons;
    if (b & CELL_PAD_CTRL_UP) pad->press_up = 255;
    if (b & CELL_PAD_CTRL_DOWN) pad->press_down = 255;
    if (b & CELL_PAD_CTRL_LEFT) pad->press_left = 255;
    if (b & CELL_PAD_CTRL_RIGHT) pad->press_right = 255;
    if (b & CELL_PAD_CTRL_TRIANGLE) pad->press_triangle = 255;
    if (b & CELL_PAD_CTRL_CIRCLE) pad->press_circle = 255;
    if (b & CELL_PAD_CTRL_CROSS) pad->press_cross = 255;
    if (b & CELL_PAD_CTRL_SQUARE) pad->press_square = 255;
    if (b & CELL_PAD_CTRL_L1) pad->press_l1 = 255;
    if (b & CELL_PAD_CTRL_R1) pad->press_r1 = 255;
}

int cellPad_host_glyph_kind(void);
/* In split screen the icons are the players' own devices, from their places, and never follow
 * what was touched last: player p's (0-based) in that player's view, player 1's in what is
 * drawn once for all (the menus, which player 1 works). A place keeps its device's icons
 * when the device is away for a moment. */
static int pad_glyph_split(void) { return cellPad_split_on && cellPad_split_on(); }
int cellPad_host_glyph_kind_player(int p)
{
    if (s_glyph_forced >= 0) return s_glyph_forced;
    if (p >= 0 && p < PAD_MAX_HOST_PORTS && pad_glyph_split()) return s_port_gk[p];
    return cellPad_host_glyph_kind();
}

int cellPad_host_glyph_kind(void)
{
    if (s_glyph_forced >= 0) return s_glyph_forced;
    if (pad_glyph_split()) return s_port_gk[0];
    LONG k = s_glyph_kind;
    if (k >= 0) return (int)k;
    /* Nothing touched yet: the first connected pad, else the keyboard. */
    for (int i = 0; i < PAD_MAX_HOST_PORTS; i++)
        if (s_host_state[i].connected && s_port_xi[i]) return GK_XBOX;
    for (int i = 0; i < PAD_HID_MAX; i++)
        if (s_hid[i].live) return pad_hid_glyph(&s_hid[i]);
    return GK_KBM;
}
