/* Shader lists: compile a scene's shaders before its first draw asks for them.
 *
 * A pipeline is built from the guest's vertex and fragment programs plus the
 * draw's render state, and the backend only learns that state from the draw.
 * SHADER_REC=<file> writes both down for every pipeline a run builds: hashes of
 * the programs and the state, no program code. Included by rsx_d3d12_backend.c.
 *
 *   V <vs hash> <head> <bytes> <clip ctl> <key>
 *   P <vs hash> <fp addr> <head> <bytes> <code hash> <blend> <nrt> <rtfmt> <ctrl> <cmask> <cull>
 *     <poly scale> <poly bias> <cube> <zs> <shadow key> <srgb> <alpha test> <shadow[16]> <gamma[16]> <key>
 *
 * head = hash of the first instruction (16 bytes, never a constant): it finds
 * the program in guest memory. key = 16 bits of its first word. */
static CRITICAL_SECTION s_sl_cs;
static INIT_ONCE s_sl_once = INIT_ONCE_STATIC_INIT;
static FILE* s_sl_rec;
static u32 sl_head(const u8* p)
{
    u32 h = 2166136261u;
    for (int i = 0; i < 16; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}
/* 16 bits of the first word: the scan's quick test. */
static u32 sl_key(const u8* p) { u32 w; memcpy(&w, p, 4); return (w * 0x9E3779B1u) >> 16; }
static u32 s_sl_ea = 0;      /* render thread: vp_get_fp_pso builds from the program at this address */
static int s_sl_vs = 0;      /* guest thread: vp_get_vs_impl builds ahead of need */
static HANDLE s_sl_sem = NULL;
static void sl_warm_guest(void);
static void paj_want_vs(u32 hash);
static BOOL CALLBACK sl_rec_init(PINIT_ONCE o, PVOID a, PVOID* c)
{
    (void)o; (void)a; (void)c;
    InitializeCriticalSection(&s_sl_cs);
    const char* e = getenv("SHADER_REC");
    if (e && *e) s_sl_rec = fopen(e, "a");
    return TRUE;
}
static int sl_recording(void)
{
    InitOnceExecuteOnce(&s_sl_once, sl_rec_init, NULL, NULL);
    return s_sl_rec != NULL;
}
static void sl_rec_vs(const u8* uc, u32 len, u32 hash, u32 clip)
{
    if (!sl_recording()) return;
    EnterCriticalSection(&s_sl_cs);
    fprintf(s_sl_rec, "V %08X %08X %u %X %X\n", hash, sl_head(uc), len, clip, sl_key(uc));
    fflush(s_sl_rec);
    LeaveCriticalSection(&s_sl_cs);
}
