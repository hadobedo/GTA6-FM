/* fm_bridge.h - shared state between MVFG and GTA6-FM.
 * Lives in the game's .bss at a fixed address (0xe7c5800..0xe7c5900), between mvview's
 * mv_pub (0xe7c5500) and reg_shared (0xe7c6000). MVFG initialises it and writes the pad
 * state; GTA6-FM writes the overlay layer descriptor and reads the pad state.
 *
 * Tile data: MVFG allocates two buffers at menu_install (aligned_alloc from the module's
 * heap, game-process VA). GTA6-FM renders into one while MVFG's present thread reads the
 * other; fm_col_va / fm_alpha_va point to whichever is live. */
#pragma once
#include <stdint.h>

#define FM_BRIDGE_OFF  0xe7c5800u
#define FM_BRIDGE_MAGIC UINT64_C(0x4742444d46365347) /* "GS6FMDBG" */
#define FM_LAYER_MAGIC  UINT64_C(0x5259414c4d465347) /* "GSFMLAYR" */

#define FM_MAX_TW 4u   /* max tiles wide  (512px) */
#define FM_MAX_TH 8u   /* max tiles tall  (1024px) — must match deployed MVFG */
#define FM_TILE_TEXELS 16384u /* 128x128 texels per tile */
/* per-buffer sizes */
#define FM_COL_BYTES   (FM_MAX_TW * FM_MAX_TH * FM_TILE_TEXELS * 4u)  /* ~1.5 MiB */
#define FM_ALPHA_BYTES (FM_MAX_TW * FM_MAX_TH * FM_TILE_TEXELS)       /* ~384 KiB */
#define FM_BUF_BYTES   (FM_COL_BYTES + FM_ALPHA_BYTES)                 /* ~1.9 MiB */

struct fm_bridge
{
    uint64_t magic;          /* FM_BRIDGE_MAGIC when MVFG has initialised this struct */
    uint32_t mvfg_menu_open; /* 1 while MVFG's own menu is showing */
    uint32_t pad_buttons;    /* merged buttons from all pad handles (written every pad read) */
    uint64_t pad_seq;        /* incremented on every pad write */

    /* tile-data buffers allocated by MVFG (game-process VA, two for double-buffering) */
    uint64_t buf_va[2];      /* base VA of each buffer; 0 = not allocated */
    uint64_t buf_bytes;      /* FM_BUF_BYTES — col first, then alpha */

    /* overlay layer: written by GTA6-FM via kernel_proc_copyin, read by MVFG's present thread.
     * fm_col_va / fm_alpha_va point into one of buf_va[]; MVFG reads them every frame. */
    uint64_t fm_magic;       /* FM_LAYER_MAGIC when the layer below is valid */
    uint32_t fm_tx0, fm_ty0; /* tile origin in display buffer (30x17 grid) */
    uint32_t fm_tw, fm_th;   /* tile count */
    uint64_t fm_col_va;      /* VA of tile-ordered pixel data (col: tw*th*FM_TILE_TEXELS uint32s) */
    uint64_t fm_alpha_va;    /* VA of alpha data for HDR (tw*th*FM_TILE_TEXELS bytes; 0 for SDR) */
    float    fm_alpha;       /* global alpha multiplier (unused for now, set 1.0) */
    uint32_t fm_hdr;         /* 1 = HDR 2:10:10:10 PQ, 0 = SDR RGBA8 */
    uint32_t fm_active;      /* 1 = composite this layer; 0 = skip */
    uint32_t fm_menu_open;   /* 1 = FM's menu is showing — MVFG should suppress game pad */
    uint64_t fm_seq;         /* bumped by GTA6-FM on every update */
};
