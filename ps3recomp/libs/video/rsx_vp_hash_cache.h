#ifndef RSX_VP_HASH_CACHE_H
#define RSX_VP_HASH_CACHE_H

#include <stdint.h>
#include <string.h>

/* Exact-content memo for repeatedly uploaded vertex programs. The sampled
 * signature only selects a bucket: a full byte comparison validates every hit,
 * including programs rewritten at the same guest address. No address or dirty
 * flag can make a stale program hash survive. At most 2 MiB of BSS is reserved;
 * only the actual program bytes in occupied entries need to be touched. */
#define RSX_VP_HASH_BYTES 16384u
#define RSX_VP_HASH_BUCKETS 64u
typedef struct {
    uint32_t size, hash;
    uint8_t code[RSX_VP_HASH_BYTES];
} rsx_vp_hash_entry;
typedef struct {
    rsx_vp_hash_entry entries[RSX_VP_HASH_BUCKETS][2];
    uint8_t next[RSX_VP_HASH_BUCKETS];
} rsx_vp_hash_cache;

static inline uint32_t rsx_vp_hash_raw(const uint8_t* code, uint32_t size)
{
    uint32_t hash = 2166136261u;
    for (uint32_t i = 0; i < size; i++) { hash ^= code[i]; hash *= 16777619u; }
    return hash ? hash : 1u;
}

static inline uint32_t rsx_vp_hash_cached(rsx_vp_hash_cache* cache,
                                          const uint8_t* code, uint32_t size)
{
    if (size < 4 || size > RSX_VP_HASH_BYTES) return rsx_vp_hash_raw(code, size);
    uint32_t first, middle, last;
    memcpy(&first, code, 4);
    memcpy(&middle, code + ((size / 2) & ~3u), 4);
    memcpy(&last, code + size - 4, 4);
    const uint32_t signature = first ^ ((middle << 11) | (middle >> 21)) ^
        ((last << 23) | (last >> 9)) ^ (size * 0x9E3779B1u);
    const uint32_t bucket = (signature * 2654435761u) >> 26;
    for (uint32_t way = 0; way < 2; way++) {
        const rsx_vp_hash_entry* entry = &cache->entries[bucket][way];
        if (entry->size == size && memcmp(entry->code, code, size) == 0)
            return entry->hash;
    }
    rsx_vp_hash_entry* entry = &cache->entries[bucket][cache->next[bucket]];
    cache->next[bucket] ^= 1;
    const uint32_t hash = rsx_vp_hash_raw(code, size);
    memcpy(entry->code, code, size);
    entry->size = size;
    entry->hash = hash;
    return hash;
}

#endif
