#define _GNU_SOURCE
#include "ft_runtime.h"
#include "ft_images.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef FT_ANDROID_APP
#include <android/log.h>
#define W32_LOG(...) __android_log_print(ANDROID_LOG_INFO, "FTWin32", __VA_ARGS__)
#else
#define W32_LOG(...) ((void)0)
#endif

// ---------------- Timing ----------------
static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

uint64_t ft_now_us(FTProcess* p) {
    uint64_t elapsed = monotonic_us() - p->boot_us;
    if (elapsed >= p->paused_us) elapsed -= p->paused_us;
    else elapsed = 0;
    return elapsed + (uint64_t)(p->time_offset_ms > 0 ? p->time_offset_ms * 1000ll : 0);
}

uint32_t ft_now_ms(FTProcess* p) {
    return (uint32_t)(ft_now_us(p) / 1000ull);
}

void ft_set_paused(FTProcess* p, bool paused) {
    if (p->paused == paused) return;
    p->paused = paused;
    if (paused) {
        p->pause_start_us = monotonic_us();
    } else if (p->pause_start_us) {
        p->paused_us += monotonic_us() - p->pause_start_us;
        p->pause_start_us = 0;
    }
    ft_fmod_set_paused(p, paused);
}

// ---------------- Power-of-2 Guest Heap Allocator ----------------
static unsigned size_bucket(uint32_t total) {
    unsigned b = 0;
    uint32_t cap = 32u;
    while (cap < total && b < 26) { cap <<= 1; b++; }
    return b;
}

uint32_t ft_heap_alloc(FTProcess* p, uint32_t bytes, bool zero) {
    if (bytes == 0) bytes = 1;
    uint32_t total = (bytes + 16u + 15u) & ~15u;
    unsigned b = size_bucket(total);
    uint32_t cap = 32u << b;
    uint32_t blk = 0;
    if (p->free_blocks[b]) {
        blk = p->free_blocks[b];
        p->free_blocks[b] = mem_rd32(p->cpu.mem, blk + 8u);
    } else {
        if (p->heap_next + cap >= FT_HEAP_LIMIT) return 0;
        blk = p->heap_next;
        p->heap_next += cap;
    }
    mem_wr32(p->cpu.mem, blk + 0u, 0x46544850u); // 'FTHP'
    mem_wr32(p->cpu.mem, blk + 4u, bytes);
    mem_wr32(p->cpu.mem, blk + 8u, b);
    uint32_t ptr = blk + 16u;
    if (zero) memset(p->cpu.mem + ptr, 0, bytes);
    return ptr;
}

uint32_t ft_heap_size(FTProcess* p, uint32_t ptr) {
    if (ptr < FT_HEAP_START + 16u || ptr >= FT_HEAP_LIMIT) return 0;
    uint32_t blk = ptr - 16u;
    if (mem_rd32(p->cpu.mem, blk) != 0x46544850u) return 0;
    return mem_rd32(p->cpu.mem, blk + 4u);
}

bool ft_heap_free(FTProcess* p, uint32_t ptr) {
    if (!ptr || ptr < FT_HEAP_START + 16u || ptr >= FT_HEAP_LIMIT) return true;
    uint32_t blk = ptr - 16u;
    if (mem_rd32(p->cpu.mem, blk) != 0x46544850u) return true;
    unsigned b = mem_rd32(p->cpu.mem, blk + 8u);
    if (b >= 27) return true;
    mem_wr32(p->cpu.mem, blk + 0u, 0x46524545u);
    mem_wr32(p->cpu.mem, blk + 8u, p->free_blocks[b]);
    p->free_blocks[b] = blk;
    return true;
}

uint32_t ft_heap_realloc(FTProcess* p, uint32_t ptr, uint32_t bytes, bool zero) {
    if (!ptr) return ft_heap_alloc(p, bytes, zero);
    uint32_t old_sz = ft_heap_size(p, ptr);
    uint32_t np = ft_heap_alloc(p, bytes, zero);
    if (!np) return 0;
    uint32_t copy_sz = old_sz < bytes ? old_sz : bytes;
    if (copy_sz) memcpy(p->cpu.mem + np, p->cpu.mem + ptr, copy_sz);
    ft_heap_free(p, ptr);
    return np;
}

// ---------------- Dynamic Thunk Table (GetProcAddress) ----------------
uint32_t ft_register_thunk(FTProcess* p, const char* dll, const char* name) {
    for (uint32_t i = 0; i < p->thunk_count; i++) {
        if (!strcasecmp(p->thunks[i].dll, dll) && !strcmp(p->thunks[i].name, name)) {
            return FT_THUNK_BASE + i * 4u;
        }
    }
    if (p->thunk_count >= FT_MAX_THUNKS) return 0;
    uint32_t idx = p->thunk_count++;
    snprintf(p->thunks[idx].dll, sizeof(p->thunks[idx].dll), "%s", dll);
    snprintf(p->thunks[idx].name, sizeof(p->thunks[idx].name), "%s", name);
    return FT_THUNK_BASE + idx * 4u;
}

bool ft_dispatch_external(FTProcess* p, uint32_t va) {
    if (va >= FT_THUNK_BASE && va < FT_THUNK_BASE + p->thunk_count * 4u && ((va - FT_THUNK_BASE) & 3u) == 0) {
        uint32_t idx = (va - FT_THUNK_BASE) / 4u;
        recomp_import_call(&p->cpu, va, p->thunks[idx].dll, p->thunks[idx].name);
        return true;
    }
    return false;
}

// ---------------- Process Init / Load / Run ----------------
bool ft_process_init(FTProcess* p, uint8_t* arena, const char* assets_dir, const char* save_dir, void* android_asset_mgr) {
    memset(p, 0, sizeof(*p));
    p->cpu.mem = arena;
    p->cpu.esp = FT_STACK_TOP;
    p->cpu.ebp = FT_STACK_TOP;
    p->cpu.fpu_cw = 0x027Fu;
    p->cpu.fpu_tags = 0xFFFFu;
    p->cpu.mxcsr = 0x1F80u;
    p->cpu.teb_self = FT_TEB_VA;
    p->cpu.fs0 = 0xFFFFFFFFu;
    p->heap_next = FT_HEAP_START;
    p->boot_us = monotonic_us();
    p->cursor_visible = true;
    p->current_scene = FT_SCENE_SPLASH;

    if (assets_dir) snprintf(p->assets_dir, sizeof(p->assets_dir), "%s", assets_dir);
    if (save_dir) snprintf(p->save_dir, sizeof(p->save_dir), "%s", save_dir);
    p->android_asset_mgr = android_asset_mgr;

    // Initialize fake Win32 TIB at FT_TEB_VA
    mem_wr32(arena, FT_TEB_VA + 0x00u, 0xFFFFFFFFu); // ExceptionList
    mem_wr32(arena, FT_TEB_VA + 0x04u, FT_STACK_TOP); // StackBase
    mem_wr32(arena, FT_TEB_VA + 0x08u, FT_STACK_BASE); // StackLimit
    mem_wr32(arena, FT_TEB_VA + 0x18u, FT_TEB_VA); // Self
    mem_wr32(arena, FT_TEB_VA + 0x20u, 0x1000u); // PID
    mem_wr32(arena, FT_TEB_VA + 0x24u, 0x1004u); // TID

    ft_vfs_init(p);
    ft_sdl_init(p);
    ft_fmod_init(p);
    return true;
}

bool ft_process_load_image(FTProcess* p, const void* image_data, size_t image_size) {
    if (!image_data || image_size == 0 || image_size > FT_EXE_IMAGE_SIZE) return false;
    memcpy(p->cpu.mem + FT_EXE_IMAGE_BASE, image_data, image_size);
    return true;
}

void ft_call_guest_thiscall(FTProcess* p, uint32_t fn_va, uint32_t this_va) {
    CpuContext saved = p->cpu;
    p->cpu.ecx = this_va;
    p->cpu.esp -= 4u;
    mem_wr32(p->cpu.mem, p->cpu.esp, 0xDEAD0001u); // sentinel retaddr
    recomp_dispatch(&p->cpu, fn_va);
    p->cpu.eax = saved.eax;
    p->cpu.ecx = saved.ecx;
    p->cpu.edx = saved.edx;
    p->cpu.ebx = saved.ebx;
    p->cpu.esp = saved.esp;
    p->cpu.ebp = saved.ebp;
    p->cpu.esi = saved.esi;
    p->cpu.edi = saved.edi;
    p->cpu.eflags = saved.eflags;
    p->cpu.pf_val = saved.pf_val;
}

int ft_process_run(FTProcess* p) {
    p->exit_jb_valid = true;
    if (setjmp(p->exit_jb) != 0) {
        p->exit_jb_valid = false;
        return p->exit_code;
    }
    // Push sentinel return address for WinMainCRTStartup (OEP)
    p->cpu.esp -= 4u;
    mem_wr32(p->cpu.mem, p->cpu.esp, 0xDEAD0000u);
    recomp_dispatch(&p->cpu, FT_EXE_ENTRY);
    p->exit_jb_valid = false;
    p->exited = true;
    return p->exit_code;
}

void ft_process_shutdown(FTProcess* p) {
    for (int i = 0; i < FT_MAX_FILES; i++) {
        if (p->files[i].used && p->files[i].fp) {
            fclose(p->files[i].fp);
            p->files[i].used = false;
            p->files[i].fp = NULL;
        }
    }
    ft_fmod_shutdown(p);
    ft_sdl_shutdown(p);
    ft_vfs_shutdown(p);
}

// ---------------- Stack Helpers for stdcall / cdecl ----------------
static inline uint32_t arg_u32(CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline void ret_stdcall(CpuContext* c, uint32_t nargs, uint32_t retval) {
    c->eax = retval;
    c->esp += 4u + nargs * 4u;
}

static inline void ret_cdecl(CpuContext* c, uint32_t retval) {
    c->eax = retval;
    c->esp += 4u;
}

static const char* guest_cstr(CpuContext* c, uint32_t va) {
    if (!va) return NULL;
    return (const char*)(c->mem + va);
}

// ---------------- File Handle Helpers ----------------
#define FT_FILE_HANDLE_BASE 0x00001000u

static uint32_t alloc_file_handle(FTProcess* p, FILE* fp, const char* path, bool writable) {
    for (int i = 0; i < FT_MAX_FILES; i++) {
        if (!p->files[i].used) {
            p->files[i].used = true;
            p->files[i].fp = fp;
            p->files[i].writable = writable;
            snprintf(p->files[i].path, sizeof(p->files[i].path), "%s", path ? path : "");
            return FT_FILE_HANDLE_BASE + (uint32_t)i;
        }
    }
    return 0xFFFFFFFFu;
}

static FTFileHandle* get_file_handle(FTProcess* p, uint32_t h) {
    if (h < FT_FILE_HANDLE_BASE || h >= FT_FILE_HANDLE_BASE + FT_MAX_FILES) return NULL;
    FTFileHandle* fh = &p->files[h - FT_FILE_HANDLE_BASE];
    return fh->used ? fh : NULL;
}

// Unix seconds -> Windows FILETIME (100-ns intervals since 1601-01-01)
static uint64_t unix_to_filetime(time_t sec, long nsec) {
    return ((uint64_t)sec + 11644473600ull) * 10000000ull + (uint64_t)(nsec / 100);
}

// ---------------- Win32 / USER32 / SHELL32 / WININET Dispatcher ----------------
bool ft_win32_call(FTProcess* p, const char* dll, const char* sym) {
    CpuContext* c = &p->cpu;

    if (strcasecmp(dll, "KERNEL32.dll") == 0) {
        // ---- Memory / Heap ----
        if (!strcmp(sym, "GetProcessHeap")) { ret_stdcall(c, 0, 0x00010001u); return true; }
        if (!strcmp(sym, "HeapCreate")) { ret_stdcall(c, 3, 0x00010002u); return true; }
        if (!strcmp(sym, "HeapDestroy")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "HeapAlloc")) {
            uint32_t flags = arg_u32(c, 1), sz = arg_u32(c, 2);
            ret_stdcall(c, 3, ft_heap_alloc(p, sz, (flags & 8u) != 0));
            return true;
        }
        if (!strcmp(sym, "HeapReAlloc")) {
            uint32_t flags = arg_u32(c, 1), ptr = arg_u32(c, 2), sz = arg_u32(c, 3);
            ret_stdcall(c, 4, ft_heap_realloc(p, ptr, sz, (flags & 8u) != 0));
            return true;
        }
        if (!strcmp(sym, "HeapFree")) {
            uint32_t ptr = arg_u32(c, 2);
            ret_stdcall(c, 3, ft_heap_free(p, ptr) ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "HeapSize")) {
            uint32_t ptr = arg_u32(c, 2);
            ret_stdcall(c, 3, ft_heap_size(p, ptr));
            return true;
        }
        if (!strcmp(sym, "VirtualAlloc")) {
            uint32_t addr = arg_u32(c, 0), sz = arg_u32(c, 1);
            if (addr && addr >= FT_HEAP_START && addr < FT_HEAP_LIMIT) {
                ret_stdcall(c, 4, addr);
            } else {
                ret_stdcall(c, 4, ft_heap_alloc(p, sz ? sz : 4096u, true));
            }
            return true;
        }
        if (!strcmp(sym, "VirtualFree")) {
            uint32_t addr = arg_u32(c, 0), free_type = arg_u32(c, 2);
            if (free_type & 0x8000u) ft_heap_free(p, addr);
            ret_stdcall(c, 3, 1u);
            return true;
        }

        // ---- File I/O ----
        if (!strcmp(sym, "CreateFileA")) {
            const char* path = guest_cstr(c, arg_u32(c, 0));
            uint32_t access = arg_u32(c, 1);
            uint32_t disp = arg_u32(c, 4);
            bool want_write = (access & 0x40000000u) != 0; // GENERIC_WRITE
            FILE* fp = NULL;
            if (want_write) {
                bool create_always = (disp == 2u /*CREATE_ALWAYS*/ || disp == 1u /*CREATE_NEW*/ || disp == 5u /*TRUNCATE*/);
                fp = ft_vfs_open_write(p, path, create_always, false);
            } else {
                fp = ft_vfs_open_read(p, path, NULL);
            }
            if (!fp) {
                c->last_error = 2u; // ERROR_FILE_NOT_FOUND
                ret_stdcall(c, 7, 0xFFFFFFFFu);
                return true;
            }
            c->last_error = 0;
            ret_stdcall(c, 7, alloc_file_handle(p, fp, path, want_write));
            return true;
        }
        if (!strcmp(sym, "ReadFile")) {
            uint32_t h = arg_u32(c, 0), buf = arg_u32(c, 1), want = arg_u32(c, 2), out_rd = arg_u32(c, 3);
            FTFileHandle* fh = get_file_handle(p, h);
            if (!fh || !fh->fp) { c->last_error = 6u; ret_stdcall(c, 5, 0u); return true; }
            size_t got = want ? fread(c->mem + buf, 1, want, fh->fp) : 0;
            if (out_rd) mem_wr32(c->mem, out_rd, (uint32_t)got);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "WriteFile")) {
            uint32_t h = arg_u32(c, 0), buf = arg_u32(c, 1), want = arg_u32(c, 2), out_wr = arg_u32(c, 3);
            if (h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) { // stdout/stderr
                if (want) fwrite(c->mem + buf, 1, want, stderr);
                if (out_wr) mem_wr32(c->mem, out_wr, want);
                ret_stdcall(c, 5, 1u);
                return true;
            }
            FTFileHandle* fh = get_file_handle(p, h);
            if (!fh || !fh->fp) { c->last_error = 6u; ret_stdcall(c, 5, 0u); return true; }
            size_t wrote = want ? fwrite(c->mem + buf, 1, want, fh->fp) : 0;
            if (out_wr) mem_wr32(c->mem, out_wr, (uint32_t)wrote);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "SetFilePointer")) {
            uint32_t h = arg_u32(c, 0), dist = arg_u32(c, 1), dist_hi = arg_u32(c, 2), method = arg_u32(c, 3);
            FTFileHandle* fh = get_file_handle(p, h);
            if (!fh || !fh->fp) { c->last_error = 6u; ret_stdcall(c, 4, 0xFFFFFFFFu); return true; }
            int whence = (method == 1u) ? SEEK_CUR : (method == 2u ? SEEK_END : SEEK_SET);
            if (fseek(fh->fp, (long)(int32_t)dist, whence) != 0) {
                ret_stdcall(c, 4, 0xFFFFFFFFu);
                return true;
            }
            long pos = ftell(fh->fp);
            if (dist_hi) mem_wr32(c->mem, dist_hi, 0u);
            ret_stdcall(c, 4, (uint32_t)pos);
            return true;
        }
        if (!strcmp(sym, "SetEndOfFile")) {
            uint32_t h = arg_u32(c, 0);
            FTFileHandle* fh = get_file_handle(p, h);
            if (fh && fh->fp) {
                fflush(fh->fp);
                long pos = ftell(fh->fp);
                int fd = fileno(fh->fp);
                if (fd >= 0 && pos >= 0) (void)ftruncate(fd, (off_t)pos);
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "FlushFileBuffers")) {
            FTFileHandle* fh = get_file_handle(p, arg_u32(c, 0));
            if (fh && fh->fp) fflush(fh->fp);
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "CloseHandle")) {
            uint32_t h = arg_u32(c, 0);
            FTFileHandle* fh = get_file_handle(p, h);
            if (fh) {
                if (fh->fp) fclose(fh->fp);
                fh->used = false;
                fh->fp = NULL;
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetFileType")) {
            uint32_t h = arg_u32(c, 0);
            if (h == 0xFFFFFFF6u || h == 0xFFFFFFF5u || h == 0xFFFFFFF4u) ret_stdcall(c, 1, 2u); // FILE_TYPE_CHAR
            else ret_stdcall(c, 1, 1u); // FILE_TYPE_DISK
            return true;
        }
        if (!strcmp(sym, "GetFileAttributesA")) {
            const char* path = guest_cstr(c, arg_u32(c, 0));
            bool is_dir = false;
            if (!ft_vfs_exists(p, path, &is_dir)) {
                c->last_error = 2u;
                ret_stdcall(c, 1, 0xFFFFFFFFu);
                return true;
            }
            ret_stdcall(c, 1, is_dir ? 0x10u : 0x80u);
            return true;
        }
        if (!strcmp(sym, "CreateDirectoryA")) {
            ft_vfs_mkdir(p, guest_cstr(c, arg_u32(c, 0)));
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "DeleteFileA")) {
            bool ok = ft_vfs_delete(p, guest_cstr(c, arg_u32(c, 0)));
            ret_stdcall(c, 1, ok ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "MoveFileA")) {
            bool ok = ft_vfs_move(p, guest_cstr(c, arg_u32(c, 0)), guest_cstr(c, arg_u32(c, 1)));
            ret_stdcall(c, 2, ok ? 1u : 0u);
            return true;
        }
        if (!strcmp(sym, "SetFileTime")) {
            ret_stdcall(c, 4, 1u);
            return true;
        }
        if (!strcmp(sym, "GetCurrentDirectoryA")) {
            uint32_t cap = arg_u32(c, 0), buf = arg_u32(c, 1);
            const char* cwd = "C:\\FishTycoon";
            uint32_t len = (uint32_t)strlen(cwd);
            if (buf && cap > len) memcpy(c->mem + buf, cwd, len + 1);
            ret_stdcall(c, 2, len);
            return true;
        }

        // ---- Real-Time Clock & Performance Timers (Critical for Fish Tycoon!) ----
        if (!strcmp(sym, "GetSystemTimeAsFileTime")) {
            uint32_t out_ft = arg_u32(c, 0);
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            if (p->headless_fast && p->time_offset_ms > 0) {
                ts.tv_sec += (time_t)(p->time_offset_ms / 1000);
            }
            uint64_t ft = unix_to_filetime(ts.tv_sec, ts.tv_nsec);
            if (out_ft) {
                mem_wr32(c->mem, out_ft + 0u, (uint32_t)(ft & 0xFFFFFFFFu));
                mem_wr32(c->mem, out_ft + 4u, (uint32_t)(ft >> 32));
            }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "SystemTimeToFileTime")) {
            uint32_t st_va = arg_u32(c, 0), ft_va = arg_u32(c, 1);
            struct tm t = {0};
            t.tm_year = (int)mem_rd16(c->mem, st_va + 0u) - 1900;
            t.tm_mon  = (int)mem_rd16(c->mem, st_va + 2u) - 1;
            t.tm_mday = (int)mem_rd16(c->mem, st_va + 6u);
            t.tm_hour = (int)mem_rd16(c->mem, st_va + 8u);
            t.tm_min  = (int)mem_rd16(c->mem, st_va + 10u);
            t.tm_sec  = (int)mem_rd16(c->mem, st_va + 12u);
            uint16_t ms = mem_rd16(c->mem, st_va + 14u);
            time_t secs = timegm(&t);
            uint64_t ft = unix_to_filetime(secs, (long)ms * 1000000L);
            if (ft_va) {
                mem_wr32(c->mem, ft_va + 0u, (uint32_t)(ft & 0xFFFFFFFFu));
                mem_wr32(c->mem, ft_va + 4u, (uint32_t)(ft >> 32));
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "LocalFileTimeToFileTime")) {
            uint32_t in_va = arg_u32(c, 0), out_va = arg_u32(c, 1);
            if (in_va && out_va) {
                mem_wr32(c->mem, out_va + 0u, mem_rd32(c->mem, in_va + 0u));
                mem_wr32(c->mem, out_va + 4u, mem_rd32(c->mem, in_va + 4u));
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "GetTimeZoneInformation")) {
            uint32_t tz_va = arg_u32(c, 0);
            if (tz_va) {
                memset(c->mem + tz_va, 0, 172u);
                time_t now = time(NULL);
                struct tm lt;
                localtime_r(&now, &lt);
                int32_t bias_min = (int32_t)(-lt.tm_gmtoff / 60);
                mem_wr32(c->mem, tz_va + 0u, (uint32_t)bias_min);
            }
            ret_stdcall(c, 1, 1u); // TIME_ZONE_ID_STANDARD
            return true;
        }
        if (!strcmp(sym, "GetTickCount")) { ret_stdcall(c, 0, ft_now_ms(p)); return true; }
        if (!strcmp(sym, "QueryPerformanceCounter")) {
            uint32_t out = arg_u32(c, 0);
            uint64_t us = ft_now_us(p);
            if (out) {
                mem_wr32(c->mem, out + 0u, (uint32_t)(us & 0xFFFFFFFFu));
                mem_wr32(c->mem, out + 4u, (uint32_t)(us >> 32));
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "Sleep")) {
            uint32_t ms = arg_u32(c, 0);
            if (!p->headless_fast && ms > 0) usleep(ms * 1000u);
            ret_stdcall(c, 1, 0u);
            return true;
        }

        // ---- Sync / Thread / TLS / Process / Module ----
        if (!strcmp(sym, "InitializeCriticalSection") || !strcmp(sym, "EnterCriticalSection") ||
            !strcmp(sym, "LeaveCriticalSection") || !strcmp(sym, "DeleteCriticalSection")) {
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "InitializeCriticalSectionAndSpinCount")) {
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "InterlockedIncrement")) {
            uint32_t va = arg_u32(c, 0);
            int32_t v = (int32_t)mem_rd32(c->mem, va) + 1;
            mem_wr32(c->mem, va, (uint32_t)v);
            ret_stdcall(c, 1, (uint32_t)v);
            return true;
        }
        if (!strcmp(sym, "InterlockedDecrement")) {
            uint32_t va = arg_u32(c, 0);
            int32_t v = (int32_t)mem_rd32(c->mem, va) - 1;
            mem_wr32(c->mem, va, (uint32_t)v);
            ret_stdcall(c, 1, (uint32_t)v);
            return true;
        }
        if (!strcmp(sym, "CreateMutexA")) {
            c->last_error = 0u; // Not ERROR_ALREADY_EXISTS
            ret_stdcall(c, 3, 0x00020001u);
            return true;
        }
        if (!strcmp(sym, "TlsAlloc")) {
            uint32_t slot = 0xFFFFFFFFu;
            for (uint32_t i = 0; i < FT_MAX_TLS; i++) {
                if (!p->tls_used[i]) { p->tls_used[i] = true; p->tls_values[i] = 0; slot = i; break; }
            }
            ret_stdcall(c, 0, slot);
            return true;
        }
        if (!strcmp(sym, "TlsFree")) {
            uint32_t slot = arg_u32(c, 0);
            if (slot < FT_MAX_TLS) p->tls_used[slot] = false;
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "TlsGetValue")) {
            uint32_t slot = arg_u32(c, 0);
            c->last_error = 0;
            ret_stdcall(c, 1, (slot < FT_MAX_TLS) ? p->tls_values[slot] : 0u);
            return true;
        }
        if (!strcmp(sym, "TlsSetValue")) {
            uint32_t slot = arg_u32(c, 0), val = arg_u32(c, 1);
            if (slot < FT_MAX_TLS) p->tls_values[slot] = val;
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "GetLastError")) { ret_stdcall(c, 0, c->last_error); return true; }
        if (!strcmp(sym, "SetLastError")) { c->last_error = arg_u32(c, 0); ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "GetCurrentProcessId")) { ret_stdcall(c, 0, 0x1000u); return true; }
        if (!strcmp(sym, "GetCurrentThreadId")) { ret_stdcall(c, 0, 0x1004u); return true; }
        if (!strcmp(sym, "GetCurrentProcess")) { ret_stdcall(c, 0, 0xFFFFFFFFu); return true; }
        if (!strcmp(sym, "IsDebuggerPresent")) { ret_stdcall(c, 0, 0u); return true; }
        if (!strcmp(sym, "SetUnhandledExceptionFilter")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "UnhandledExceptionFilter")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "ExitProcess") || !strcmp(sym, "TerminateProcess")) {
            uint32_t code = !strcmp(sym, "ExitProcess") ? arg_u32(c, 0) : arg_u32(c, 1);
            p->exit_code = (int)code;
            p->exited = true;
            if (p->exit_jb_valid) longjmp(p->exit_jb, 1);
            ret_stdcall(c, !strcmp(sym, "ExitProcess") ? 1 : 2, 0u);
            return true;
        }
        if (!strcmp(sym, "GetModuleHandleA")) {
            const char* name = guest_cstr(c, arg_u32(c, 0));
            if (!name || !name[0] || strcasecmp(name, "Fish Tycoon.exe") == 0) {
                ret_stdcall(c, 1, FT_EXE_IMAGE_BASE);
            } else {
                ret_stdcall(c, 1, 0x70000000u);
            }
            return true;
        }
        if (!strcmp(sym, "LoadLibraryA")) {
            const char* name = guest_cstr(c, arg_u32(c, 0));
            if (name && strcasecmp(name, "kernel32.dll") == 0) ret_stdcall(c, 1, 0x70000001u);
            else if (name && strcasecmp(name, "user32.dll") == 0) ret_stdcall(c, 1, 0x70000002u);
            else ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetProcAddress")) {
            uint32_t hmod = arg_u32(c, 0);
            uint32_t name_va = arg_u32(c, 1);
            if (name_va < 0x10000u) { ret_stdcall(c, 2, 0u); return true; }
            const char* fn = guest_cstr(c, name_va);
            if (fn && (!strcmp(fn, "InitializeCriticalSectionAndSpinCount") ||
                       !strcmp(fn, "IsProcessorFeaturePresent"))) {
                ret_stdcall(c, 2, ft_register_thunk(p, "KERNEL32.dll", fn));
                return true;
            }
            (void)hmod;
            ret_stdcall(c, 2, 0u);
            return true;
        }
        if (!strcmp(sym, "IsProcessorFeaturePresent")) {
            uint32_t feat = arg_u32(c, 0);
            ret_stdcall(c, 1, (feat == 6u || feat == 10u) ? 1u : 0u); // SSE/SSE2
            return true;
        }
        if (!strcmp(sym, "GetModuleFileNameA")) {
            uint32_t buf = arg_u32(c, 1), cap = arg_u32(c, 2);
            const char* exe = "C:\\FishTycoon\\Fish Tycoon.exe";
            uint32_t len = (uint32_t)strlen(exe);
            if (buf && cap > 0) {
                uint32_t n = len < cap - 1 ? len : cap - 1;
                memcpy(c->mem + buf, exe, n);
                c->mem[buf + n] = 0;
                len = n;
            }
            ret_stdcall(c, 3, len);
            return true;
        }
        if (!strcmp(sym, "GetCommandLineA")) {
            static uint32_t cmd_va = 0;
            if (!cmd_va) {
                const char* cmd = "\"C:\\FishTycoon\\Fish Tycoon.exe\"";
                cmd_va = ft_heap_alloc(p, (uint32_t)strlen(cmd) + 1, true);
                memcpy(c->mem + cmd_va, cmd, strlen(cmd) + 1);
            }
            ret_stdcall(c, 0, cmd_va);
            return true;
        }
        if (!strcmp(sym, "GetStartupInfoA")) {
            uint32_t si = arg_u32(c, 0);
            if (si) { memset(c->mem + si, 0, 68u); mem_wr32(c->mem, si, 68u); }
            ret_stdcall(c, 1, 0u);
            return true;
        }
        if (!strcmp(sym, "GetVersionExA")) {
            uint32_t vi = arg_u32(c, 0);
            if (vi) {
                mem_wr32(c->mem, vi + 4u, 5u);  // WinXP (5.1)
                mem_wr32(c->mem, vi + 8u, 1u);
                mem_wr32(c->mem, vi + 12u, 2600u);
                mem_wr32(c->mem, vi + 16u, 2u); // VER_PLATFORM_WIN32_NT
            }
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "GetEnvironmentStrings")) {
            uint32_t va = ft_heap_alloc(p, 16u, true);
            memcpy(c->mem + va, "A=1\0\0", 5);
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "GetEnvironmentStringsW")) {
            uint32_t va = ft_heap_alloc(p, 32u, true);
            uint16_t env[] = {'A', '=', '1', 0, 0};
            memcpy(c->mem + va, env, sizeof(env));
            ret_stdcall(c, 0, va);
            return true;
        }
        if (!strcmp(sym, "FreeEnvironmentStringsA") || !strcmp(sym, "FreeEnvironmentStringsW")) {
            ft_heap_free(p, arg_u32(c, 0));
            ret_stdcall(c, 1, 1u);
            return true;
        }
        if (!strcmp(sym, "SetEnvironmentVariableA")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "SetHandleCount")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "GetStdHandle")) { ret_stdcall(c, 1, arg_u32(c, 0)); return true; }
        if (!strcmp(sym, "SetStdHandle")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "GetConsoleCP") || !strcmp(sym, "GetConsoleOutputCP") ||
            !strcmp(sym, "GetACP") || !strcmp(sym, "GetOEMCP")) {
            ret_stdcall(c, 0, 1252u);
            return true;
        }
        if (!strcmp(sym, "GetConsoleMode")) { ret_stdcall(c, 2, 0u); return true; }
        if (!strcmp(sym, "WriteConsoleA") || !strcmp(sym, "WriteConsoleW")) {
            uint32_t cnt = arg_u32(c, 2), out = arg_u32(c, 3);
            if (out) mem_wr32(c->mem, out, cnt);
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "IsValidCodePage")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "GetCPInfo")) {
            uint32_t out = arg_u32(c, 1);
            if (out) {
                memset(c->mem + out, 0, 20u);
                mem_wr32(c->mem, out + 0u, 1u); // MaxCharSize = 1
                c->mem[out + 4u] = '?';
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "MultiByteToWideChar")) {
            uint32_t src_va = arg_u32(c, 2);
            int32_t src_len = (int32_t)arg_u32(c, 3);
            uint32_t dst_va = arg_u32(c, 4);
            int32_t dst_cap = (int32_t)arg_u32(c, 5);
            const uint8_t* src = c->mem + src_va;
            int32_t n = (src_len < 0) ? (int32_t)strlen((const char*)src) + 1 : src_len;
            if (dst_cap == 0 || !dst_va) { ret_stdcall(c, 6, (uint32_t)n); return true; }
            int32_t copy = n < dst_cap ? n : dst_cap;
            for (int32_t i = 0; i < copy; i++) mem_wr16(c->mem, dst_va + (uint32_t)i * 2u, src[i]);
            ret_stdcall(c, 6, (uint32_t)copy);
            return true;
        }
        if (!strcmp(sym, "WideCharToMultiByte")) {
            uint32_t src_va = arg_u32(c, 2);
            int32_t src_len = (int32_t)arg_u32(c, 3);
            uint32_t dst_va = arg_u32(c, 4);
            int32_t dst_cap = (int32_t)arg_u32(c, 5);
            int32_t n = src_len;
            if (n < 0) {
                n = 0;
                while (mem_rd16(c->mem, src_va + (uint32_t)n * 2u) != 0) n++;
                n++;
            }
            if (dst_cap == 0 || !dst_va) { ret_stdcall(c, 8, (uint32_t)n); return true; }
            int32_t copy = n < dst_cap ? n : dst_cap;
            for (int32_t i = 0; i < copy; i++) {
                uint16_t ch = mem_rd16(c->mem, src_va + (uint32_t)i * 2u);
                c->mem[dst_va + (uint32_t)i] = (ch < 256u) ? (uint8_t)ch : (uint8_t)'?';
            }
            ret_stdcall(c, 8, (uint32_t)copy);
            return true;
        }
        if (!strcmp(sym, "GetStringTypeW")) {
            uint32_t info = arg_u32(c, 0), src = arg_u32(c, 1);
            int32_t cnt = (int32_t)arg_u32(c, 2);
            uint32_t out = arg_u32(c, 3);
            if (cnt < 0) { cnt = 0; while (mem_rd16(c->mem, src + (uint32_t)cnt * 2u)) cnt++; cnt++; }
            for (int32_t i = 0; i < cnt; i++) {
                uint16_t ch = mem_rd16(c->mem, src + (uint32_t)i * 2u);
                uint16_t t = 0;
                if (info == 1u && ch < 256u) {
                    int cc = (int)ch;
                    if (isupper(cc)) t |= 0x0001u;
                    if (islower(cc)) t |= 0x0002u;
                    if (isdigit(cc)) t |= 0x0004u;
                    if (isspace(cc)) t |= 0x0008u;
                    if (ispunct(cc)) t |= 0x0010u;
                    if (iscntrl(cc)) t |= 0x0020u;
                    if (cc == ' ' || cc == '\t') t |= 0x0040u;
                    if (isxdigit(cc)) t |= 0x0080u;
                    if (isalpha(cc)) t |= 0x0100u;
                }
                mem_wr16(c->mem, out + (uint32_t)i * 2u, t);
            }
            ret_stdcall(c, 4, 1u);
            return true;
        }
        if (!strcmp(sym, "GetStringTypeA")) {
            uint32_t info = arg_u32(c, 1), src = arg_u32(c, 2);
            int32_t cnt = (int32_t)arg_u32(c, 3);
            uint32_t out = arg_u32(c, 4);
            if (cnt < 0) cnt = (int32_t)strlen((const char*)(c->mem + src)) + 1;
            for (int32_t i = 0; i < cnt; i++) {
                int cc = c->mem[src + (uint32_t)i];
                uint16_t t = 0;
                if (info == 1u) {
                    if (isupper(cc)) t |= 0x0001u;
                    if (islower(cc)) t |= 0x0002u;
                    if (isdigit(cc)) t |= 0x0004u;
                    if (isspace(cc)) t |= 0x0008u;
                    if (ispunct(cc)) t |= 0x0010u;
                    if (iscntrl(cc)) t |= 0x0020u;
                    if (cc == ' ' || cc == '\t') t |= 0x0040u;
                    if (isxdigit(cc)) t |= 0x0080u;
                    if (isalpha(cc)) t |= 0x0100u;
                }
                mem_wr16(c->mem, out + (uint32_t)i * 2u, t);
            }
            ret_stdcall(c, 5, 1u);
            return true;
        }
        if (!strcmp(sym, "LCMapStringA") || !strcmp(sym, "LCMapStringW")) {
            bool wide = !strcmp(sym, "LCMapStringW");
            uint32_t flags = arg_u32(c, 1), src = arg_u32(c, 2);
            int32_t srclen = (int32_t)arg_u32(c, 3);
            uint32_t dst = arg_u32(c, 4);
            int32_t dstcap = (int32_t)arg_u32(c, 5);
            int32_t n = srclen;
            if (n < 0) {
                if (wide) { n = 0; while (mem_rd16(c->mem, src + (uint32_t)n * 2u)) n++; n++; }
                else n = (int32_t)strlen((const char*)(c->mem + src)) + 1;
            }
            if (dstcap == 0 || !dst) { ret_stdcall(c, 6, (uint32_t)n); return true; }
            int32_t copy = n < dstcap ? n : dstcap;
            for (int32_t i = 0; i < copy; i++) {
                uint16_t ch = wide ? mem_rd16(c->mem, src + (uint32_t)i * 2u) : c->mem[src + (uint32_t)i];
                if (ch < 128u) {
                    if (flags & 0x0100u) ch = (uint16_t)tolower((int)ch);
                    else if (flags & 0x0200u) ch = (uint16_t)toupper((int)ch);
                }
                if (wide) mem_wr16(c->mem, dst + (uint32_t)i * 2u, ch);
                else c->mem[dst + (uint32_t)i] = (uint8_t)ch;
            }
            ret_stdcall(c, 6, (uint32_t)copy);
            return true;
        }
        if (!strcmp(sym, "CompareStringA") || !strcmp(sym, "CompareStringW")) {
            bool wide = !strcmp(sym, "CompareStringW");
            uint32_t flags = arg_u32(c, 1);
            uint32_t s1 = arg_u32(c, 2); int32_t l1 = (int32_t)arg_u32(c, 3);
            uint32_t s2 = arg_u32(c, 4); int32_t l2 = (int32_t)arg_u32(c, 5);
            bool nocase = (flags & 1u) != 0;
            int32_t i = 0;
            int cmp = 0;
            while (true) {
                bool e1 = (l1 >= 0) ? (i >= l1) : (wide ? mem_rd16(c->mem, s1 + (uint32_t)i * 2u) == 0 : c->mem[s1 + (uint32_t)i] == 0);
                bool e2 = (l2 >= 0) ? (i >= l2) : (wide ? mem_rd16(c->mem, s2 + (uint32_t)i * 2u) == 0 : c->mem[s2 + (uint32_t)i] == 0);
                if (e1 && e2) break;
                if (e1) { cmp = -1; break; }
                if (e2) { cmp = 1; break; }
                int c1 = wide ? mem_rd16(c->mem, s1 + (uint32_t)i * 2u) : c->mem[s1 + (uint32_t)i];
                int c2 = wide ? mem_rd16(c->mem, s2 + (uint32_t)i * 2u) : c->mem[s2 + (uint32_t)i];
                if (nocase && c1 < 128 && c2 < 128) { c1 = tolower(c1); c2 = tolower(c2); }
                if (c1 != c2) { cmp = (c1 < c2) ? -1 : 1; break; }
                i++;
            }
            ret_stdcall(c, 6, cmp < 0 ? 1u : (cmp > 0 ? 3u : 2u)); // CSTR_LESS_THAN=1, EQUAL=2, GREATER=3
            return true;
        }
        if (!strcmp(sym, "GetLocaleInfoA")) {
            uint32_t dst = arg_u32(c, 2), cap = arg_u32(c, 3);
            const char* val = "1252";
            uint32_t len = (uint32_t)strlen(val) + 1;
            if (dst && cap >= len) memcpy(c->mem + dst, val, len);
            ret_stdcall(c, 4, len);
            return true;
        }
        if (!strcmp(sym, "RtlUnwind") || !strcmp(sym, "RaiseException")) {
            if (!strcmp(sym, "RaiseException")) {
                recomp_unimplemented(c, arg_u32(c, 0), "guest RaiseException");
            }
            ret_stdcall(c, 4, 0u);
            return true;
        }
    }

    if (strcasecmp(dll, "USER32.dll") == 0) {
        if (!strcmp(sym, "GetDesktopWindow")) { ret_stdcall(c, 0, 0x00030001u); return true; }
        if (!strcmp(sym, "GetActiveWindow")) { ret_stdcall(c, 0, 0x00030002u); return true; }
        if (!strcmp(sym, "GetWindowRect")) {
            uint32_t rc = arg_u32(c, 1);
            if (rc) {
                mem_wr32(c->mem, rc + 0u, 0u);
                mem_wr32(c->mem, rc + 4u, 0u);
                mem_wr32(c->mem, rc + 8u, 1024u);
                mem_wr32(c->mem, rc + 12u, 768u);
            }
            ret_stdcall(c, 2, 1u);
            return true;
        }
        if (!strcmp(sym, "IsIconic")) { ret_stdcall(c, 1, 0u); return true; }
        if (!strcmp(sym, "ShowWindow")) { ret_stdcall(c, 2, 1u); return true; }
        if (!strcmp(sym, "SetForegroundWindow")) { ret_stdcall(c, 1, 1u); return true; }
        if (!strcmp(sym, "MessageBoxA")) {
            const char* text = guest_cstr(c, arg_u32(c, 1));
            const char* cap = guest_cstr(c, arg_u32(c, 2));
            fprintf(stderr, "[FTRecomp] MessageBoxA [%s]: %s\n", cap ? cap : "", text ? text : "");
            W32_LOG("MessageBoxA [%s]: %s", cap ? cap : "", text ? text : "");
            if (text && text[0]) snprintf(p->last_error, sizeof(p->last_error), "%s", text);
            ret_stdcall(c, 4, 1u); // IDOK
            return true;
        }
        if (!strcmp(sym, "wsprintfA")) {
            // cdecl variadic!
            uint32_t dst_va = arg_u32(c, 0);
            const char* fmt = guest_cstr(c, arg_u32(c, 1));
            char out[2048];
            size_t oi = 0;
            uint32_t aidx = 2;
            for (const char* s = fmt; s && *s && oi + 1 < sizeof(out); s++) {
                if (*s != '%') { out[oi++] = *s; continue; }
                s++;
                if (*s == '%') { out[oi++] = '%'; continue; }
                char spec[32];
                size_t si = 0;
                spec[si++] = '%';
                while (*s && (strchr("-+ #0123456789.lh", *s) != NULL) && si + 2 < sizeof(spec)) {
                    spec[si++] = *s++;
                }
                if (!*s) break;
                char conv = *s;
                spec[si++] = conv;
                spec[si] = '\0';
                uint32_t v = arg_u32(c, aidx++);
                int n = 0;
                if (conv == 's') {
                    const char* sv = guest_cstr(c, v);
                    n = snprintf(out + oi, sizeof(out) - oi, spec, sv ? sv : "");
                } else if (conv == 'c') {
                    n = snprintf(out + oi, sizeof(out) - oi, spec, (int)(v & 0xFFu));
                } else {
                    n = snprintf(out + oi, sizeof(out) - oi, spec, v);
                }
                if (n > 0) oi += (size_t)n;
                if (oi >= sizeof(out)) oi = sizeof(out) - 1;
            }
            out[oi] = '\0';
            if (dst_va) memcpy(c->mem + dst_va, out, oi + 1);
            ret_cdecl(c, (uint32_t)oi);
            return true;
        }
    }

    if (strcasecmp(dll, "SHELL32.dll") == 0) {
        if (!strcmp(sym, "SHGetSpecialFolderPathA")) {
            uint32_t out_va = arg_u32(c, 1);
            if (out_va) {
                snprintf((char*)(c->mem + out_va), 260, "%s", p->save_dir);
            }
            ret_stdcall(c, 4, 1u);
            return true;
        }
        if (!strcmp(sym, "ShellExecuteA")) {
            const char* url = guest_cstr(c, arg_u32(c, 2));
            W32_LOG("ShellExecuteA ignored: %s", url ? url : "");
            ret_stdcall(c, 6, 33u); // >32 means success
            return true;
        }
    }

    if (strcasecmp(dll, "WININET.dll") == 0) {
        // Defunct 2005 global stats server (ldwsoftware.com/scoresV2.php) — fail cleanly without blocking
        c->last_error = 12029u; // ERROR_INTERNET_CANNOT_CONNECT
        if (!strcmp(sym, "InternetOpenA")) { ret_stdcall(c, 5, 0u); return true; }
        if (!strcmp(sym, "InternetConnectA")) { ret_stdcall(c, 8, 0u); return true; }
        if (!strcmp(sym, "HttpOpenRequestA")) { ret_stdcall(c, 8, 0u); return true; }
        if (!strcmp(sym, "HttpSendRequestA")) { ret_stdcall(c, 5, 0u); return true; }
        if (!strcmp(sym, "InternetReadFile")) {
            uint32_t out = arg_u32(c, 3);
            if (out) mem_wr32(c->mem, out, 0u);
            ret_stdcall(c, 4, 0u);
            return true;
        }
        if (!strcmp(sym, "InternetCloseHandle")) { ret_stdcall(c, 1, 1u); return true; }
    }

    return false;
}
