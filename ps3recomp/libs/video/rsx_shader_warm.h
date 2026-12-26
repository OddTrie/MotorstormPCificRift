/* Shader lists, second half: build the listed pipelines while little is drawn
 * (loading screens, logos), so a scene finds its shaders ready on a first run.
 *
 * A scan thread looks for the listed programs in guest memory. What it finds is
 * built through the normal paths, vp_get_vs_impl on the guest thread and
 * vp_get_fp_pso on the render thread, so the cache entries are the ones the
 * draws ask for later. A list needs no track names: a program is only found
 * once the game has loaded it. SHADER_PRE=0 turns this off, SHADER_LIST=<file>
 * reads another list. Included by rsx_d3d12_backend.c after vp_get_fp_pso. */
const char* rsx_shader_list_text = NULL;      /* set by the port before the first frame */

typedef struct { u32 hash, head, bytes, clip; volatile u32 ea; int slot, done; } sl_vp;
typedef struct { u32 hash, head, bytes; volatile u32 ea; } sl_fp;
typedef struct {
    int v, f, nrt, done; u32 fp_addr, blend, rtfmt, ctrl, cmask, cull, cube, shadow_key, srgb, at;
    u64 zs; float ps, pb; rsx_fp_shadow_desc sh[16]; u8 gamma[16];
} sl_pipe;
static sl_vp*   s_slv; static int s_slv_n;
static sl_fp*   s_slf; static int s_slf_n;
static sl_pipe* s_slp; static int s_slp_n;
static u32 s_sl_bits[2][2048];                /* first-word keys: [0] fragment [1] vertex */
static volatile LONG s_sl_on = 0;             /* list loaded and in use */
static volatile LONG s_sl_low = 0;            /* the last frame drew little */
static volatile LONG s_sl_found = 0;
static int s_sl_vleft, s_sl_pleft;

static int sl_hex(const char* s, u8* out, int n, int digits)
{
    for (int i = 0; i < n; i++) {
        u32 v = 0;
        for (int d = 0; d < digits; d++) { const char c = *s++;
            v = v << 4 | (u32)(c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 0); if (!c) return 0; }
        out[i] = (u8)v;
    }
    return 1;
}
static u32 sl_clip_hash(u32 hash, u32 ctl)    /* as vp_get_vs_impl */
{
    u32 ucp = 0;
    for (u32 p = 0; p < 6; p++) { const u32 op = (ctl >> (p * 4u)) & 0xFu; if (op == 1u || op == 2u) ucp |= op << (p * 2u); }
    return ucp ? (hash ^ (ucp * 0x9E3779B1u)) * 0x85EBCA6Bu + 1u : hash;
}
static void sl_parse(const char* t)
{
    int lines = 0; for (const char* c = t; *c; c++) lines += *c == '\n';
    s_slv = calloc(lines + 1, sizeof *s_slv); s_slf = calloc(lines + 1, sizeof *s_slf); s_slp = calloc(lines + 1, sizeof *s_slp);
    if (!s_slv || !s_slf || !s_slp) return;
    for (const char* c = t; *c; ) {
        char l[512]; int n = 0;
        while (*c && *c != '\n') { if (n < 511) l[n++] = *c; c++; }
        if (*c) c++;
        l[n] = 0;
        u32 key;
        if (l[0] == 'V') {
            sl_vp v = {0}; v.slot = -1;
            if (sscanf(l, "V %x %x %u %x %x", &v.hash, &v.head, &v.bytes, &v.clip, &key) != 5 || v.bytes > sizeof ((rsx_state*)0)->vp_ucode) continue;
            s_slv[s_slv_n++] = v; key &= 0xFFFF; s_sl_bits[1][key >> 5] |= 1u << (key & 31);
        } else if (l[0] == 'P') {
            sl_pipe p; memset(&p, 0, sizeof p); u32 vh; sl_fp f = {0}; unsigned long long zs; char sh[65], gm[33];
            if (sscanf(l, "P %x %x %x %u %x %x %d %u %x %x %x %f %f %x %llx %x %x %x %64s %32s %x", &vh, &p.fp_addr, &f.head, &f.bytes, &f.hash,
                       &p.blend, &p.nrt, &p.rtfmt, &p.ctrl, &p.cmask, &p.cull, &p.ps, &p.pb, &p.cube, &zs, &p.shadow_key, &p.srgb, &p.at, sh, gm, &key) != 21) continue;
            u8 d[64] = {0};
            if (sh[0] != '-' && !sl_hex(sh, d, 64, 1)) continue;
            if (gm[0] != '-' && !sl_hex(gm, p.gamma, 16, 2)) continue;
            for (int i = 0; i < 16; i++) { p.sh[i].enabled = d[i*4]; p.sh[i].func = d[i*4+1]; p.sh[i].linear = d[i*4+2]; p.sh[i].unnormalized = d[i*4+3]; }
            p.zs = zs; p.v = -1;
            for (int i = 0; i < s_slv_n; i++) if (s_slv[i].hash == vh) { p.v = i; break; }
            if (p.v < 0) continue;                      /* vertex programs come first in a list */
            for (p.f = 0; p.f < s_slf_n; p.f++) if (s_slf[p.f].hash == f.hash) break;
            if (p.f == s_slf_n) s_slf[s_slf_n++] = f;
            key &= 0xFFFF; s_sl_bits[0][key >> 5] |= 1u << (key & 31);
            s_slp[s_slp_n++] = p;
        }
    }
    s_sl_vleft = s_slv_n; s_sl_pleft = s_slp_n;
}
static void sl_scan_region(const u8* q, size_t sz)
{
    extern uint8_t* vm_base; extern u32 rsx_fp_code_hash(const u8*, u32);
    static u8 t[sizeof ((rsx_state*)0)->vp_ucode];
    for (size_t o = 0; o + 16 <= sz; o += 4) {
        u32 w; memcpy(&w, q + o, 4);
        if (!w) continue;
        if (!(o & 15)) {
            const u32 k = (w * 0x9E3779B1u) >> 16;
            if (s_sl_bits[0][k >> 5] >> (k & 31) & 1) {
                const u32 h = sl_head(q + o);
                for (int i = 0; i < s_slf_n; i++) { sl_fp* f = &s_slf[i];
                    if (f->ea || f->head != h || o + f->bytes > sz) continue;
                    if (rsx_fp_code_hash(q + o, f->bytes) == f->hash) { f->ea = (u32)(q + o - vm_base); s_sl_found++; } }
            }
        }
        w = _byteswap_ulong(w);
        const u32 k = (w * 0x9E3779B1u) >> 16;
        if (!(s_sl_bits[1][k >> 5] >> (k & 31) & 1)) continue;
        for (int j = 0; j < 16; j += 4) { u32 v; memcpy(&v, q + o + j, 4); v = _byteswap_ulong(v); memcpy(t + j, &v, 4); }
        const u32 h = sl_head(t);
        for (int i = 0; i < s_slv_n; i++) { sl_vp* v = &s_slv[i];
            if (v->ea || v->head != h || o + v->bytes > sz) continue;
            for (u32 j = 0; j < v->bytes; j += 4) { u32 x; memcpy(&x, q + o + j, 4); x = _byteswap_ulong(x); memcpy(t + j, &x, 4); }
            if (sl_clip_hash(rsx_vp_hash_raw(t, v->bytes), v->clip) == v->hash) { v->ea = (u32)(q + o - vm_base); s_sl_found++; } }
    }
}
static DWORD WINAPI sl_scan_thread(LPVOID a)
{
    extern uint8_t* vm_base;
    (void)a; ps3_thread_name("rsx shader scan");
    int idle = 0;
    for (;;) {
        Sleep(idle < 6 ? 400 : 3000);
        if (!s_sl_low) { idle = 0; Sleep(400); continue; }
        const LONG had = s_sl_found; const double t0 = perf_now(); u64 total = 0;
        MEMORY_BASIC_INFORMATION mi; const u8* p = vm_base; const u8* end = vm_base + 0x100000000ull;
        while (p < end && VirtualQuery(p, &mi, sizeof mi)) {
            const u8* q = (const u8*)mi.BaseAddress; size_t sz = mi.RegionSize;
            p = q + sz;
            if (q < vm_base) { sz -= (size_t)(vm_base - q); q = vm_base; }
            if (q + sz > end) sz = (size_t)(end - q);
            if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !mi.Protect) continue;
            total += sz; sl_scan_region(q, sz);
        }
        if (s_sl_found == had) idle++;
        else { idle = 0;
            fprintf(stderr, "[SLWARM] f%llu %ld programs found (+%ld), %llu MB in %.0f ms, to build: %d VS %d pipelines%c",
                    (unsigned long long)s_d3d.frame_count, (long)s_sl_found, (long)(s_sl_found - had), total >> 20,
                    (perf_now() - t0) * 1e3, s_sl_vleft, s_sl_pleft, 10); }
    }
}
/* Extra compile threads while little is drawn; a scene leaves the rest to the
 * few background workers. */
static DWORD WINAPI sl_extra_worker(LPVOID a)
{
    (void)a; ps3_thread_name("rsx pso warm");
    for (;;) {
        WaitForSingleObject(s_sl_sem, INFINITE);
        PsoAsyncJob* j;
        while (s_sl_low && (j = paj_take(0)) != NULL) {
            paj_run(j); InterlockedExchange(&j->state, 3); SetEvent(s_paj_ev); }
    }
}
static BOOL CALLBACK sl_start(PINIT_ONCE o, PVOID a, PVOID* c)
{
    (void)o; (void)a; (void)c;
    const char* e = getenv("SHADER_PRE");
    if ((e && e[0] == '0') || !pso_async_on() || getenv("SHADER_REC")) return TRUE;
    const char* t = rsx_shader_list_text;
    e = getenv("SHADER_LIST");
    if (e && *e) { FILE* f = fopen(e, "rb"); t = NULL;
        if (f) { fseek(f, 0, SEEK_END); const long n = ftell(f); rewind(f);
            char* b = malloc(n + 1); if (b) { b[fread(b, 1, n, f)] = 0; t = b; } fclose(f); } }
    if (!t) return TRUE;
    sl_parse(t);
    if (!s_slp_n) return TRUE;
    paj_start();
    s_sl_sem = CreateSemaphoreA(NULL, 0, 0x7FFFFFFF, NULL);
    SYSTEM_INFO si; GetSystemInfo(&si);
    int nt = (int)si.dwNumberOfProcessors - 3; if (nt > 10) nt = 10; if (nt < 1) nt = 1;
    for (int i = 0; i <= nt; i++) {
        HANDLE h = CreateThread(NULL, 0, i ? sl_extra_worker : sl_scan_thread, NULL, 0, NULL);
        if (h) { SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL); CloseHandle(h); } }
    fprintf(stderr, "[SLWARM] list: %d VS, %d FP, %d pipelines; %d extra threads%c", s_slv_n, s_slf_n, s_slp_n, nt, 10);
    InterlockedExchange(&s_sl_on, 1);
    return TRUE;
}
/* Guest thread, from vp_get_vs: a few vertex shaders a frame. */
static void sl_warm_guest(void)
{
    extern uint8_t* vm_base;
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT; static u64 fr = ~0ull; static rsx_state* fake;
    if (fr == s_d3d.frame_count) return;
    fr = s_d3d.frame_count;
    if (!s_d3d.vp_ready) return;
    InitOnceExecuteOnce(&once, sl_start, NULL, NULL);
    if (!s_sl_on || !s_sl_low || !s_sl_vleft) return;
    if (!fake && !(fake = calloc(1, sizeof *fake))) return;
    const double t0 = perf_now();
    for (int i = 0; i < s_slv_n && s_d3d.vp_vs_n < VP_VS_CACHE - 32 && s_paj_live < 160 && perf_now() - t0 < 0.004; i++) {
        sl_vp* v = &s_slv[i];
        if (v->done || !v->ea) continue;
        for (u32 j = 0; j < v->bytes; j += 4) { u32 x; memcpy(&x, vm_base + v->ea + j, 4); x = _byteswap_ulong(x); memcpy(fake->vp_ucode + j, &x, 4); }
        if (sl_clip_hash(rsx_vp_hash_raw(fake->vp_ucode, v->bytes), v->clip) != v->hash) { v->ea = 0; continue; }   /* moved: look again */
        fake->vp_ucode_bytes = v->bytes; fake->transform_program_start = 0; fake->user_clip_ctl = v->clip;
        s_sl_vs = 1; v->slot = vp_get_vs_impl(fake); s_sl_vs = 0;
        v->done = 1; s_sl_vleft--;
    }
}
/* Render thread, once a frame before its pipelines are looked up. */
static void sl_warm_render(u32 draws)
{
    extern uint8_t* vm_base; extern u32 rsx_fp_code_hash(const u8*, u32);
    static u32 lim = 0;
    if (!lim) { const char* e = getenv("SHADER_PRE_DRAWS"); lim = e && atoi(e) > 0 ? (u32)atoi(e) : 100; }
    InterlockedExchange(&s_sl_low, draws < lim);
    if (!s_sl_on) return;
    static u32 gen; if (gen != s_d3d.vp_gen) {          /* pipelines are rebuilt: so are these */
        gen = s_d3d.vp_gen; s_sl_pleft = s_slp_n; for (int i = 0; i < s_slp_n; i++) s_slp[i].done = 0; }
    if (draws >= lim || !s_sl_pleft) return;
    const double t0 = perf_now(); int made = 0;
    for (int i = 0; i < s_slp_n && s_paj_live < 160 && perf_now() - t0 < 0.006; i++) {
        sl_pipe* p = &s_slp[i];
        if (p->done || !s_slv[p->v].done || !s_slf[p->f].ea) continue;
        sl_vp* v = &s_slv[p->v]; sl_fp* f = &s_slf[p->f];
        if (v->slot < 0 || v->slot >= s_d3d.vp_vs_n || s_d3d.vp_vs[v->slot].hash != v->hash) {
            v->slot = -1; for (int k = 0; k < s_d3d.vp_vs_n; k++) if (s_d3d.vp_vs[k].hash == v->hash) v->slot = k;
            if (v->slot < 0) { p->done = 1; s_sl_pleft--; continue; } }
        if (s_d3d.vp_vs[v->slot].pending) continue;
        if (rsx_fp_code_hash(vm_base + f->ea, f->bytes) != f->hash) { f->ea = 0; continue; }
        const u32 osr = s_srgb_next, oat = s_at_next; const int od = s_pso_defer;
        s_srgb_next = p->srgb; s_at_next = p->at; s_pso_defer = 1; s_sl_ea = f->ea;
        vp_get_fp_pso(v->slot, p->fp_addr, p->blend, p->nrt, (DXGI_FORMAT)p->rtfmt, p->ctrl, p->cmask,
                      p->cull | poly_off_key(p->ps, p->pb), p->cube, p->zs, p->shadow_key, p->sh, p->gamma);
        s_sl_ea = 0; s_srgb_next = osr; s_at_next = oat; s_pso_defer = od;
        p->done = 1; s_sl_pleft--; made++;
    }
    static int total = 0; total += made;
    static int said = 0; if (total != said && !made && s_paj_live == 0) { said = total;
        fprintf(stderr, "[SLWARM] f%llu %d of %d pipelines built%c", (unsigned long long)s_d3d.frame_count, total, s_slp_n, 10); }
}
