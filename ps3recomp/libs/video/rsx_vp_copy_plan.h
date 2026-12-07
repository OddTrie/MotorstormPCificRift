#ifndef RSX_VP_COPY_PLAN_H
#define RSX_VP_COPY_PLAN_H
#include <stdint.h>
#include <string.h>

/* Inspect the final generated HLSL, after shader rewrites. Literal vp_c[N]
 * accesses become contiguous upload ranges. Any indirect/unknown expression
 * requires a complete bank. Comments may cause extra copies, never omissions.
 * Keep c0..3 for the backend's projection fallback and debug conventions. */
#define RSX_VP_COPY_RANGES 16
struct rsx_vp_copy_range { uint16_t first, count; };
typedef struct {
    uint16_t count, used;
    int exact;
    struct rsx_vp_copy_range ranges[RSX_VP_COPY_RANGES];
} rsx_vp_copy_plan;

static inline void rsx_vp_copy_plan_build(const char* hlsl, rsx_vp_copy_plan* out)
{
    uint8_t used[512] = {1,1,1,1};
    memset(out, 0, sizeof *out);
    if (!hlsl) return;
    const char* p = hlsl;
    while ((p = strstr(p, "vp_c")) != NULL) {
        const char* token = p;
        p += 4;
        const char before = token > hlsl ? token[-1] : 0;
        const char after = *p;
        if ((before >= 'a' && before <= 'z') || (before >= 'A' && before <= 'Z') ||
            (before >= '0' && before <= '9') || before == '_' ||
            (after >= 'a' && after <= 'z') || (after >= 'A' && after <= 'Z') ||
            (after >= '0' && after <= '9') || after == '_') continue;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p++ != '[') return;
        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') return;
        unsigned index = 0;
        while (*p >= '0' && *p <= '9') {
            index = index * 10u + (unsigned)(*p++ - '0');
            if (index > 512u) return;
        }
        while (*p == ' ' || *p == '\t') p++;
        if (*p++ != ']') return;
        if (index == 512u) {
            /* Only the exact generated declaration may use index 512. */
            if (token < hlsl + 7 || memcmp(token - 7, "float4 ", 7) != 0) return;
            continue;
        }
        used[index] = 1;
    }
    for (unsigned i = 0; i < 512;) {
        if (!used[i]) { i++; continue; }
        unsigned first = i;
        do { i++; } while (i < 512 && used[i]);
        if (out->count == RSX_VP_COPY_RANGES) { memset(out, 0, sizeof *out); return; }
        out->ranges[out->count].first = (uint16_t)first;
        out->ranges[out->count++].count = (uint16_t)(i - first);
        out->used = (uint16_t)(out->used + i - first);
    }
    out->exact = 1;
}

static inline unsigned rsx_vp_copy_constants(void* dst, const void* src,
                                             const rsx_vp_copy_plan* plan)
{
    if (!plan || !plan->exact || plan->used >= 384) {
        memcpy(dst, src, 512u * 16u);
        return 512u * 16u;
    }
    for (unsigned i = 0; i < plan->count; i++) {
        const unsigned at = (unsigned)plan->ranges[i].first * 16u;
        memcpy((uint8_t*)dst + at, (const uint8_t*)src + at,
               (unsigned)plan->ranges[i].count * 16u);
    }
    return (unsigned)plan->used * 16u;
}
#endif
