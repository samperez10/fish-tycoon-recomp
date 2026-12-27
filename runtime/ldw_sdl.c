#define _GNU_SOURCE
#include "ft_runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_THREAD_LOCALS
#include "stb_image.h"

#ifdef FT_ANDROID_APP
#include <android/log.h>
#define SDL_LOG(...) __android_log_print(ANDROID_LOG_INFO, "FTSdl", __VA_ARGS__)
#else
#define SDL_LOG(...) ((void)0)
#endif

// SDL 1.2 constants
#define SDL_SWSURFACE   0x00000000u
#define SDL_SRCCOLORKEY 0x00001000u
#define SDL_SRCALPHA    0x00010000u

// Guest-memory SDL_PixelFormat offsets (40 bytes)
#define PF_PALETTE 0x00u
#define PF_BPP     0x04u
#define PF_BYPP    0x05u
#define PF_RLOSS   0x06u
#define PF_GLOSS   0x07u
#define PF_BLOSS   0x08u
#define PF_ALOSS   0x09u
#define PF_RSHIFT  0x0Au
#define PF_GSHIFT  0x0Bu
#define PF_BSHIFT  0x0Cu
#define PF_ASHIFT  0x0Du
#define PF_RMASK   0x10u
#define PF_GMASK   0x14u
#define PF_BMASK   0x18u
#define PF_AMASK   0x1Cu
#define PF_CKEY    0x20u
#define PF_ALPHA   0x24u
#define PF_SIZE    40u

// Guest-memory SDL_Surface offsets (60 bytes)
#define SF_FLAGS   0x00u
#define SF_FORMAT  0x04u
#define SF_W       0x08u
#define SF_H       0x0Cu
#define SF_PITCH   0x10u
#define SF_PIXELS  0x14u
#define SF_OFFSET  0x18u
#define SF_HWDATA  0x1Cu
#define SF_CLIP_X  0x20u
#define SF_CLIP_Y  0x22u
#define SF_CLIP_W  0x24u
#define SF_CLIP_H  0x26u
#define SF_LOCKED  0x2Cu
#define SF_REF     0x38u
#define SF_SIZE    60u

// Host-side SDL_RWops tracking (guest gets a small 32-byte guest struct with magic + slot index)
#define FT_MAX_RWOPS 128
typedef struct {
    bool used;
    bool owned_buf;
    uint8_t* data;
    size_t size;
    size_t pos;
    uint32_t guest_va;
} FTRWops;

static FTRWops g_rwops[FT_MAX_RWOPS];
static pthread_mutex_t g_ev_lock = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t arg_u32(CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline void ret_cdecl(CpuContext* c, uint32_t retval) {
    c->eax = retval;
    c->esp += 4u;
}

static void mask_shift_loss(uint32_t mask, uint8_t* out_shift, uint8_t* out_loss) {
    if (mask == 0) {
        *out_shift = 0;
        *out_loss = 8;
        return;
    }
    uint8_t shift = 0;
    while ((mask & 1u) == 0) { mask >>= 1; shift++; }
    uint8_t bits = 0;
    while ((mask & 1u) != 0) { mask >>= 1; bits++; }
    *out_shift = shift;
    *out_loss = (bits >= 8) ? 0 : (uint8_t)(8 - bits);
}

static uint32_t sdl_create_surface_internal(
    FTProcess* p, uint32_t flags, int w, int h, int depth,
    uint32_t rmask, uint32_t gmask, uint32_t bmask, uint32_t amask
) {
    if (w < 0) w = 0;
    if (h < 0) h = 0;
    if (depth <= 0) depth = 32;
    int bypp = (depth + 7) / 8;
    if (bypp < 1) bypp = 4;
    if (depth == 32 && rmask == 0 && gmask == 0 && bmask == 0) {
        // Windows 32-bit BGRA little-endian layout (matches SDL 1.2 on Win32!)
        rmask = 0x00FF0000u;
        gmask = 0x0000FF00u;
        bmask = 0x000000FFu;
    }

    uint32_t sf_va = ft_heap_alloc(p, SF_SIZE, true);
    uint32_t pf_va = ft_heap_alloc(p, PF_SIZE, true);
    uint32_t pitch = (uint32_t)(w * bypp);
    uint32_t px_bytes = pitch * (uint32_t)h;
    uint32_t px_va = px_bytes ? ft_heap_alloc(p, px_bytes, true) : 0;
    if (!sf_va || !pf_va || (px_bytes && !px_va)) {
        if (px_va) ft_heap_free(p, px_va);
        if (pf_va) ft_heap_free(p, pf_va);
        if (sf_va) ft_heap_free(p, sf_va);
        return 0;
    }

    uint8_t rs, rl, gs, gl, bs, bl, as, al;
    mask_shift_loss(rmask, &rs, &rl);
    mask_shift_loss(gmask, &gs, &gl);
    mask_shift_loss(bmask, &bs, &bl);
    mask_shift_loss(amask, &as, &al);

    uint8_t* m = p->cpu.mem;
    mem_wr32(m, pf_va + PF_PALETTE, 0u);
    m[pf_va + PF_BPP] = (uint8_t)depth;
    m[pf_va + PF_BYPP] = (uint8_t)bypp;
    m[pf_va + PF_RLOSS] = rl; m[pf_va + PF_GLOSS] = gl; m[pf_va + PF_BLOSS] = bl; m[pf_va + PF_ALOSS] = al;
    m[pf_va + PF_RSHIFT] = rs; m[pf_va + PF_GSHIFT] = gs; m[pf_va + PF_BSHIFT] = bs; m[pf_va + PF_ASHIFT] = as;
    mem_wr32(m, pf_va + PF_RMASK, rmask);
    mem_wr32(m, pf_va + PF_GMASK, gmask);
    mem_wr32(m, pf_va + PF_BMASK, bmask);
    mem_wr32(m, pf_va + PF_AMASK, amask);
    mem_wr32(m, pf_va + PF_CKEY, 0u);
    m[pf_va + PF_ALPHA] = 255u;

    uint32_t sf_flags = flags & ~0x80000001u; // SWSURFACE
    if (amask != 0) sf_flags |= SDL_SRCALPHA;
    mem_wr32(m, sf_va + SF_FLAGS, sf_flags);
    mem_wr32(m, sf_va + SF_FORMAT, pf_va);
    mem_wr32(m, sf_va + SF_W, (uint32_t)w);
    mem_wr32(m, sf_va + SF_H, (uint32_t)h);
    mem_wr16(m, sf_va + SF_PITCH, (uint16_t)pitch);
    mem_wr32(m, sf_va + SF_PIXELS, px_va);
    mem_wr16(m, sf_va + SF_CLIP_X, 0);
    mem_wr16(m, sf_va + SF_CLIP_Y, 0);
    mem_wr16(m, sf_va + SF_CLIP_W, (uint16_t)w);
    mem_wr16(m, sf_va + SF_CLIP_H, (uint16_t)h);
    mem_wr32(m, sf_va + SF_REF, 1u);
    return sf_va;
}

static void sdl_free_surface_internal(FTProcess* p, uint32_t sf_va) {
    if (!sf_va || sf_va == p->screen_surface_va) return;
    uint8_t* m = p->cpu.mem;
    int32_t ref = (int32_t)mem_rd32(m, sf_va + SF_REF);
    if (ref > 1) {
        mem_wr32(m, sf_va + SF_REF, (uint32_t)(ref - 1));
        return;
    }
    uint32_t pf_va = mem_rd32(m, sf_va + SF_FORMAT);
    uint32_t px_va = mem_rd32(m, sf_va + SF_PIXELS);
    if (px_va) ft_heap_free(p, px_va);
    if (pf_va) ft_heap_free(p, pf_va);
    ft_heap_free(p, sf_va);
}

static inline uint32_t pf_map_rgba(const uint8_t* m, uint32_t pf_va, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint32_t v = ((uint32_t)(r >> m[pf_va + PF_RLOSS]) << m[pf_va + PF_RSHIFT]) |
                 ((uint32_t)(g >> m[pf_va + PF_GLOSS]) << m[pf_va + PF_GSHIFT]) |
                 ((uint32_t)(b >> m[pf_va + PF_BLOSS]) << m[pf_va + PF_BSHIFT]);
    if (mem_rd32(m, pf_va + PF_AMASK) != 0) {
        v |= ((uint32_t)(a >> m[pf_va + PF_ALOSS]) << m[pf_va + PF_ASHIFT]);
    }
    return v;
}

static inline void pf_get_rgba(const uint8_t* m, uint32_t pf_va, uint32_t px, uint8_t* r, uint8_t* g, uint8_t* b, uint8_t* a) {
    uint32_t rmask = mem_rd32(m, pf_va + PF_RMASK);
    uint32_t gmask = mem_rd32(m, pf_va + PF_GMASK);
    uint32_t bmask = mem_rd32(m, pf_va + PF_BMASK);
    uint32_t amask = mem_rd32(m, pf_va + PF_AMASK);
    *r = (uint8_t)(((px & rmask) >> m[pf_va + PF_RSHIFT]) << m[pf_va + PF_RLOSS]);
    *g = (uint8_t)(((px & gmask) >> m[pf_va + PF_GSHIFT]) << m[pf_va + PF_GLOSS]);
    *b = (uint8_t)(((px & bmask) >> m[pf_va + PF_BSHIFT]) << m[pf_va + PF_BLOSS]);
    *a = amask ? (uint8_t)(((px & amask) >> m[pf_va + PF_ASHIFT]) << m[pf_va + PF_ALOSS]) : 255u;
}

static inline uint32_t read_px(const uint8_t* row, int x, int bypp) {
    if (bypp == 4) {
        uint32_t v;
        memcpy(&v, row + (size_t)x * 4u, 4);
        return v;
    }
    if (bypp == 3) {
        const uint8_t* p = row + (size_t)x * 3u;
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    }
    if (bypp == 2) {
        uint16_t v;
        memcpy(&v, row + (size_t)x * 2u, 2);
        return v;
    }
    return row[x];
}

static inline void write_px(uint8_t* row, int x, int bypp, uint32_t v) {
    if (bypp == 4) {
        memcpy(row + (size_t)x * 4u, &v, 4);
    } else if (bypp == 3) {
        uint8_t* p = row + (size_t)x * 3u;
        p[0] = (uint8_t)(v & 0xFFu);
        p[1] = (uint8_t)((v >> 8) & 0xFFu);
        p[2] = (uint8_t)((v >> 16) & 0xFFu);
    } else if (bypp == 2) {
        uint16_t v16 = (uint16_t)v;
        memcpy(row + (size_t)x * 2u, &v16, 2);
    } else {
        row[x] = (uint8_t)v;
    }
}

static uint32_t sdl_convert_surface(FTProcess* p, uint32_t src_va, bool with_alpha) {
    if (!src_va) return 0;
    uint8_t* m = p->cpu.mem;
    int w = (int)mem_rd32(m, src_va + SF_W);
    int h = (int)mem_rd32(m, src_va + SF_H);
    uint32_t spf = mem_rd32(m, src_va + SF_FORMAT);
    uint32_t spx = mem_rd32(m, src_va + SF_PIXELS);
    uint16_t spitch = mem_rd16(m, src_va + SF_PITCH);
    int sbypp = m[spf + PF_BYPP];
    uint32_t amask = with_alpha ? 0xFF000000u : 0x00000000u;
    uint32_t dst_va = sdl_create_surface_internal(p, with_alpha ? SDL_SRCALPHA : 0u, w, h, 32,
                                                  0x00FF0000u, 0x0000FF00u, 0x000000FFu, amask);
    if (!dst_va) return 0;
    uint32_t dpf = mem_rd32(m, dst_va + SF_FORMAT);
    uint32_t dpx = mem_rd32(m, dst_va + SF_PIXELS);
    uint16_t dpitch = mem_rd16(m, dst_va + SF_PITCH);

    // Copy colorkey & per-surface alpha metadata
    uint32_t sflags = mem_rd32(m, src_va + SF_FLAGS);
    if (!with_alpha && (sflags & SDL_SRCCOLORKEY)) {
        uint8_t cr, cg, cb, ca;
        pf_get_rgba(m, spf, mem_rd32(m, spf + PF_CKEY), &cr, &cg, &cb, &ca);
        mem_wr32(m, dpf + PF_CKEY, pf_map_rgba(m, dpf, cr, cg, cb, 255));
        mem_wr32(m, dst_va + SF_FLAGS, mem_rd32(m, dst_va + SF_FLAGS) | SDL_SRCCOLORKEY);
    }
    m[dpf + PF_ALPHA] = m[spf + PF_ALPHA];

    for (int y = 0; y < h; y++) {
        const uint8_t* sr = m + spx + (size_t)y * spitch;
        uint8_t* dr = m + dpx + (size_t)y * dpitch;
        for (int x = 0; x < w; x++) {
            uint8_t r, g, b, a;
            pf_get_rgba(m, spf, read_px(sr, x, sbypp), &r, &g, &b, &a);
            uint32_t out = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b | (with_alpha ? ((uint32_t)a << 24) : 0u);
            memcpy(dr + (size_t)x * 4u, &out, 4);
        }
    }
    return dst_va;
}

static uint32_t decode_image_to_surface(FTProcess* p, const uint8_t* data, size_t size) {
    int w = 0, h = 0, comp = 0;
    unsigned char* rgba = stbi_load_from_memory(data, (int)size, &w, &h, &comp, 4);
    if (!rgba) return 0;
    bool has_alpha = (comp == 4 || comp == 2);
    uint32_t amask = has_alpha ? 0xFF000000u : 0x00000000u;
    uint32_t sf_va = sdl_create_surface_internal(p, has_alpha ? SDL_SRCALPHA : 0u, w, h, 32,
                                                 0x00FF0000u, 0x0000FF00u, 0x000000FFu, amask);
    if (!sf_va) { stbi_image_free(rgba); return 0; }
    uint8_t* dst = p->cpu.mem + mem_rd32(p->cpu.mem, sf_va + SF_PIXELS);
    size_t n = (size_t)w * (size_t)h;
    for (size_t i = 0; i < n; i++) {
        uint8_t r = rgba[i * 4 + 0];
        uint8_t g = rgba[i * 4 + 1];
        uint8_t b = rgba[i * 4 + 2];
        uint8_t a = has_alpha ? rgba[i * 4 + 3] : 0u;
        uint32_t px = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
        memcpy(dst + i * 4u, &px, 4);
    }
    stbi_image_free(rgba);
    return sf_va;
}

static uint32_t rwops_alloc(FTProcess* p, uint8_t* data, size_t size, bool owned) {
    for (int i = 0; i < FT_MAX_RWOPS; i++) {
        if (!g_rwops[i].used) {
            uint32_t gva = ft_heap_alloc(p, 32u, true);
            if (!gva) return 0;
            mem_wr32(p->cpu.mem, gva + 0u, 0x52574F50u); // 'RWOP'
            mem_wr32(p->cpu.mem, gva + 4u, (uint32_t)i);
            g_rwops[i].used = true;
            g_rwops[i].owned_buf = owned;
            g_rwops[i].data = data;
            g_rwops[i].size = size;
            g_rwops[i].pos = 0;
            g_rwops[i].guest_va = gva;
            return gva;
        }
    }
    return 0;
}

static FTRWops* rwops_lookup(FTProcess* p, uint32_t gva) {
    if (!gva) return NULL;
    if (mem_rd32(p->cpu.mem, gva) != 0x52574F50u) return NULL;
    uint32_t idx = mem_rd32(p->cpu.mem, gva + 4u);
    if (idx >= FT_MAX_RWOPS || !g_rwops[idx].used) return NULL;
    return &g_rwops[idx];
}

static void rwops_free(FTProcess* p, uint32_t gva) {
    FTRWops* rw = rwops_lookup(p, gva);
    if (!rw) return;
    if (rw->owned_buf && rw->data) free(rw->data);
    rw->used = false;
    rw->data = NULL;
    ft_heap_free(p, gva);
}

// ---------------- Event Queue API ----------------
void ft_push_event(FTProcess* p, const FTQueuedEvent* ev) {
    pthread_mutex_lock(&g_ev_lock);
    if (p->ev_count < FT_EV_QUEUE_CAP) {
        p->ev_q[p->ev_tail] = *ev;
        p->ev_tail = (p->ev_tail + 1u) % FT_EV_QUEUE_CAP;
        p->ev_count++;
    }
    pthread_mutex_unlock(&g_ev_lock);
}

void ft_inject_mouse_move(FTProcess* p, int32_t gx, int32_t gy) {
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx >= FT_SCREEN_W) gx = FT_SCREEN_W - 1;
    if (gy >= FT_SCREEN_H) gy = FT_SCREEN_H - 1;
    FTQueuedEvent ev = {0};
    ev.type = FT_EV_MOUSEMOTION;
    ev.x = gx; ev.y = gy;
    ft_push_event(p, &ev);
}

void ft_inject_mouse_button(FTProcess* p, int32_t btn, bool down, int32_t gx, int32_t gy) {
    if (gx < 0) gx = 0;
    if (gy < 0) gy = 0;
    if (gx >= FT_SCREEN_W) gx = FT_SCREEN_W - 1;
    if (gy >= FT_SCREEN_H) gy = FT_SCREEN_H - 1;
    FTQueuedEvent ev = {0};
    ev.type = down ? FT_EV_MOUSEBUTTONDOWN : FT_EV_MOUSEBUTTONUP;
    ev.button = btn;
    ev.x = gx; ev.y = gy;
    ft_push_event(p, &ev);
}

void ft_inject_key(FTProcess* p, int32_t sdl_sym, bool down, uint16_t unicode) {
    FTQueuedEvent ev = {0};
    ev.type = down ? FT_EV_KEYDOWN : FT_EV_KEYUP;
    ev.sym = sdl_sym;
    ev.unicode = unicode;
    ft_push_event(p, &ev);
}

void ft_inject_char(FTProcess* p, uint16_t ch) {
    int32_t sym = (ch >= 'A' && ch <= 'Z') ? (ch + 32) : ch;
    ft_inject_key(p, sym, true, ch);
    ft_inject_key(p, sym, false, 0);
}

void ft_request_quit(FTProcess* p) {
    p->quit_requested = true;
    FTQueuedEvent ev = {0};
    ev.type = FT_EV_QUIT;
    ft_push_event(p, &ev);
}

void ft_sdl_init(FTProcess* p) {
    memset(g_rwops, 0, sizeof(g_rwops));
    p->present_rgba = (uint32_t*)calloc((size_t)FT_SCREEN_W * FT_SCREEN_H, sizeof(uint32_t));
}

void ft_sdl_shutdown(FTProcess* p) {
    for (int i = 0; i < FT_MAX_RWOPS; i++) {
        if (g_rwops[i].used && g_rwops[i].owned_buf && g_rwops[i].data) {
            free(g_rwops[i].data);
        }
        g_rwops[i].used = false;
    }
    free(p->present_rgba);
    p->present_rgba = NULL;
}

// ---------------- SDL.dll & SDL_image.dll Call Dispatcher ----------------
bool ft_sdl_call(FTProcess* p, const char* dll, const char* sym) {
    CpuContext* c = &p->cpu;
    uint8_t* m = c->mem;

    if (strcasecmp(dll, "SDL_image.dll") == 0) {
        if (!strcmp(sym, "IMG_Load")) {
            const char* path = (const char*)(m + arg_u32(c, 0));
            uint8_t* buf = NULL;
            size_t sz = 0;
            uint32_t sf = 0;
            if (ft_vfs_read_all(p, path, &buf, &sz)) {
                sf = decode_image_to_surface(p, buf, sz);
                free(buf);
            }
            ret_cdecl(c, sf);
            return true;
        }
        if (!strcmp(sym, "IMG_LoadTyped_RW")) {
            uint32_t rw_va = arg_u32(c, 0);
            uint32_t freesrc = arg_u32(c, 1);
            FTRWops* rw = rwops_lookup(p, rw_va);
            uint32_t sf = 0;
            if (rw && rw->data && rw->size > 0) {
                sf = decode_image_to_surface(p, rw->data, rw->size);
            }
            if (freesrc && rw) rwops_free(p, rw_va);
            ret_cdecl(c, sf);
            return true;
        }
        return false;
    }

    if (strcasecmp(dll, "SDL.dll") != 0) return false;

    if (!strcmp(sym, "SDL_Init")) { ret_cdecl(c, 0u); return true; }
    if (!strcmp(sym, "SDL_Quit")) { ret_cdecl(c, 0u); return true; }
    if (!strcmp(sym, "SDL_SetModuleHandle")) { ret_cdecl(c, 0u); return true; }
    if (!strcmp(sym, "SDL_RegisterApp")) { ret_cdecl(c, 0u); return true; }
    if (!strcmp(sym, "SDL_WM_SetIcon")) { ret_cdecl(c, 0u); return true; }

    if (!strcmp(sym, "SDL_ShowCursor")) {
        int32_t toggle = (int32_t)arg_u32(c, 0);
        bool prev = p->cursor_visible;
        if (toggle == 0) p->cursor_visible = false;
        else if (toggle == 1) p->cursor_visible = true;
        ret_cdecl(c, prev ? 1u : 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_EnableUNICODE")) {
        int32_t enable = (int32_t)arg_u32(c, 0);
        bool prev = p->unicode_enabled;
        if (enable >= 0) p->unicode_enabled = (enable != 0);
        ret_cdecl(c, prev ? 1u : 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_GetTicks")) {
        ret_cdecl(c, ft_now_ms(p));
        return true;
    }
    if (!strcmp(sym, "SDL_Delay")) {
        uint32_t ms = arg_u32(c, 0);
        if (!p->headless_fast && ms > 0) {
            if (ms > 100u) ms = 100u;
            usleep(ms * 1000u);
        } else if (p->headless_fast) {
            p->time_offset_ms += (ms > 0 ? ms : 16);
        }
        ret_cdecl(c, 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_SetVideoMode")) {
        int w = (int)arg_u32(c, 0);
        int h = (int)arg_u32(c, 1);
        int bpp = (int)arg_u32(c, 2);
        if (w <= 0) w = FT_SCREEN_W;
        if (h <= 0) h = FT_SCREEN_H;
        if (bpp <= 0) bpp = 32;
        if (!p->screen_surface_va) {
            p->screen_surface_va = sdl_create_surface_internal(
                p, SDL_SWSURFACE, w, h, 32, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0x00000000u);
            SDL_LOG("SDL_SetVideoMode(%dx%dx%d) -> 0x%08x", w, h, bpp, p->screen_surface_va);
        }
        ret_cdecl(c, p->screen_surface_va);
        return true;
    }
    if (!strcmp(sym, "SDL_Flip")) {
        uint32_t sf_va = arg_u32(c, 0);
        if (!sf_va) sf_va = p->screen_surface_va;
        if (sf_va && p->present_rgba) {
            int w = (int)mem_rd32(m, sf_va + SF_W);
            int h = (int)mem_rd32(m, sf_va + SF_H);
            uint16_t pitch = mem_rd16(m, sf_va + SF_PITCH);
            uint32_t px_va = mem_rd32(m, sf_va + SF_PIXELS);
            if (w == FT_SCREEN_W && h == FT_SCREEN_H && px_va) {
                for (int y = 0; y < h; y++) {
                    const uint32_t* src = (const uint32_t*)(m + px_va + (size_t)y * pitch);
                    uint32_t* dst = p->present_rgba + (size_t)y * (size_t)w;
                    for (int x = 0; x < w; x++) {
                        uint32_t v = src[x];
                        // Guest BGRA (0x00RRGGBB) -> GLES RGBA8888 (0xFFBBGGRR in LE memory: R,G,B,A)
                        uint8_t r = (uint8_t)((v >> 16) & 0xFFu);
                        uint8_t g = (uint8_t)((v >> 8) & 0xFFu);
                        uint8_t b = (uint8_t)(v & 0xFFu);
                        dst[x] = 0xFF000000u | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
                    }
                }
                p->frame_count++;
                ft_tick_game_thread(p);
                if (p->headless_fast) {
                    p->time_offset_ms += 34; // Advance simulated 30 FPS clock in headless tests
                }
                if (p->on_present) {
                    p->on_present(p->cb_user, p->present_rgba, w, h);
                }
            }
        }
        // Cooperative pause sleep on Android backgrounding
        while (p->paused && !p->quit_requested) {
            usleep(20000);
        }
        ret_cdecl(c, 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_CreateRGBSurface")) {
        uint32_t flags = arg_u32(c, 0);
        int w = (int)arg_u32(c, 1);
        int h = (int)arg_u32(c, 2);
        int depth = (int)arg_u32(c, 3);
        uint32_t rm = arg_u32(c, 4), gm = arg_u32(c, 5), bm = arg_u32(c, 6), am = arg_u32(c, 7);
        ret_cdecl(c, sdl_create_surface_internal(p, flags, w, h, depth, rm, gm, bm, am));
        return true;
    }
    if (!strcmp(sym, "SDL_FreeSurface")) {
        sdl_free_surface_internal(p, arg_u32(c, 0));
        ret_cdecl(c, 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_LockSurface") || !strcmp(sym, "SDL_UnlockSurface")) {
        ret_cdecl(c, 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_DisplayFormat")) {
        ret_cdecl(c, sdl_convert_surface(p, arg_u32(c, 0), false));
        return true;
    }
    if (!strcmp(sym, "SDL_DisplayFormatAlpha")) {
        ret_cdecl(c, sdl_convert_surface(p, arg_u32(c, 0), true));
        return true;
    }
    if (!strcmp(sym, "SDL_MapRGB")) {
        uint32_t pf = arg_u32(c, 0);
        uint8_t r = (uint8_t)arg_u32(c, 1), g = (uint8_t)arg_u32(c, 2), b = (uint8_t)arg_u32(c, 3);
        ret_cdecl(c, pf ? pf_map_rgba(m, pf, r, g, b, 255u) : 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_MapRGBA")) {
        uint32_t pf = arg_u32(c, 0);
        uint8_t r = (uint8_t)arg_u32(c, 1), g = (uint8_t)arg_u32(c, 2), b = (uint8_t)arg_u32(c, 3), a = (uint8_t)arg_u32(c, 4);
        ret_cdecl(c, pf ? pf_map_rgba(m, pf, r, g, b, a) : 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_GetRGBA")) {
        uint32_t px = arg_u32(c, 0), pf = arg_u32(c, 1);
        uint32_t pr = arg_u32(c, 2), pg = arg_u32(c, 3), pb = arg_u32(c, 4), pa = arg_u32(c, 5);
        uint8_t r = 0, g = 0, b = 0, a = 255;
        if (pf) pf_get_rgba(m, pf, px, &r, &g, &b, &a);
        if (pr) m[pr] = r;
        if (pg) m[pg] = g;
        if (pb) m[pb] = b;
        if (pa) m[pa] = a;
        ret_cdecl(c, 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_FillRect")) {
        uint32_t dst_va = arg_u32(c, 0), rc_va = arg_u32(c, 1), color = arg_u32(c, 2);
        if (dst_va) {
            int dw = (int)mem_rd32(m, dst_va + SF_W);
            int dh = (int)mem_rd32(m, dst_va + SF_H);
            uint16_t dpitch = mem_rd16(m, dst_va + SF_PITCH);
            uint32_t dpx = mem_rd32(m, dst_va + SF_PIXELS);
            uint32_t dpf = mem_rd32(m, dst_va + SF_FORMAT);
            int dbypp = m[dpf + PF_BYPP];
            int x0 = 0, y0 = 0, x1 = dw, y1 = dh;
            if (rc_va) {
                x0 = (int)(int16_t)mem_rd16(m, rc_va + 0u);
                y0 = (int)(int16_t)mem_rd16(m, rc_va + 2u);
                x1 = x0 + (int)mem_rd16(m, rc_va + 4u);
                y1 = y0 + (int)mem_rd16(m, rc_va + 6u);
            }
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > dw) x1 = dw;
            if (y1 > dh) y1 = dh;
            for (int y = y0; y < y1; y++) {
                uint8_t* row = m + dpx + (size_t)y * dpitch;
                if (dbypp == 4) {
                    uint32_t* p32 = (uint32_t*)row;
                    for (int x = x0; x < x1; x++) p32[x] = color;
                } else {
                    for (int x = x0; x < x1; x++) write_px(row, x, dbypp, color);
                }
            }
        }
        ret_cdecl(c, 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_UpperBlit")) {
        uint32_t src_va = arg_u32(c, 0), sr_va = arg_u32(c, 1);
        uint32_t dst_va = arg_u32(c, 2), dr_va = arg_u32(c, 3);
        if (!src_va || !dst_va) { ret_cdecl(c, (uint32_t)-1); return true; }

        int sw = (int)mem_rd32(m, src_va + SF_W), sh = (int)mem_rd32(m, src_va + SF_H);
        int dw = (int)mem_rd32(m, dst_va + SF_W), dh = (int)mem_rd32(m, dst_va + SF_H);
        int sx = 0, sy = 0, bw = sw, bh = sh;
        if (sr_va) {
            sx = (int)(int16_t)mem_rd16(m, sr_va + 0u);
            sy = (int)(int16_t)mem_rd16(m, sr_va + 2u);
            bw = (int)mem_rd16(m, sr_va + 4u);
            bh = (int)mem_rd16(m, sr_va + 6u);
        }
        int dx = 0, dy = 0;
        if (dr_va) {
            dx = (int)(int16_t)mem_rd16(m, dr_va + 0u);
            dy = (int)(int16_t)mem_rd16(m, dr_va + 2u);
        }
        // Clip against source bounds
        if (sx < 0) { bw += sx; dx -= sx; sx = 0; }
        if (sy < 0) { bh += sy; dy -= sy; sy = 0; }
        if (sx + bw > sw) bw = sw - sx;
        if (sy + bh > sh) bh = sh - sy;
        // Clip against destination clip_rect
        int cx0 = (int)(int16_t)mem_rd16(m, dst_va + SF_CLIP_X);
        int cy0 = (int)(int16_t)mem_rd16(m, dst_va + SF_CLIP_Y);
        int cx1 = cx0 + (int)mem_rd16(m, dst_va + SF_CLIP_W);
        int cy1 = cy0 + (int)mem_rd16(m, dst_va + SF_CLIP_H);
        if (cx0 < 0) cx0 = 0;
        if (cy0 < 0) cy0 = 0;
        if (cx1 > dw) cx1 = dw;
        if (cy1 > dh) cy1 = dh;
        if (dx < cx0) { int d = cx0 - dx; sx += d; bw -= d; dx = cx0; }
        if (dy < cy0) { int d = cy0 - dy; sy += d; bh -= d; dy = cy0; }
        if (dx + bw > cx1) bw = cx1 - dx;
        if (dy + bh > cy1) bh = cy1 - dy;

        if (dr_va) {
            mem_wr16(m, dr_va + 0u, (uint16_t)(int16_t)dx);
            mem_wr16(m, dr_va + 2u, (uint16_t)(int16_t)dy);
            mem_wr16(m, dr_va + 4u, (uint16_t)(bw > 0 ? bw : 0));
            mem_wr16(m, dr_va + 6u, (uint16_t)(bh > 0 ? bh : 0));
        }

        if (bw > 0 && bh > 0) {
            uint32_t sflags = mem_rd32(m, src_va + SF_FLAGS);
            uint32_t spf = mem_rd32(m, src_va + SF_FORMAT);
            uint32_t dpf = mem_rd32(m, dst_va + SF_FORMAT);
            uint16_t spitch = mem_rd16(m, src_va + SF_PITCH);
            uint16_t dpitch = mem_rd16(m, dst_va + SF_PITCH);
            uint32_t spx = mem_rd32(m, src_va + SF_PIXELS);
            uint32_t dpx = mem_rd32(m, dst_va + SF_PIXELS);
            int sbypp = m[spf + PF_BYPP];
            int dbypp = m[dpf + PF_BYPP];
            bool use_ckey = (sflags & SDL_SRCCOLORKEY) != 0;
            uint32_t ckey = mem_rd32(m, spf + PF_CKEY);
            bool src_has_amask = mem_rd32(m, spf + PF_AMASK) != 0;
            bool dst_has_amask = mem_rd32(m, dpf + PF_AMASK) != 0;
            bool use_alpha = (sflags & SDL_SRCALPHA) != 0;
            uint8_t surf_alpha = m[spf + PF_ALPHA];

            // Fast path: 32bpp BGRA -> 32bpp BGRA
            if (sbypp == 4 && dbypp == 4 &&
                mem_rd32(m, spf + PF_RMASK) == 0x00FF0000u &&
                mem_rd32(m, dpf + PF_RMASK) == 0x00FF0000u) {
                for (int y = 0; y < bh; y++) {
                    const uint32_t* sr = (const uint32_t*)(m + spx + (size_t)(sy + y) * spitch) + sx;
                    uint32_t* dr = (uint32_t*)(m + dpx + (size_t)(dy + y) * dpitch) + dx;
                    if (!use_ckey && (!use_alpha || (!src_has_amask && surf_alpha == 255))) {
                        memcpy(dr, sr, (size_t)bw * 4u);
                    } else if (use_alpha && src_has_amask) {
                        for (int x = 0; x < bw; x++) {
                            uint32_t sp = sr[x];
                            uint32_t sa = sp >> 24;
                            if (sa == 0) continue;
                            if (sa == 255 && !dst_has_amask) {
                                dr[x] = sp & 0x00FFFFFFu;
                            } else if (sa == 255) {
                                dr[x] = sp;
                            } else {
                                uint32_t dp = dr[x];
                                uint32_t inv = 255u - sa;
                                uint32_t rr = (((sp >> 16) & 0xFFu) * sa + ((dp >> 16) & 0xFFu) * inv) >> 8;
                                uint32_t gg = (((sp >> 8) & 0xFFu) * sa + ((dp >> 8) & 0xFFu) * inv) >> 8;
                                uint32_t bb = ((sp & 0xFFu) * sa + (dp & 0xFFu) * inv) >> 8;
                                uint32_t da = dst_has_amask ? (sa + (((dp >> 24) * inv) >> 8)) : 0u;
                                if (da > 255u) da = 255u;
                                dr[x] = (da << 24) | (rr << 16) | (gg << 8) | bb;
                            }
                        }
                    } else {
                        for (int x = 0; x < bw; x++) {
                            uint32_t sp = sr[x];
                            if (use_ckey && (sp & 0x00FFFFFFu) == (ckey & 0x00FFFFFFu)) continue;
                            if (use_alpha && surf_alpha < 255) {
                                uint32_t dp = dr[x];
                                uint32_t sa = surf_alpha, inv = 255u - sa;
                                uint32_t rr = (((sp >> 16) & 0xFFu) * sa + ((dp >> 16) & 0xFFu) * inv) >> 8;
                                uint32_t gg = (((sp >> 8) & 0xFFu) * sa + ((dp >> 8) & 0xFFu) * inv) >> 8;
                                uint32_t bb = ((sp & 0xFFu) * sa + (dp & 0xFFu) * inv) >> 8;
                                dr[x] = (rr << 16) | (gg << 8) | bb;
                            } else {
                                dr[x] = sp;
                            }
                        }
                    }
                }
            } else {
                // Generic pixel-format blit
                for (int y = 0; y < bh; y++) {
                    const uint8_t* sr = m + spx + (size_t)(sy + y) * spitch;
                    uint8_t* dr = m + dpx + (size_t)(dy + y) * dpitch;
                    for (int x = 0; x < bw; x++) {
                        uint32_t sp = read_px(sr, sx + x, sbypp);
                        if (use_ckey && sp == ckey) continue;
                        uint8_t r, g, b, a;
                        pf_get_rgba(m, spf, sp, &r, &g, &b, &a);
                        uint8_t eff_a = src_has_amask ? a : surf_alpha;
                        if (use_alpha && eff_a == 0) continue;
                        if (use_alpha && eff_a < 255) {
                            uint8_t dr0, dg0, db0, da0;
                            pf_get_rgba(m, dpf, read_px(dr, dx + x, dbypp), &dr0, &dg0, &db0, &da0);
                            uint32_t inv = 255u - eff_a;
                            r = (uint8_t)((r * eff_a + dr0 * inv) >> 8);
                            g = (uint8_t)((g * eff_a + dg0 * inv) >> 8);
                            b = (uint8_t)((b * eff_a + db0 * inv) >> 8);
                        }
                        write_px(dr, dx + x, dbypp, pf_map_rgba(m, dpf, r, g, b, eff_a));
                    }
                }
            }
        }
        ret_cdecl(c, 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_RWFromFile")) {
        const char* path = (const char*)(m + arg_u32(c, 0));
        uint8_t* buf = NULL;
        size_t sz = 0;
        uint32_t gva = 0;
        if (ft_vfs_read_all(p, path, &buf, &sz)) {
            gva = rwops_alloc(p, buf, sz, true);
            if (!gva) free(buf);
        }
        ret_cdecl(c, gva);
        return true;
    }
    if (!strcmp(sym, "SDL_RWFromMem")) {
        uint32_t ptr = arg_u32(c, 0);
        uint32_t sz = arg_u32(c, 1);
        uint32_t gva = rwops_alloc(p, m + ptr, (size_t)sz, false);
        ret_cdecl(c, gva);
        return true;
    }
    if (!strcmp(sym, "SDL_FreeRW")) {
        rwops_free(p, arg_u32(c, 0));
        ret_cdecl(c, 0u);
        return true;
    }
    if (!strcmp(sym, "SDL_LoadBMP_RW")) {
        uint32_t rw_va = arg_u32(c, 0);
        uint32_t freesrc = arg_u32(c, 1);
        FTRWops* rw = rwops_lookup(p, rw_va);
        uint32_t sf = 0;
        if (rw && rw->data && rw->size > 0) {
            sf = decode_image_to_surface(p, rw->data, rw->size);
        }
        if (freesrc && rw) rwops_free(p, rw_va);
        ret_cdecl(c, sf);
        return true;
    }
    if (!strcmp(sym, "SDL_GetMouseState")) {
        uint32_t px = arg_u32(c, 0), py = arg_u32(c, 1);
        if (px) mem_wr32(m, px, (uint32_t)p->mouse_x);
        if (py) mem_wr32(m, py, (uint32_t)p->mouse_y);
        ret_cdecl(c, (uint32_t)p->mouse_buttons);
        return true;
    }
    if (!strcmp(sym, "SDL_PollEvent")) {
        uint32_t ev_va = arg_u32(c, 0);
        FTQueuedEvent ev = {0};
        bool has = false;
        pthread_mutex_lock(&g_ev_lock);
        if (p->ev_count > 0) {
            ev = p->ev_q[p->ev_head];
            p->ev_head = (p->ev_head + 1u) % FT_EV_QUEUE_CAP;
            p->ev_count--;
            has = true;
        }
        pthread_mutex_unlock(&g_ev_lock);
        if (!has) {
            ret_cdecl(c, 0u);
            return true;
        }
        if (ev_va) {
            memset(m + ev_va, 0, 20u); // SDL 1.2 sizeof(SDL_Event) == 20 bytes!
            m[ev_va + 0u] = (uint8_t)ev.type;
            switch (ev.type) {
                case FT_EV_ACTIVE:
                    m[ev_va + 1u] = ev.gain;
                    m[ev_va + 2u] = ev.state;
                    break;
                case FT_EV_KEYDOWN:
                case FT_EV_KEYUP:
                    m[ev_va + 2u] = (ev.type == FT_EV_KEYDOWN) ? 1u : 0u;
                    mem_wr32(m, ev_va + 8u, (uint32_t)ev.sym);
                    mem_wr32(m, ev_va + 12u, (uint32_t)ev.mod);
                    mem_wr16(m, ev_va + 16u, ev.unicode);
                    break;
                case FT_EV_MOUSEMOTION:
                    p->mouse_x = ev.x;
                    p->mouse_y = ev.y;
                    m[ev_va + 2u] = p->mouse_buttons;
                    mem_wr16(m, ev_va + 4u, (uint16_t)ev.x);
                    mem_wr16(m, ev_va + 6u, (uint16_t)ev.y);
                    break;
                case FT_EV_MOUSEBUTTONDOWN:
                    p->mouse_x = ev.x;
                    p->mouse_y = ev.y;
                    if (ev.button == 1) p->mouse_buttons |= 1u;
                    m[ev_va + 2u] = (uint8_t)ev.button;
                    m[ev_va + 3u] = 1u; // SDL_PRESSED
                    mem_wr16(m, ev_va + 4u, (uint16_t)ev.x);
                    mem_wr16(m, ev_va + 6u, (uint16_t)ev.y);
                    break;
                case FT_EV_MOUSEBUTTONUP:
                    p->mouse_x = ev.x;
                    p->mouse_y = ev.y;
                    if (ev.button == 1) p->mouse_buttons &= ~1u;
                    m[ev_va + 2u] = (uint8_t)ev.button;
                    m[ev_va + 3u] = 0u; // SDL_RELEASED
                    mem_wr16(m, ev_va + 4u, (uint16_t)ev.x);
                    mem_wr16(m, ev_va + 6u, (uint16_t)ev.y);
                    break;
                case FT_EV_QUIT:
                    break;
                default:
                    break;
            }
        }
        ret_cdecl(c, 1u);
        return true;
    }

    return false;
}
