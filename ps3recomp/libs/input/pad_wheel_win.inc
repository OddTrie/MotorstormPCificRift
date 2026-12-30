/*
 * ps3recomp - experimental steering wheel support (DirectInput), included by cellPad.c
 * on Windows after pad_host_win.inc. Also runs under Proton/Wine, whose dinput8 reads
 * the wheel through winebus (SDL / hidraw) and plays force feedback through it.
 *
 * Off unless MS_WHEEL=1 (the launcher's Wheel settings set it). With it on:
 *  - A wheel thread finds the first DirectInput game controller whose device type is
 *    "driving" (or whose name contains MS_WHEEL_DEVICE), reads it at ~250 Hz and keeps
 *    the mapped steering, gas, brake and clutch as floats.
 *  - The title asks for them through cellPad_wheel_axis() (MotorStorm: its
 *    JoyStickControls getters, src/autopilot.cpp), so steering reaches the car at the
 *    wheel's full resolution, not through the 8-bit left stick.
 *  - Wheel buttons and the hat are OR'd into port 0, like the keyboard.
 *  - Force feedback: a centring spring that grows with speed (cellPad_wheel_speed),
 *    a light damper, and the title's rumble (cellPadSetActDirect) as a sine effect.
 *  - The wheel is taken away from the generic HID pad path, which would otherwise
 *    read it as a stick.
 *
 * Settings (environment):
 *  MS_WHEEL_DEGREES   lock-to-lock rotation that gives full steering (default 360)
 *  MS_WHEEL_RANGE     the rotation the wheel's driver is set to (default 900)
 *  MS_WHEEL_DEADZONE  centre deadzone in percent of full steering (default 2)
 *  MS_WHEEL_PEDAL_CURVE  pedal exponent: 1 linear, 2 soft start (default 1)
 *  MS_WHEEL_FF        force feedback strength in percent, 0 = off (default 60)
 *  MS_WHEEL_LOG       file for the tester log (raw axes, mapping, FF output)
 *  MS_WHEEL_LOG_MS    log interval (default 50)
 *  MS_WHEEL_DEVICE    part of the device name to use (also a non-"driving" device)
 *  MS_WHEEL_AXES      e.g. "steer=X,gas=Y,brake=RZ,clutch=S0"; axes X Y Z RX RY RZ
 *                     S0 S1, "none"; a pedal prefixed '-' rests at the top of its
 *                     range, '+' at the bottom, otherwise it is guessed at start
 *  MS_WHEEL_BUTTONS   e.g. "1=cross,2=square,5=r1" (DirectInput button numbers, from 1);
 *                     targets cross circle square triangle l1 r1 l2 r2 l3 r3 select
 *                     start up down left right lean_fwd lean_back none
 *  MS_WHEEL_STEER_SIGN  -1 flips the steering sent to the game
 *  MS_WHEEL_CLUTCH    "handbrake": the clutch pedal drives the handbrake
 *  MS_WHEEL_PADAXES   1: also put steering/pedals on the left stick and L2/R2 (8-bit)
 *  MS_WHEEL_SIM       test without a wheel: "1" sweeps the steering and holds the
 *                     gas, "right"/"left" hold half steering; no device is opened
 */

#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <stdarg.h>
#include <ctype.h>
#pragma comment(lib, "dinput8.lib")
#pragma comment(lib, "dxguid.lib")

enum { WA_X, WA_Y, WA_Z, WA_RX, WA_RY, WA_RZ, WA_S0, WA_S1, WA_N, WA_NONE = -1 };
static const char* const s_wa_name[WA_N] = { "X", "Y", "Z", "RX", "RY", "RZ", "S0", "S1" };
enum { WT_NONE = 0, WT_LEAN_FWD = 0x10000, WT_LEAN_BACK = 0x20000 };
#define WHEEL_BTN_MAX 32

typedef struct {
    /* settings */
    int   on, sim, padaxes, clutch_hb;
    float degrees, range, deadzone, curve, ff, steer_sign;
    int   ax_steer, ax_gas, ax_brake, ax_clutch;
    int   pedal_rest[3];        /* gas, brake, clutch: 1 rests high, 0 low, -1 guess */
    u32   btn_map[WHEEL_BTN_MAX];
    char  want_name[128];
    FILE* log;
    int   log_ms;
    /* live, under cs */
    CRITICAL_SECTION cs;
    int   present;              /* device (or the simulation) is giving data */
    float steer, gas, brake, clutch;
    u16   buttons;
    int   lean;                 /* -1 back, 0, 1 forward */
    long  raw[WA_N];
    DWORD pov;
    u32   rawbtn;
    float speed_mps;
    unsigned long long speed_ms;
    u8    rumble_small, rumble_large;
    /* what the game got, for the log */
    volatile LONG calls[6];
    float last_out[6];
} PadWheel;
static PadWheel s_wheel;
static volatile LONG s_wheel_vidpid;    /* VID | PID << 16 of the open wheel, 0 = none */

static void wheel_log(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char b[1024];
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    printf("[wheel] %s\n", b); fflush(stdout);
    if (s_wheel.log) { fprintf(s_wheel.log, "# %s\n", b); fflush(s_wheel.log); }
}

static float wheel_envf(const char* n, float def)
{
    const char* e = getenv(n);
    return (e && *e) ? (float)atof(e) : def;
}

static int wheel_axis_by_name(const char* s)
{
    for (int i = 0; i < WA_N; i++) if (!_stricmp(s, s_wa_name[i])) return i;
    if (!_stricmp(s, "SLIDER") || !_stricmp(s, "SLIDER0")) return WA_S0;
    if (!_stricmp(s, "SLIDER1")) return WA_S1;
    return WA_NONE;
}

static u32 wheel_target_by_name(const char* s)
{
    static const struct { const char* n; u32 v; } t[] = {
        { "cross", CELL_PAD_CTRL_CROSS }, { "circle", CELL_PAD_CTRL_CIRCLE },
        { "square", CELL_PAD_CTRL_SQUARE }, { "triangle", CELL_PAD_CTRL_TRIANGLE },
        { "l1", CELL_PAD_CTRL_L1 }, { "r1", CELL_PAD_CTRL_R1 }, { "l2", CELL_PAD_CTRL_L2 },
        { "r2", CELL_PAD_CTRL_R2 }, { "l3", CELL_PAD_CTRL_L3 }, { "r3", CELL_PAD_CTRL_R3 },
        { "select", CELL_PAD_CTRL_SELECT }, { "start", CELL_PAD_CTRL_START },
        { "up", CELL_PAD_CTRL_UP }, { "down", CELL_PAD_CTRL_DOWN },
        { "left", CELL_PAD_CTRL_LEFT }, { "right", CELL_PAD_CTRL_RIGHT },
        { "lean_fwd", WT_LEAN_FWD }, { "lean_back", WT_LEAN_BACK }, { "none", WT_NONE } };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) if (!_stricmp(s, t[i].n)) return t[i].v;
    return WT_NONE;
}

static void wheel_parse_axes(const char* spec)
{
    char buf[256]; strncpy(buf, spec, sizeof buf - 1); buf[sizeof buf - 1] = 0;
    for (char* tok = strtok(buf, ",; "); tok; tok = strtok(NULL, ",; ")) {
        char* eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        const char* v = eq + 1;
        int rest = -1;
        if (*v == '-') { rest = 1; v++; } else if (*v == '+') { rest = 0; v++; }
        const int a = wheel_axis_by_name(v);
        if (!_stricmp(tok, "steer")) s_wheel.ax_steer = a;
        else if (!_stricmp(tok, "gas")) { s_wheel.ax_gas = a; s_wheel.pedal_rest[0] = rest; }
        else if (!_stricmp(tok, "brake")) { s_wheel.ax_brake = a; s_wheel.pedal_rest[1] = rest; }
        else if (!_stricmp(tok, "clutch")) { s_wheel.ax_clutch = a; s_wheel.pedal_rest[2] = rest; }
    }
}

static void wheel_parse_buttons(const char* spec)
{
    char buf[512]; strncpy(buf, spec, sizeof buf - 1); buf[sizeof buf - 1] = 0;
    for (char* tok = strtok(buf, ",; "); tok; tok = strtok(NULL, ",; ")) {
        char* eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        const int n = atoi(tok);
        if (n >= 1 && n <= WHEEL_BTN_MAX) s_wheel.btn_map[n - 1] = wheel_target_by_name(eq + 1);
    }
}

/* ------------------------------------------------------------- mapping */

/* Steering from the raw X (0..65535, centre 32768). */
static float wheel_map_steer(long raw)
{
    float s = ((float)raw - 32767.5f) / 32767.5f;            /* -1..1 over the driver's range */
    s *= s_wheel.range / s_wheel.degrees;                    /* full steer at +-degrees/2 */
    const float d = s_wheel.deadzone;
    const float a = fabsf(s);
    if (a <= d) return 0.0f;
    s = (s < 0 ? -1.0f : 1.0f) * (a - d) / (1.0f - d);
    return s < -1.0f ? -1.0f : s > 1.0f ? 1.0f : s;
}

/* Pedal 0..1. rest_high: the pedal reads 65535 released and 0 pressed. */
static float wheel_map_pedal(long raw, int rest_high)
{
    float p = (float)raw / 65535.0f;
    if (rest_high) p = 1.0f - p;
    p = (p - 0.03f) / 0.97f;                                 /* resting slack */
    if (p <= 0.0f) return 0.0f;
    if (p > 1.0f) p = 1.0f;
    return s_wheel.curve == 1.0f ? p : powf(p, s_wheel.curve);
}

/* Raw state -> mapped values; called with a fresh state from the device or the simulation. */
static void wheel_apply(const long raw[WA_N], DWORD pov, u32 rawbtn, int* rest_guess)
{
    float v[4] = { 0, 0, 0, 0 };
    if (s_wheel.ax_steer != WA_NONE) v[0] = wheel_map_steer(raw[s_wheel.ax_steer]);
    const int pa[3] = { s_wheel.ax_gas, s_wheel.ax_brake, s_wheel.ax_clutch };
    for (int k = 0; k < 3; k++) {
        if (pa[k] == WA_NONE) continue;
        if (rest_guess[k] < 0) {               /* first sample: the pedal is assumed released */
            rest_guess[k] = raw[pa[k]] > 32767;
            wheel_log("%s pedal on %s rests %s (raw %ld)", k == 0 ? "gas" : k == 1 ? "brake" : "clutch",
                      s_wa_name[pa[k]], rest_guess[k] ? "high" : "low", raw[pa[k]]);
        }
        v[1 + k] = wheel_map_pedal(raw[pa[k]], rest_guess[k]);
    }
    u16 b = 0; int lean = 0;
    for (int i = 0; i < WHEEL_BTN_MAX; i++) {
        if (!(rawbtn & (1u << i))) continue;
        const u32 t = s_wheel.btn_map[i];
        if (t == WT_LEAN_FWD) lean = 1;
        else if (t == WT_LEAN_BACK) lean = -1;
        else b |= (u16)t;
    }
    if (LOWORD(pov) != 0xFFFF) {               /* hundredths of a degree, clockwise from up */
        const int h = (int)(((pov + 2250) % 36000) / 4500);
        b |= pad_dpad_btns(pad_hat_to_dpad(h));
    }
    EnterCriticalSection(&s_wheel.cs);
    s_wheel.present = 1;
    s_wheel.steer = v[0] * s_wheel.steer_sign;
    s_wheel.gas = v[1]; s_wheel.brake = v[2]; s_wheel.clutch = v[3];
    s_wheel.buttons = b; s_wheel.lean = lean;
    memcpy(s_wheel.raw, raw, sizeof s_wheel.raw);
    s_wheel.pov = pov; s_wheel.rawbtn = rawbtn;
    LeaveCriticalSection(&s_wheel.cs);
}

/* ------------------------------------------------------------- force feedback */

typedef struct {
    LPDIRECTINPUTDEVICE8W dev;
    LPDIRECTINPUTEFFECT spring, damper, sine;
    LONG spring_k, damper_k, sine_mag;   /* last sent */
    int ff;                              /* device opened exclusive with FF */
} WheelDev;

static LPDIRECTINPUTEFFECT wheel_fx_create(WheelDev* w, REFGUID g, void* params, DWORD cb, const char* what)
{
    DWORD axes[1] = { DIJOFS_X };
    LONG dir[1] = { 0 };
    DIEFFECT e; memset(&e, 0, sizeof e);
    e.dwSize = sizeof e;
    e.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
    e.dwDuration = INFINITE;
    e.dwGain = DI_FFNOMINALMAX;
    e.dwTriggerButton = DIEB_NOTRIGGER;
    e.cAxes = 1; e.rgdwAxes = axes; e.rglDirection = dir;
    e.cbTypeSpecificParams = cb; e.lpvTypeSpecificParams = params;
    LPDIRECTINPUTEFFECT fx = NULL;
    HRESULT hr = IDirectInputDevice8_CreateEffect(w->dev, g, &e, &fx, NULL);
    if (FAILED(hr)) { wheel_log("FF: %s effect not created (0x%08lX)", what, (unsigned long)hr); return NULL; }
    hr = IDirectInputEffect_Start(fx, 1, 0);
    wheel_log("FF: %s effect created%s", what, FAILED(hr) ? ", start failed" : "");
    return fx;
}

static void wheel_fx_release(WheelDev* w)
{
    LPDIRECTINPUTEFFECT* f[3] = { &w->spring, &w->damper, &w->sine };
    for (int i = 0; i < 3; i++)
        if (*f[i]) { IDirectInputEffect_Stop(*f[i]); IDirectInputEffect_Release(*f[i]); *f[i] = NULL; }
}

static void wheel_fx_setup(WheelDev* w)
{
    DICONDITION c; memset(&c, 0, sizeof c);
    c.dwPositiveSaturation = c.dwNegativeSaturation = DI_FFNOMINALMAX;
    w->spring = wheel_fx_create(w, &GUID_Spring, &c, sizeof c, "spring");
    w->damper = wheel_fx_create(w, &GUID_Damper, &c, sizeof c, "damper");
    DIPERIODIC p; memset(&p, 0, sizeof p);
    p.dwPeriod = 50000;
    w->sine = wheel_fx_create(w, &GUID_Sine, &p, sizeof p, "rumble (sine)");
    w->spring_k = w->damper_k = w->sine_mag = -1;
}

/* FF targets from speed and rumble; returns them for the log. */
static void wheel_ff_targets(LONG* spring, LONG* damper, LONG* sine, DWORD* period)
{
    EnterCriticalSection(&s_wheel.cs);
    float v = s_wheel.speed_mps;
    if (GetTickCount64() - s_wheel.speed_ms > 500) v = 0.0f;     /* no fresh speed: standing / menus */
    const u8 rs = s_wheel.rumble_small, rl = s_wheel.rumble_large;
    LeaveCriticalSection(&s_wheel.cs);
    if (cellPad_host_ui_state && cellPad_host_ui_state() != CELLPAD_UI_DRIVING) v = 0.0f;
    float f = v * 3.6f / 120.0f; if (f > 1.0f) f = 1.0f;          /* full spring from 120 km/h */
    const float g = s_wheel.ff;
    *spring = (LONG)(g * (0.12f + 0.88f * f) * DI_FFNOMINALMAX);
    *damper = (LONG)(g * (0.08f + 0.12f * f) * DI_FFNOMINALMAX);
    float m = (float)rl / 255.0f * 0.6f + (rs ? 0.25f : 0.0f);
    if (m > 1.0f) m = 1.0f;
    *sine = (LONG)(g * m * DI_FFNOMINALMAX);
    *period = rl ? 50000 : 25000;
}

static void wheel_ff_update(WheelDev* w, LONG spring, LONG damper, LONG sine, DWORD period)
{
    if (!w || !w->ff) return;
    if (w->spring && labs(spring - w->spring_k) > 150) {
        DICONDITION c; memset(&c, 0, sizeof c);
        c.lPositiveCoefficient = c.lNegativeCoefficient = spring;
        c.dwPositiveSaturation = c.dwNegativeSaturation = DI_FFNOMINALMAX;
        DIEFFECT e; memset(&e, 0, sizeof e); e.dwSize = sizeof e;
        e.cbTypeSpecificParams = sizeof c; e.lpvTypeSpecificParams = &c;
        HRESULT hr = IDirectInputEffect_SetParameters(w->spring, &e, DIEP_TYPESPECIFICPARAMS);
        if (FAILED(hr)) { static int n; if (n++ < 5) wheel_log("FF: spring update failed (0x%08lX)", (unsigned long)hr); }
        w->spring_k = spring;
    }
    if (w->damper && labs(damper - w->damper_k) > 150) {
        DICONDITION c; memset(&c, 0, sizeof c);
        c.lPositiveCoefficient = c.lNegativeCoefficient = damper;
        c.dwPositiveSaturation = c.dwNegativeSaturation = DI_FFNOMINALMAX;
        DIEFFECT e; memset(&e, 0, sizeof e); e.dwSize = sizeof e;
        e.cbTypeSpecificParams = sizeof c; e.lpvTypeSpecificParams = &c;
        IDirectInputEffect_SetParameters(w->damper, &e, DIEP_TYPESPECIFICPARAMS);
        w->damper_k = damper;
    }
    if (w->sine && sine != w->sine_mag) {
        DIPERIODIC p; memset(&p, 0, sizeof p);
        p.dwMagnitude = (DWORD)sine; p.dwPeriod = period;
        DIEFFECT e; memset(&e, 0, sizeof e); e.dwSize = sizeof e;
        e.cbTypeSpecificParams = sizeof p; e.lpvTypeSpecificParams = &p;
        HRESULT hr = IDirectInputEffect_SetParameters(w->sine, &e, DIEP_TYPESPECIFICPARAMS);
        if (FAILED(hr)) { static int n; if (n++ < 5) wheel_log("FF: rumble update failed (0x%08lX)", (unsigned long)hr); }
        w->sine_mag = sine;
    }
}

/* ------------------------------------------------------------- device */

typedef struct { GUID inst; WCHAR name[MAX_PATH]; DWORD type; DWORD vidpid; int found; } WheelPick;

static BOOL CALLBACK wheel_enum_cb(LPCDIDEVICEINSTANCEW d, LPVOID ctx)
{
    WheelPick* p = (WheelPick*)ctx;
    const DWORD t = GET_DIDEVICE_TYPE(d->dwDevType);
    char name[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, d->tszProductName, -1, name, sizeof name, NULL, NULL);
    int want;
    if (s_wheel.want_name[0]) {
        char lo[MAX_PATH], wl[128];
        size_t i;
        for (i = 0; name[i] && i < sizeof lo - 1; i++) lo[i] = (char)tolower((unsigned char)name[i]);
        lo[i] = 0;
        for (i = 0; s_wheel.want_name[i] && i < sizeof wl - 1; i++) wl[i] = (char)tolower((unsigned char)s_wheel.want_name[i]);
        wl[i] = 0;
        want = strstr(lo, wl) != NULL;
    } else want = (t == DI8DEVTYPE_DRIVING);
    if (!p->found) {      /* list every controller once per scan in the log, for the tester */
        static char seen[2048];
        char key[96]; snprintf(key, sizeof key, "%08lX;", (unsigned long)d->guidProduct.Data1);
        if (!strstr(seen, key) && strlen(seen) + strlen(key) < sizeof seen) {
            strcat(seen, key);
            wheel_log("controller: \"%s\" VID %04X PID %04X type 0x%02lX%s%s", name,
                      LOWORD(d->guidProduct.Data1), HIWORD(d->guidProduct.Data1), (unsigned long)t,
                      t == DI8DEVTYPE_DRIVING ? " (driving)" : "", want ? " <- wheel" : "");
        }
    }
    if (want && !p->found) {
        p->inst = d->guidInstance; p->type = t; p->vidpid = d->guidProduct.Data1;
        wcsncpy(p->name, d->tszProductName, MAX_PATH - 1);
        p->found = 1;
    }
    return DIENUM_CONTINUE;
}

static BOOL CALLBACK wheel_obj_cb(LPCDIDEVICEOBJECTINSTANCEW o, LPVOID ctx)
{
    (void)ctx;
    char name[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, o->tszName, -1, name, sizeof name, NULL, NULL);
    const char* g = IsEqualGUID(&o->guidType, &GUID_XAxis) ? "X" : IsEqualGUID(&o->guidType, &GUID_YAxis) ? "Y" :
                    IsEqualGUID(&o->guidType, &GUID_ZAxis) ? "Z" : IsEqualGUID(&o->guidType, &GUID_RxAxis) ? "RX" :
                    IsEqualGUID(&o->guidType, &GUID_RyAxis) ? "RY" : IsEqualGUID(&o->guidType, &GUID_RzAxis) ? "RZ" :
                    IsEqualGUID(&o->guidType, &GUID_Slider) ? "slider" : "?";
    wheel_log("  axis \"%s\" (%s, offset %lu)%s", name, g, (unsigned long)o->dwOfs,
              (o->dwFlags & DIDOI_FFACTUATOR) ? " force feedback" : "");
    return DIENUM_CONTINUE;
}

static BOOL CALLBACK wheel_effect_cb(LPCDIEFFECTINFOW e, LPVOID ctx)
{
    (void)ctx;
    char name[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, e->tszName, -1, name, sizeof name, NULL, NULL);
    wheel_log("  effect \"%s\"", name);
    return DIENUM_CONTINUE;
}

static HWND wheel_coop_window(void)
{
    static HWND w;
    if (!w) w = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"PCific wheel", WS_POPUP, 0, 0, 1, 1,
                                NULL, NULL, GetModuleHandleW(NULL), NULL);
    return w;
}

static int wheel_open(LPDIRECTINPUT8W di, WheelDev* w)
{
    WheelPick p; memset(&p, 0, sizeof p);
    IDirectInput8_EnumDevices(di, DI8DEVCLASS_GAMECTRL, wheel_enum_cb, &p, DIEDFL_ATTACHEDONLY);
    if (!p.found) return 0;
    char name[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, p.name, -1, name, sizeof name, NULL, NULL);
    HRESULT hr = IDirectInput8_CreateDevice(di, &p.inst, &w->dev, NULL);
    if (FAILED(hr)) { wheel_log("\"%s\": CreateDevice failed (0x%08lX)", name, (unsigned long)hr); w->dev = NULL; return 0; }
    IDirectInputDevice8_SetDataFormat(w->dev, &c_dfDIJoystick2);
    DIDEVCAPS caps; memset(&caps, 0, sizeof caps); caps.dwSize = sizeof caps;
    IDirectInputDevice8_GetCapabilities(w->dev, &caps);
    const int ffcap = (caps.dwFlags & DIDC_FORCEFEEDBACK) != 0;
    wheel_log("wheel: \"%s\" VID %04X PID %04X, %lu axes, %lu buttons, %lu hats, force feedback %s",
              name, LOWORD(p.vidpid), HIWORD(p.vidpid), (unsigned long)caps.dwAxes,
              (unsigned long)caps.dwButtons, (unsigned long)caps.dwPOVs, ffcap ? "yes" : "no");
    IDirectInputDevice8_EnumObjects(w->dev, wheel_obj_cb, NULL, DIDFT_AXIS);
    if (ffcap) IDirectInputDevice8_EnumEffects(w->dev, wheel_effect_cb, NULL, DIEFT_ALL);
    static const DWORD ofs[WA_N] = { DIJOFS_X, DIJOFS_Y, DIJOFS_Z, DIJOFS_RX, DIJOFS_RY, DIJOFS_RZ,
                                     DIJOFS_SLIDER(0), DIJOFS_SLIDER(1) };
    for (int i = 0; i < WA_N; i++) {
        DIPROPRANGE r; memset(&r, 0, sizeof r);
        r.diph.dwSize = sizeof r; r.diph.dwHeaderSize = sizeof r.diph;
        r.diph.dwObj = ofs[i]; r.diph.dwHow = DIPH_BYOFFSET;
        r.lMin = 0; r.lMax = 65535;
        IDirectInputDevice8_SetProperty(w->dev, DIPROP_RANGE, &r.diph);
        DIPROPDWORD dz; memset(&dz, 0, sizeof dz);
        dz.diph.dwSize = sizeof dz; dz.diph.dwHeaderSize = sizeof dz.diph;
        dz.diph.dwObj = ofs[i]; dz.diph.dwHow = DIPH_BYOFFSET; dz.dwData = 0;
        IDirectInputDevice8_SetProperty(w->dev, DIPROP_DEADZONE, &dz.diph);
    }
    w->ff = 0;
    const int want_ff = ffcap && s_wheel.ff > 0.0f;
    HWND hw = wheel_coop_window();
    if (want_ff && hw && SUCCEEDED(IDirectInputDevice8_SetCooperativeLevel(w->dev, hw, DISCL_EXCLUSIVE | DISCL_BACKGROUND)))
        w->ff = 1;
    else {
        if (want_ff) wheel_log("FF: exclusive access refused: no force feedback");
        IDirectInputDevice8_SetCooperativeLevel(w->dev, hw, DISCL_NONEXCLUSIVE | DISCL_BACKGROUND);
    }
    DIPROPDWORD ac; memset(&ac, 0, sizeof ac);
    ac.diph.dwSize = sizeof ac; ac.diph.dwHeaderSize = sizeof ac.diph; ac.diph.dwHow = DIPH_DEVICE;
    ac.dwData = w->ff ? DIPROPAUTOCENTER_OFF : DIPROPAUTOCENTER_ON;
    if (w->ff) IDirectInputDevice8_SetProperty(w->dev, DIPROP_AUTOCENTER, &ac.diph);
    hr = IDirectInputDevice8_Acquire(w->dev);
    if (FAILED(hr)) wheel_log("Acquire failed (0x%08lX), retrying while polling", (unsigned long)hr);
    if (w->ff) {
        wheel_fx_setup(w);
        if (!w->spring) {      /* no spring of ours: give the driver's own centring back */
            IDirectInputDevice8_Unacquire(w->dev);
            ac.dwData = DIPROPAUTOCENTER_ON;
            IDirectInputDevice8_SetProperty(w->dev, DIPROP_AUTOCENTER, &ac.diph);
            IDirectInputDevice8_Acquire(w->dev);
            if (w->sine) IDirectInputEffect_Start(w->sine, 1, 0);
            if (w->damper) IDirectInputEffect_Start(w->damper, 1, 0);
        }
    }
    InterlockedExchange(&s_wheel_vidpid, (LONG)p.vidpid);
    return 1;
}

static void wheel_close(WheelDev* w)
{
    wheel_fx_release(w);
    if (w->dev) { IDirectInputDevice8_Unacquire(w->dev); IDirectInputDevice8_Release(w->dev); }
    memset(w, 0, sizeof *w);
    InterlockedExchange(&s_wheel_vidpid, 0);
    EnterCriticalSection(&s_wheel.cs);
    s_wheel.present = 0;
    s_wheel.steer = s_wheel.gas = s_wheel.brake = s_wheel.clutch = 0.0f;
    s_wheel.buttons = 0; s_wheel.lean = 0;
    LeaveCriticalSection(&s_wheel.cs);
}

/* ------------------------------------------------------------- thread */

static void wheel_log_line(unsigned long long t0, LONG spring, LONG damper, LONG sine)
{
    if (!s_wheel.log) return;
    static int header;
    if (!header) {
        header = 1;
        fprintf(s_wheel.log, "t_ms,X,Y,Z,RX,RY,RZ,S0,S1,pov,buttons,steer,gas,brake,clutch,pad_buttons,"
                             "speed_kmh,ui,ff_spring,ff_damper,ff_rumble,rumble_small,rumble_large,"
                             "game_steer_n,game_steer,game_gas_n,game_gas,game_brake_n,game_brake\n");
    }
    PadWheel c;
    EnterCriticalSection(&s_wheel.cs);
    memcpy(c.raw, s_wheel.raw, sizeof c.raw);
    c.pov = s_wheel.pov; c.rawbtn = s_wheel.rawbtn;
    c.steer = s_wheel.steer; c.gas = s_wheel.gas; c.brake = s_wheel.brake; c.clutch = s_wheel.clutch;
    c.buttons = s_wheel.buttons;
    c.speed_mps = (GetTickCount64() - s_wheel.speed_ms > 500) ? 0.0f : s_wheel.speed_mps;
    c.rumble_small = s_wheel.rumble_small; c.rumble_large = s_wheel.rumble_large;
    memcpy(c.last_out, s_wheel.last_out, sizeof c.last_out);
    LeaveCriticalSection(&s_wheel.cs);
    LONG n[6];
    for (int i = 0; i < 6; i++) n[i] = InterlockedExchange(&s_wheel.calls[i], 0);
    const int ui = cellPad_host_ui_state ? cellPad_host_ui_state() : -1;
    fprintf(s_wheel.log, "%llu,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%08X,%.4f,%.4f,%.4f,%.4f,%04X,"
                         "%.1f,%d,%ld,%ld,%ld,%u,%u,%ld,%.4f,%ld,%.4f,%ld,%.4f\n",
            GetTickCount64() - t0, c.raw[0], c.raw[1], c.raw[2], c.raw[3], c.raw[4], c.raw[5], c.raw[6],
            c.raw[7], LOWORD(c.pov) == 0xFFFF ? -1L : (long)c.pov, c.rawbtn, c.steer, c.gas, c.brake, c.clutch,
            c.buttons, c.speed_mps * 3.6f, ui, spring, damper, sine, c.rumble_small, c.rumble_large,
            n[0] + n[1], c.last_out[0], n[4], c.last_out[4], n[3], c.last_out[3]);
    fflush(s_wheel.log);
}

static DWORD WINAPI wheel_thread(LPVOID arg)
{
    (void)arg;
    LPDIRECTINPUT8W di = NULL;
    WheelDev w; memset(&w, 0, sizeof w);
    if (!s_wheel.sim) {
        HRESULT hr = DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void**)&di, NULL);
        if (FAILED(hr)) { wheel_log("DirectInput8Create failed (0x%08lX): no wheel", (unsigned long)hr); return 0; }
    }
    const unsigned long long t0 = GetTickCount64();
    unsigned long long next_scan = 0, next_log = 0, next_ff = 0, lost_since = 0;
    int rest[3] = { s_wheel.pedal_rest[0], s_wheel.pedal_rest[1], s_wheel.pedal_rest[2] };
    u32 prev_btn = 0;
    int said_none = 0;
    const char* sim_mode = getenv("MS_WHEEL_SIM");
    LONG spring = 0, damper = 0, sine = 0; DWORD period = 50000;
    for (;;) {
        const unsigned long long now = GetTickCount64();
        MSG m; while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        if (s_wheel.sim) {
            long raw[WA_N] = { 32768, 65535, 65535, 32768, 32768, 65535, 65535, 65535 };
            const float t = (float)(now - t0) / 1000.0f;
            const char* sm = sim_mode;
            float s = 0.0f;
            if (!_stricmp(sm, "right")) s = 0.5f; else if (!_stricmp(sm, "left")) s = -0.5f;
            else s = 0.6f * sinf(t * 0.8f);
            /* s is a fraction of full steering: back to the raw angle over the driver's range. */
            raw[WA_X] = (long)(32767.5f + s * 32767.5f * s_wheel.degrees / s_wheel.range);
            raw[WA_Y] = t < 2.0f ? 65535 : 65535 - 52000;               /* released, then gas ~80% */
            raw[WA_RZ] = ((int)t % 20) >= 18 ? 65535 - 40000 : 65535;    /* brake 2 s in 20 */
            wheel_apply(raw, 0xFFFFFFFF, 0, rest);
        } else if (!w.dev) {
            if (now >= next_scan) {
                next_scan = now + 2000;
                if (wheel_open(di, &w)) { said_none = 0; lost_since = 0; for (int k = 0; k < 3; k++) rest[k] = s_wheel.pedal_rest[k]; }
                else if (!said_none) { said_none = 1; wheel_log("no wheel found (looking every 2 s)"); }
            }
            if (!w.dev) { Sleep(50); continue; }
        } else {
            DIJOYSTATE2 js;
            HRESULT hr = IDirectInputDevice8_Poll(w.dev);
            if (SUCCEEDED(hr) || hr == DI_NOEFFECT)
                hr = IDirectInputDevice8_GetDeviceState(w.dev, sizeof js, &js);
            if (FAILED(hr)) {
                if (!lost_since) { lost_since = now; wheel_log("input lost (0x%08lX), reacquiring", (unsigned long)hr); }
                if (SUCCEEDED(IDirectInputDevice8_Acquire(w.dev))) {
                    if (w.ff) { wheel_fx_release(&w); wheel_fx_setup(&w); }
                } else if (hr == DIERR_UNPLUGGED || now - lost_since > 3000) {
                    wheel_log("wheel gone");
                    wheel_close(&w);
                    next_scan = now + 2000;
                }
                Sleep(20);
                continue;
            }
            if (lost_since) { wheel_log("input back"); lost_since = 0; }
            long raw[WA_N] = { js.lX, js.lY, js.lZ, js.lRx, js.lRy, js.lRz, js.rglSlider[0], js.rglSlider[1] };
            u32 btn = 0;
            for (int i = 0; i < WHEEL_BTN_MAX; i++) if (js.rgbButtons[i] & 0x80) btn |= 1u << i;
            if (btn != prev_btn) {
                for (int i = 0; i < WHEEL_BTN_MAX; i++)
                    if ((btn & ~prev_btn) & (1u << i)) {
                        static int nlog; if (nlog++ < 200) wheel_log("button %d pressed", i + 1);
                    }
                prev_btn = btn;
            }
            wheel_apply(raw, js.rgdwPOV[0], btn, rest);
        }
        if (now >= next_ff) {
            next_ff = now + 33;
            wheel_ff_targets(&spring, &damper, &sine, &period);
            wheel_ff_update(w.dev ? &w : NULL, spring, damper, sine, period);
        }
        if (s_wheel.log && now >= next_log) {
            next_log = now + (unsigned long long)s_wheel.log_ms;
            wheel_log_line(t0, (w.ff || s_wheel.sim) ? spring : 0, (w.ff || s_wheel.sim) ? damper : 0,
                           (w.ff || s_wheel.sim) ? sine : 0);
        }
        Sleep(4);
    }
}

/* ------------------------------------------------------------- glue */

static void pad_wheel_init(void)
{
    static int done;
    if (done) return;
    done = 1;
    const char* on = getenv("MS_WHEEL");
    const char* sim = getenv("MS_WHEEL_SIM");
    s_wheel.sim = sim && *sim && strcmp(sim, "0") != 0;
    s_wheel.on = (on && on[0] == '1') || s_wheel.sim;
    if (!s_wheel.on) return;
    InitializeCriticalSection(&s_wheel.cs);
    s_wheel.degrees = wheel_envf("MS_WHEEL_DEGREES", 360.0f);
    s_wheel.range = wheel_envf("MS_WHEEL_RANGE", 900.0f);
    if (s_wheel.degrees < 40.0f) s_wheel.degrees = 40.0f;
    if (s_wheel.range < 40.0f) s_wheel.range = 40.0f;
    s_wheel.deadzone = wheel_envf("MS_WHEEL_DEADZONE", 2.0f) / 100.0f;
    if (s_wheel.deadzone < 0.0f) s_wheel.deadzone = 0.0f;
    if (s_wheel.deadzone > 0.5f) s_wheel.deadzone = 0.5f;
    s_wheel.curve = wheel_envf("MS_WHEEL_PEDAL_CURVE", 1.0f);
    if (s_wheel.curve < 0.2f) s_wheel.curve = 0.2f;
    if (s_wheel.curve > 5.0f) s_wheel.curve = 5.0f;
    s_wheel.ff = wheel_envf("MS_WHEEL_FF", 60.0f) / 100.0f;
    if (s_wheel.ff < 0.0f) s_wheel.ff = 0.0f;
    if (s_wheel.ff > 1.0f) s_wheel.ff = 1.0f;
    s_wheel.steer_sign = wheel_envf("MS_WHEEL_STEER_SIGN", 1.0f) < 0.0f ? -1.0f : 1.0f;
    const char* cl = getenv("MS_WHEEL_CLUTCH");
    s_wheel.clutch_hb = cl && !_stricmp(cl, "handbrake");
    const char* pa = getenv("MS_WHEEL_PADAXES");
    s_wheel.padaxes = pa && pa[0] == '1';
    /* Logitech G29/G920/G923 and most others: X wheel, Y gas, RZ brake, slider clutch. */
    s_wheel.ax_steer = WA_X; s_wheel.ax_gas = WA_Y; s_wheel.ax_brake = WA_RZ; s_wheel.ax_clutch = WA_S0;
    s_wheel.pedal_rest[0] = s_wheel.pedal_rest[1] = s_wheel.pedal_rest[2] = -1;
    const char* ax = getenv("MS_WHEEL_AXES");
    if (ax) wheel_parse_axes(ax);
    /* G29/G923 (PlayStation) numbering: 1 Cross 2 Square 3 Circle 4 Triangle,
       5 right paddle 6 left paddle 7 R2 8 L2 9 Share 10 Options 11 R3 12 L3. */
    static const u32 def[12] = { CELL_PAD_CTRL_CROSS, CELL_PAD_CTRL_SQUARE, CELL_PAD_CTRL_CIRCLE,
        CELL_PAD_CTRL_TRIANGLE, CELL_PAD_CTRL_R1, CELL_PAD_CTRL_L1, CELL_PAD_CTRL_R2, CELL_PAD_CTRL_L2,
        CELL_PAD_CTRL_SELECT, CELL_PAD_CTRL_START, CELL_PAD_CTRL_R3, CELL_PAD_CTRL_L3 };
    for (int i = 0; i < 12; i++) s_wheel.btn_map[i] = def[i];
    const char* bm = getenv("MS_WHEEL_BUTTONS");
    if (bm) wheel_parse_buttons(bm);
    const char* dn = getenv("MS_WHEEL_DEVICE");
    if (dn) { strncpy(s_wheel.want_name, dn, sizeof s_wheel.want_name - 1); }
    const char* lp = getenv("MS_WHEEL_LOG");
    if (lp && *lp) {
        s_wheel.log = fopen(lp, "w");
        if (!s_wheel.log) printf("[wheel] could not open the log %s\n", lp);
    }
    s_wheel.log_ms = (int)wheel_envf("MS_WHEEL_LOG_MS", 50.0f);
    if (s_wheel.log_ms < 4) s_wheel.log_ms = 4;
    {
        time_t tt = time(NULL); char ts[64]; strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", localtime(&tt));
        wheel_log("PCific Rift wheel support (experimental), %s%s", ts, s_wheel.sim ? ", SIMULATED wheel" : "");
    }
    wheel_log("settings: rotation %.0f deg (driver range %.0f), deadzone %.0f%%, pedal curve %.2f, FF %.0f%%, "
              "steer sign %+.0f%s%s", s_wheel.degrees, s_wheel.range, s_wheel.deadzone * 100.0f, s_wheel.curve,
              s_wheel.ff * 100.0f, s_wheel.steer_sign, s_wheel.clutch_hb ? ", clutch = handbrake" : "",
              s_wheel.padaxes ? ", also on the stick" : "");
    wheel_log("axes: steer %s, gas %s, brake %s, clutch %s",
              s_wheel.ax_steer >= 0 ? s_wa_name[s_wheel.ax_steer] : "none",
              s_wheel.ax_gas >= 0 ? s_wa_name[s_wheel.ax_gas] : "none",
              s_wheel.ax_brake >= 0 ? s_wa_name[s_wheel.ax_brake] : "none",
              s_wheel.ax_clutch >= 0 ? s_wa_name[s_wheel.ax_clutch] : "none");
    HANDLE t = CreateThread(NULL, 0, wheel_thread, NULL, 0, NULL);
    if (t) { SetThreadPriority(t, THREAD_PRIORITY_ABOVE_NORMAL); CloseHandle(t); }
}

/* Known wheel vendors, so the generic HID path leaves them alone before the
 * DirectInput scan has claimed one: Thrustmaster, Fanatec, Moza, Simagic, Asetek,
 * Cammus, and the Logitech wheel product range. */
static int pad_wheel_vendor_guess(USHORT vid, USHORT pid)
{
    if (vid == 0x044F || vid == 0x0EB7 || vid == 0x346E || vid == 0x3670 || vid == 0x2433 || vid == 0x3416) return 1;
    if (vid == 0x046D && pid >= 0xC24F && pid <= 0xC2FF) return 1;
    return 0;
}

/* 1: the generic HID path must not read this device (it is the wheel). */
static int pad_wheel_claims_hid(USHORT vid, USHORT pid)
{
    if (!s_wheel.on || s_wheel.sim) return 0;
    const LONG c = s_wheel_vidpid;
    if (c && (USHORT)(c & 0xFFFF) == vid && (USHORT)((c >> 16) & 0xFFFF) == pid) return 1;
    return pad_wheel_vendor_guess(vid, pid);
}

/* Port 0: wheel buttons OR'd in (and, with MS_WHEEL_PADAXES, the axes on the stick). */
static void pad_wheel_merge(PadHostState* pad)
{
    if (!s_wheel.on) return;
    EnterCriticalSection(&s_wheel.cs);
    const int present = s_wheel.present;
    const u16 b = s_wheel.buttons;
    const int lean = s_wheel.lean;
    const float st = s_wheel.steer, gas = s_wheel.gas, br = s_wheel.brake;
    LeaveCriticalSection(&s_wheel.cs);
    if (!present) return;
    if (!pad->connected) { pad_host_release(pad); pad->connected = 1; }
    pad->buttons |= b;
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
    if (b & CELL_PAD_CTRL_L2) pad->trigger_l2 = 255;
    if (b & CELL_PAD_CTRL_R2) pad->trigger_r2 = 255;
    if (lean) pad->analog_ly = lean > 0 ? 0 : 255;          /* stick up = lean forward */
    if (s_wheel.padaxes) {
        if (st != 0.0f) { int v = (int)(st * s_wheel.steer_sign * 127.0f) + 128; pad->analog_lx = (u8)(v < 0 ? 0 : v > 255 ? 255 : v); }
        const u8 g = (u8)(gas * 255.0f), r = (u8)(br * 255.0f);
        if (g > pad->trigger_r2) pad->trigger_r2 = g;
        if (r > pad->trigger_l2) pad->trigger_l2 = r;
        if (g > PAD_TRIGGER_THRESHOLD) pad->buttons |= CELL_PAD_CTRL_R2;
        if (r > PAD_TRIGGER_THRESHOLD) pad->buttons |= CELL_PAD_CTRL_L2;
    }
}

static void pad_wheel_rumble(u32 port, u8 small_on, u8 large)
{
    if (!s_wheel.on || port != 0) return;
    EnterCriticalSection(&s_wheel.cs);
    s_wheel.rumble_small = small_on ? 1 : 0;
    s_wheel.rumble_large = large;
    LeaveCriticalSection(&s_wheel.cs);
}

/* The title's control getters. slot: 0 steer, 1 yaw, 2 weight shift, 3 brake,
 * 4 accelerate, 5 handbrake. Returns 1 with *out set when the wheel supplies the
 * value; 0 leaves it to the pad (a centred wheel / released pedal lets the pad drive). */
int cellPad_wheel_axis(int slot, float* out)
{
    if (!s_wheel.on) return 0;
    float v;
    EnterCriticalSection(&s_wheel.cs);
    const int present = s_wheel.present;
    switch (slot) {
    case 0: case 1: v = s_wheel.steer; break;
    case 3: v = s_wheel.brake; break;
    case 4: v = s_wheel.gas; break;
    case 5: v = s_wheel.clutch_hb ? s_wheel.clutch : 0.0f; break;
    default: v = 0.0f; break;
    }
    LeaveCriticalSection(&s_wheel.cs);
    if (!present || v == 0.0f || slot < 0 || slot > 5) return 0;
    *out = v;
    InterlockedIncrement(&s_wheel.calls[slot]);
    s_wheel.last_out[slot] = v;
    return 1;
}

/* The player's speed in m/s, from the title (src/autopilot.cpp), for the spring. */
void cellPad_wheel_speed(float mps)
{
    if (!s_wheel.on) return;
    EnterCriticalSection(&s_wheel.cs);
    s_wheel.speed_mps = mps;
    s_wheel.speed_ms = GetTickCount64();
    LeaveCriticalSection(&s_wheel.cs);
}

int cellPad_wheel_active(void) { return s_wheel.on; }

/* ---------------------------------------------------- rumble of generic pads
 *
 * A generic HID pad that does not say how its motors work has them, if at all,
 * behind its driver's force feedback. The pad is still read by
 * pad_host_win.inc; this thread only plays its rumble, as a sine effect.
 * It runs from the first such pad on. Wheels and other device types are left
 * alone. */

typedef struct {
    LONG gen;                       /* the s_hid[].gen this was looked up for */
    LPDIRECTINPUTDEVICE8W dev;
    LPDIRECTINPUTEFFECT fx;
    LONG mag;
} PadFF;
typedef struct { LPDIRECTINPUT8W di; const WCHAR* path; LPDIRECTINPUTDEVICE8W dev; } PadFFPick;

static BOOL CALLBACK pad_ff_enum_cb(LPCDIDEVICEINSTANCEW d, LPVOID ctx)
{
    PadFFPick* p = (PadFFPick*)ctx;
    const DWORD t = GET_DIDEVICE_TYPE(d->dwDevType);
    if (t != DI8DEVTYPE_GAMEPAD && t != DI8DEVTYPE_JOYSTICK) return DIENUM_CONTINUE;
    LPDIRECTINPUTDEVICE8W dev = NULL;
    if (FAILED(IDirectInput8_CreateDevice(p->di, &d->guidInstance, &dev, NULL))) return DIENUM_CONTINUE;
    DIPROPGUIDANDPATH gp; memset(&gp, 0, sizeof gp);
    gp.diph.dwSize = sizeof gp; gp.diph.dwHeaderSize = sizeof gp.diph; gp.diph.dwHow = DIPH_DEVICE;
    if (SUCCEEDED(IDirectInputDevice8_GetProperty(dev, DIPROP_GUIDANDPATH, &gp.diph)) && !_wcsicmp(gp.wszPath, p->path)) {
        p->dev = dev;
        return DIENUM_STOP;
    }
    IDirectInputDevice8_Release(dev);
    return DIENUM_CONTINUE;
}

static void pad_ff_close(PadFF* f)
{
    if (f->fx) { IDirectInputEffect_Stop(f->fx); IDirectInputEffect_Release(f->fx); }
    if (f->dev) { IDirectInputDevice8_Unacquire(f->dev); IDirectInputDevice8_Release(f->dev); }
    f->fx = NULL; f->dev = NULL; f->mag = 0;
}

static void pad_ff_open(LPDIRECTINPUT8W di, HWND hw, PadHidDev* dv, PadFF* f)
{
    WCHAR path[260];
    EnterCriticalSection(&dv->cs);
    wcscpy(path, dv->path);
    LeaveCriticalSection(&dv->cs);
    PadFFPick p = { di, path, NULL };
    IDirectInput8_EnumDevices(di, DI8DEVCLASS_GAMECTRL, pad_ff_enum_cb, &p, DIEDFL_ATTACHEDONLY | DIEDFL_FORCEFEEDBACK);
    f->dev = p.dev;
    if (f->dev) {
        IDirectInputDevice8_SetDataFormat(f->dev, &c_dfDIJoystick2);
        DIPERIODIC per; memset(&per, 0, sizeof per);
        per.dwPeriod = 50000;
        DWORD axes[2] = { DIJOFS_X, DIJOFS_Y };
        LONG dir[2] = { 0, 0 };
        DIEFFECT e; memset(&e, 0, sizeof e);
        e.dwSize = sizeof e;
        e.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
        e.dwDuration = INFINITE;
        e.dwGain = DI_FFNOMINALMAX;
        e.dwTriggerButton = DIEB_NOTRIGGER;
        e.cAxes = 2; e.rgdwAxes = axes; e.rglDirection = dir;
        e.cbTypeSpecificParams = sizeof per; e.lpvTypeSpecificParams = &per;
        if (SUCCEEDED(IDirectInputDevice8_SetCooperativeLevel(f->dev, hw, DISCL_EXCLUSIVE | DISCL_BACKGROUND)) &&
            SUCCEEDED(IDirectInputDevice8_Acquire(f->dev)) &&
            FAILED(IDirectInputDevice8_CreateEffect(f->dev, &GUID_Sine, &e, &f->fx, NULL))) {
            f->fx = NULL; e.cAxes = 1;
            if (FAILED(IDirectInputDevice8_CreateEffect(f->dev, &GUID_Sine, &e, &f->fx, NULL))) f->fx = NULL;
        }
    }
    printf("[cellPad] generic pad %04X:%04X %s\n", dv->vid, dv->pid, f->fx ? "rumbles through DirectInput" : "has no rumble Windows can drive");
    fflush(stdout);
    if (!f->fx) pad_ff_close(f);
}

static DWORD WINAPI pad_ff_thread(LPVOID arg)
{
    (void)arg;
    LPDIRECTINPUT8W di = NULL;
    if (FAILED(DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void**)&di, NULL))) return 0;
    HWND hw = CreateWindowExW(WS_EX_TOOLWINDOW, L"STATIC", L"PCific rumble", WS_POPUP, 0, 0, 1, 1, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!hw) return 0;
    static PadFF ff[PAD_HID_MAX];
    for (;;) {
        MSG m; while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        int any = 0;
        for (int i = 0; i < PAD_HID_MAX; i++) {
            PadHidDev* dv = &s_hid[i];
            PadFF* f = &ff[i];
            const LONG gen = dv->gen;
            const int mine = dv->live && dv->kind == HK_GENERIC && !dv->act_id && !pad_wheel_claims_hid(dv->vid, dv->pid)
                          && !pad_wheel_vendor_guess(dv->vid, dv->pid);
            if (f->dev && (!mine || f->gen != gen)) pad_ff_close(f);
            if (!mine) continue;
            if (f->gen != gen) { f->gen = gen; pad_ff_open(di, hw, dv, f); }
            if (!f->fx) continue;
            any = 1;
            LONG want = s_hid_quit ? 0 : dv->rumble;
            if ((LONGLONG)GetTickCount64() - dv->rumble_at > PAD_RUMBLE_HOLD_MS) want = 0;
            LONG mag = (want >> 8) * DI_FFNOMINALMAX / 255 * 8 / 10 + ((want & 0xFF) ? DI_FFNOMINALMAX * 35 / 100 : 0);
            if (mag > DI_FFNOMINALMAX) mag = DI_FFNOMINALMAX;
            if (mag == f->mag) continue;
            DIPERIODIC per; memset(&per, 0, sizeof per);
            per.dwMagnitude = (DWORD)mag; per.dwPeriod = 50000;
            DIEFFECT e; memset(&e, 0, sizeof e); e.dwSize = sizeof e;
            e.cbTypeSpecificParams = sizeof per; e.lpvTypeSpecificParams = &per;
            HRESULT hr = mag ? IDirectInputEffect_SetParameters(f->fx, &e, DIEP_TYPESPECIFICPARAMS | DIEP_START)
                             : IDirectInputEffect_Stop(f->fx);
            if (hr == DIERR_INPUTLOST || hr == (HRESULT)DIERR_NOTEXCLUSIVEACQUIRED || hr == (HRESULT)DIERR_NOTDOWNLOADED) IDirectInputDevice8_Acquire(f->dev);   /* next round */
            else f->mag = mag;
        }
        Sleep(any ? 15 : 250);
    }
}

static void pad_ff_start(void)
{
    static volatile LONG on;
    if (InterlockedExchange(&on, 1)) return;
    HANDLE t = CreateThread(NULL, 0, pad_ff_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}
