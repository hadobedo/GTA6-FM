/* VI-Patch radio inject (RADIO-INJECT.md): our songs played by the game's own wave player.
 * Installed as slot 0 of the game's wave player vtable (RVA 0xA395598, original GenerateFrame 0x6049F0).
 *   1. run the game's GenerateFrame (it decodes 256 samples per channel into the mixer buffers)
 *   2. if this wave player belongs to the target station (word +0x34 == RS.target), overwrite its channel buffers
 *      with 256 frames of our music from the ring (filled by vi-radio.elf through game memory writes)
 * One 256-frame block per mixer tick (game clock [[0xE7BB860] + 0x1548]): every source of the station in the same tick
 * (car, portable radio, both channels) gets the same block.
 * Code pages are execute-only: no constants in memory (K() = immediates), the link fails if anything lands in .rodata.
 */
typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32; typedef unsigned long long u64;
typedef short s16;

#define NFR  65536u                 /* ring frames (stereo int16), 1.36 s */
#define BLK  0xC00u               /* block: 256 float L, 256 float R, 256 float mono */
#define RING_BYTES (BLK + NFR * 4u)
#define MAGIC 0x44415249u           /* "IRAD": the payload wrote the state */

struct RS {                         /* bss 0xE7C6E00 (RVA), 0x50 bytes */
    u64 mallocfn;                   /* +0x00 payload: game's malloc */
    u64 ring;                       /* +0x08 cave: block (BLK) + NFR frames (int16 stereo) */
    u32 wpos;                       /* +0x10 player: frames written */
    u32 rpos;                       /* +0x14 cave: frames played */
    u32 target;                     /* +0x18 payload: station sound id (station +0x8), 0xFFFF = none */
    u32 clock;                      /* +0x1C cave: last mixer tick */
    float gain;                     /* +0x20 player: volume / 32768 */
    u32 have;                       /* +0x24 unused */
    u32 lock;                       /* +0x28 cave: malloc done once */
    u32 ver;                        /* +0x2C payload: MAGIC */
    u32 calls, hits, under, allocs; /* +0x30 counters */
    u32 flushreq;                   /* +0x40 player: ++ = drop what is queued (next / previous track) */
    u32 flushseen;                  /* +0x44 cave */
    u32 frames;                     /* +0x48 cave: blocks taken from the ring */
    u32 lastch;                     /* +0x4C cave: channels of the last hit */
};

extern struct RS RIST __attribute__((visibility("hidden")));
extern u64 AUDG __attribute__((visibility("hidden")));     /* [0xE7BB860] audio globals, +0x1548 = mixer tick */
extern u64 OUTG __attribute__((visibility("hidden")));     /* [0xDD42B98] +0x28 = mixer channel buffers */
extern u8 GENF(void *wp) __attribute__((visibility("hidden")));

static inline float K(u32 bits) { float f; __asm__("movd %1, %0" : "=x"(f) : "r"(bits)); return f; }

u8 ri_gen(u8 *wp) {
    u8 r = GENF(wp);
    volatile struct RS *s = &RIST;
    if (s->ver != MAGIC) return r;
    s->calls++;
    u8 *ring = (u8 *)s->ring;
    if (!ring) {                                            /* first call: the game's malloc gives us the ring, once */
        if (s->mallocfn && !__atomic_exchange_n(&s->lock, 1u, __ATOMIC_ACQ_REL)) {
            void *p = ((void *(*)(u64))s->mallocfn)(RING_BYTES);
            s->allocs++;
            if (p) s->ring = (u64)p;
        }
        return r;
    }
    if (!r) return r;
    if (*(const u16 *)(wp + 0x34) != (u16)s->target) return r;
    u64 g = AUDG, o = OUTG;
    if (!g || !o) return r;
    u64 ob = *(const u64 *)(o + 0x28);
    if (!ob) return r;
    u32 clk = *(const volatile u32 *)(g + 0x1548);
    u32 old = s->clock;
    float *blk = (float *)ring;
    if (clk != old && __atomic_compare_exchange_n(&s->clock, &old, clk, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        u32 w = s->wpos, rp = s->rpos;
        if (s->flushreq != s->flushseen) { s->flushseen = s->flushreq; rp = w; }
        u32 avail = w - rp;
        if (avail > NFR) { rp = w; avail = 0; }             /* player restarted / far behind: start fresh */
        float gn = s->gain, half = K(0x3f000000u);
        int ok = avail >= 256;
        if (!ok) gn = K(0);                                 /* nothing queued: silence, never the game's song */
        const s16 *src = (const s16 *)(ring + BLK);
        for (u32 k = 0; k < 256; k++) {
            u32 j = ((rp + k) & (NFR - 1)) * 2;
            float l = (float)src[j] * gn, rr = (float)src[j + 1] * gn;
            blk[k] = l; blk[256 + k] = rr; blk[512 + k] = (l + rr) * half;
        }
        if (ok) { rp += 256; s->frames++; } else s->under++;
        s->rpos = rp;
    }
    u32 ch = *(const u16 *)(wp + 0x78);
    if (ch > 8) ch = 8;
    for (u32 i = 0; i < ch; i++) {
        u32 slot = *(const u16 *)(wp + 8 + 2 * i);
        if (slot == 0xFFFF) continue;
        const float *c = blk + (ch == 1 ? 512 : (i & 1) * 256);
        void *out = (void *)(ob + (u64)slot * 0x400);
        u64 n = 256;
        __asm__ volatile("rep movsl" : "+D"(out), "+S"(c), "+c"(n) : : "memory");
    }
    s->lastch = ch;
    s->hits++;
    return r;
}
