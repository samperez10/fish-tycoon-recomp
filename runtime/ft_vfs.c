#define _GNU_SOURCE
#include "ft_runtime.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef FT_ANDROID_APP
#include <android/asset_manager.h>
#include <android/log.h>
#define VFS_LOG(...) __android_log_print(ANDROID_LOG_INFO, "FTVfs", __VA_ARGS__)
#else
#define VFS_LOG(...) ((void)0)
#endif

static void vfs_mkdir_p(const char* path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char* s = tmp + 1; *s; s++) {
        if (*s == '/') {
            *s = '\0';
            mkdir(tmp, 0755);
            *s = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void str_to_lower(const char* src, char* dst, size_t cap) {
    size_t i = 0;
    for (; src[i] && i + 1 < cap; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

// ---------------- Portable In-Memory FILE* Wrapper ----------------
typedef struct {
    uint8_t* buf;
    size_t size;
    size_t pos;
} FTMemCookie;

#if defined(__ANDROID__) || defined(__BIONIC__)
static int mem_read_fn(void* cookie, char* dst, int n) {
    FTMemCookie* mc = (FTMemCookie*)cookie;
    if (n <= 0 || mc->pos >= mc->size) return 0;
    size_t avail = mc->size - mc->pos;
    size_t take = (size_t)n < avail ? (size_t)n : avail;
    memcpy(dst, mc->buf + mc->pos, take);
    mc->pos += take;
    return (int)take;
}
static fpos_t mem_seek_fn(void* cookie, fpos_t off, int whence) {
    FTMemCookie* mc = (FTMemCookie*)cookie;
    long base = (whence == SEEK_CUR) ? (long)mc->pos : (whence == SEEK_END ? (long)mc->size : 0);
    long target = base + (long)off;
    if (target < 0) target = 0;
    if ((size_t)target > mc->size) target = (long)mc->size;
    mc->pos = (size_t)target;
    return (fpos_t)mc->pos;
}
static int mem_close_fn(void* cookie) {
    FTMemCookie* mc = (FTMemCookie*)cookie;
    free(mc->buf);
    free(mc);
    return 0;
}
static FILE* ft_mem_fopen_owned(uint8_t* buf, size_t size) {
    FTMemCookie* mc = (FTMemCookie*)malloc(sizeof(FTMemCookie));
    if (!mc) { free(buf); return NULL; }
    mc->buf = buf; mc->size = size; mc->pos = 0;
    FILE* f = funopen(mc, mem_read_fn, NULL, mem_seek_fn, mem_close_fn);
    if (!f) { free(mc->buf); free(mc); }
    return f;
}
#else
static ssize_t mem_cookie_read(void* cookie, char* dst, size_t n) {
    FTMemCookie* mc = (FTMemCookie*)cookie;
    if (mc->pos >= mc->size) return 0;
    size_t avail = mc->size - mc->pos;
    size_t take = n < avail ? n : avail;
    memcpy(dst, mc->buf + mc->pos, take);
    mc->pos += take;
    return (ssize_t)take;
}
static int mem_cookie_seek(void* cookie, off64_t* off, int whence) {
    FTMemCookie* mc = (FTMemCookie*)cookie;
    int64_t base = (whence == SEEK_CUR) ? (int64_t)mc->pos : (whence == SEEK_END ? (int64_t)mc->size : 0);
    int64_t target = base + (int64_t)(*off);
    if (target < 0) return -1;
    if ((size_t)target > mc->size) target = (int64_t)mc->size;
    mc->pos = (size_t)target;
    *off = (off64_t)mc->pos;
    return 0;
}
static int mem_cookie_close(void* cookie) {
    FTMemCookie* mc = (FTMemCookie*)cookie;
    free(mc->buf);
    free(mc);
    return 0;
}
static FILE* ft_mem_fopen_owned(uint8_t* buf, size_t size) {
    FTMemCookie* mc = (FTMemCookie*)malloc(sizeof(FTMemCookie));
    if (!mc) { free(buf); return NULL; }
    mc->buf = buf; mc->size = size; mc->pos = 0;
    cookie_io_functions_t funcs = { mem_cookie_read, NULL, mem_cookie_seek, mem_cookie_close };
    FILE* f = fopencookie(mc, "rb", funcs);
    if (!f) { free(mc->buf); free(mc); }
    return f;
}
#endif

// ---------------- Path Normalization ----------------
// Fish Tycoon probes both C:\FishTycoon\..., ..\assets\..., \assets\..., and save paths under save_dir.
static bool is_save_path(FTProcess* p, const char* path, char* out_host, size_t cap) {
    if (!path || !path[0]) return false;
    char norm[1024];
    size_t j = 0;
    for (size_t i = 0; path[i] && j + 1 < sizeof(norm); i++) {
        char c = (path[i] == '\\') ? '/' : path[i];
        if (c == '/' && j > 0 && norm[j - 1] == '/') continue;
        norm[j++] = c;
    }
    norm[j] = '\0';

    // Already rooted in save_dir (returned by SHGetSpecialFolderPathA)
    size_t sd_len = strlen(p->save_dir);
    if (sd_len > 0 && strncmp(norm, p->save_dir, sd_len) == 0 &&
        (norm[sd_len] == '/' || norm[sd_len] == '\0')) {
        snprintf(out_host, cap, "%s", norm);
        return true;
    }
    // Check for ldwLog.txt or *.ldw writes relative to CWD
    const char* base = strrchr(norm, '/');
    base = base ? base + 1 : norm;
    size_t blen = strlen(base);
    if (strcasecmp(base, "ldwLog.txt") == 0 ||
        (blen > 4 && strcasecmp(base + blen - 4, ".ldw") == 0)) {
        snprintf(out_host, cap, "%s/LDW/Fish Tycoon/%s", p->save_dir, base);
        return true;
    }
    return false;
}

static void normalize_asset_rel(const char* win_path, char* out, size_t cap) {
    char tmp[1024];
    size_t j = 0;
    const char* s = win_path ? win_path : "";
    // Strip Windows drive prefix C:\FishTycoon\ or C:/
    if (isalpha((unsigned char)s[0]) && s[1] == ':') {
        s += 2;
        if (*s == '\\' || *s == '/') s++;
        if (strncasecmp(s, "FishTycoon\\", 11) == 0 || strncasecmp(s, "FishTycoon/", 11) == 0) {
            s += 11;
        }
    }
    for (; *s && j + 1 < sizeof(tmp); s++) {
        char c = (*s == '\\') ? '/' : *s;
        if (c == '/' && j > 0 && tmp[j - 1] == '/') continue;
        tmp[j++] = c;
    }
    tmp[j] = '\0';

    // Collapse "." and ".." segments cleanly
    char* segs[64];
    int nsegs = 0;
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", tmp);
    char* saveptr = NULL;
    for (char* tok = strtok_r(copy, "/", &saveptr); tok; tok = strtok_r(NULL, "/", &saveptr)) {
        if (strcmp(tok, ".") == 0) continue;
        if (strcmp(tok, "..") == 0) {
            if (nsegs > 0) nsegs--;
            continue;
        }
        if (nsegs < 64) segs[nsegs++] = tok;
    }
    out[0] = '\0';
    size_t pos = 0;
    for (int i = 0; i < nsegs; i++) {
        int n = snprintf(out + pos, cap - pos, "%s%s", i ? "/" : "", segs[i]);
        if (n < 0 || (size_t)n >= cap - pos) break;
        pos += (size_t)n;
    }
}

static bool resolve_ci_under(const char* root, const char* rel, char* out, size_t cap) {
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", root);
    if (!rel || !rel[0]) {
        snprintf(out, cap, "%s", cur);
        return true;
    }
    char copy[1024];
    snprintf(copy, sizeof(copy), "%s", rel);
    char* saveptr = NULL;
    for (char* seg = strtok_r(copy, "/", &saveptr); seg; seg = strtok_r(NULL, "/", &saveptr)) {
        if (strcmp(seg, ".") == 0 || seg[0] == '\0') continue;
        char cand[1024];
        snprintf(cand, sizeof(cand), "%s/%s", cur, seg);
        struct stat st;
        if (stat(cand, &st) == 0) {
            snprintf(cur, sizeof(cur), "%s", cand);
            continue;
        }
        DIR* d = opendir(cur);
        if (!d) return false;
        bool found = false;
        struct dirent* de;
        while ((de = readdir(d)) != NULL) {
            if (strcasecmp(de->d_name, seg) == 0) {
                snprintf(cand, sizeof(cand), "%s/%s", cur, de->d_name);
                snprintf(cur, sizeof(cur), "%s", cand);
                found = true;
                break;
            }
        }
        closedir(d);
        if (!found) return false;
    }
    snprintf(out, cap, "%s", cur);
    return true;
}

// ---------------- Android AAssetManager Index ----------------
typedef struct {
    char* key_lower;
    char* actual_path;
    uint32_t size;
    bool is_dir;
} FTAssetEntry;

typedef struct {
    FTAssetEntry* items;
    uint32_t count;
    uint32_t cap;
} FTAssetIndex;

static int cmp_asset_entry(const void* a, const void* b) {
    return strcmp(((const FTAssetEntry*)a)->key_lower, ((const FTAssetEntry*)b)->key_lower);
}

static const FTAssetEntry* index_find(const FTAssetIndex* idx, const char* rel) {
    if (!idx || idx->count == 0 || !rel) return NULL;
    char low[1024];
    str_to_lower(rel, low, sizeof(low));
    FTAssetEntry key;
    key.key_lower = low;
    return (const FTAssetEntry*)bsearch(&key, idx->items, idx->count, sizeof(FTAssetEntry), cmp_asset_entry);
}

bool ft_vfs_init(FTProcess* p) {
    vfs_mkdir_p(p->save_dir);
    char ldw_dir[640];
    snprintf(ldw_dir, sizeof(ldw_dir), "%s/LDW/Fish Tycoon", p->save_dir);
    vfs_mkdir_p(ldw_dir);

#ifdef FT_ANDROID_APP
    if (p->android_asset_mgr) {
        AAssetManager* am = (AAssetManager*)p->android_asset_mgr;
        AAsset* a = AAssetManager_open(am, "ft/dir_index.txt", AASSET_MODE_BUFFER);
        if (a) {
            size_t len = (size_t)AAsset_getLength(a);
            char* txt = (char*)malloc(len + 1);
            if (txt) {
                AAsset_read(a, txt, len);
                txt[len] = '\0';
                FTAssetIndex* idx = (FTAssetIndex*)calloc(1, sizeof(FTAssetIndex));
                char* saveptr = NULL;
                for (char* line = strtok_r(txt, "\r\n", &saveptr); line; line = strtok_r(NULL, "\r\n", &saveptr)) {
                    if (line[0] != 'F' && line[0] != 'D') continue;
                    bool is_dir = (line[0] == 'D');
                    char* p1 = strchr(line, '\t');
                    if (!p1) continue;
                    char* dir = p1 + 1;
                    char* p2 = strchr(dir, '\t');
                    if (!p2) continue;
                    *p2 = '\0';
                    char* name = p2 + 1;
                    uint32_t sz = 0;
                    if (!is_dir) {
                        char* p3 = strchr(name, '\t');
                        if (p3) {
                            *p3 = '\0';
                            sz = (uint32_t)strtoul(p3 + 1, NULL, 10);
                        }
                    }
                    char rel[512];
                    if (dir[0]) snprintf(rel, sizeof(rel), "%s/%s", dir, name);
                    else snprintf(rel, sizeof(rel), "%s", name);
                    char low[512];
                    str_to_lower(rel, low, sizeof(low));
                    char actual[600];
                    snprintf(actual, sizeof(actual), "ft/assets/%s", rel);
                    if (idx->count == idx->cap) {
                        idx->cap = idx->cap ? idx->cap * 2 : 64;
                        idx->items = (FTAssetEntry*)realloc(idx->items, idx->cap * sizeof(FTAssetEntry));
                    }
                    FTAssetEntry* e = &idx->items[idx->count++];
                    e->key_lower = strdup(low);
                    e->actual_path = strdup(actual);
                    e->size = sz;
                    e->is_dir = is_dir;
                }
                qsort(idx->items, idx->count, sizeof(FTAssetEntry), cmp_asset_entry);
                p->vfs_index = idx;
                VFS_LOG("Indexed %u APK assets", idx->count);
                free(txt);
            }
            AAsset_close(a);
        }
    }
#endif
    return true;
}

void ft_vfs_shutdown(FTProcess* p) {
    if (p->vfs_index) {
        FTAssetIndex* idx = (FTAssetIndex*)p->vfs_index;
        for (uint32_t i = 0; i < idx->count; i++) {
            free(idx->items[i].key_lower);
            free(idx->items[i].actual_path);
        }
        free(idx->items);
        free(idx);
        p->vfs_index = NULL;
    }
}

void ft_vfs_resolve_writable(FTProcess* p, const char* win_path, char* out, size_t cap) {
    if (is_save_path(p, win_path, out, cap)) return;
    char rel[1024];
    normalize_asset_rel(win_path, rel, sizeof(rel));
    snprintf(out, cap, "%s/%s", p->save_dir, rel);
}

bool ft_vfs_read_all(FTProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size) {
    *out_buf = NULL;
    *out_size = 0;

    // 1. Check writable save directory first
    char host_path[1024];
    if (is_save_path(p, win_path, host_path, sizeof(host_path))) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISREG(st.st_mode)) {
            FILE* f = fopen(host_path, "rb");
            if (f) {
                uint8_t* buf = (uint8_t*)malloc((size_t)st.st_size + 1);
                if (buf) {
                    size_t n = fread(buf, 1, (size_t)st.st_size, f);
                    buf[n] = 0;
                    fclose(f);
                    *out_buf = buf;
                    *out_size = n;
                    return true;
                }
                fclose(f);
            }
        }
        return false;
    }

    char rel[1024];
    normalize_asset_rel(win_path, rel, sizeof(rel));

    // Also check save_dir overlay for relative paths
    if (resolve_ci_under(p->save_dir, rel, host_path, sizeof(host_path))) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISREG(st.st_mode)) {
            FILE* f = fopen(host_path, "rb");
            if (f) {
                uint8_t* buf = (uint8_t*)malloc((size_t)st.st_size + 1);
                if (buf) {
                    size_t n = fread(buf, 1, (size_t)st.st_size, f);
                    buf[n] = 0;
                    fclose(f);
                    *out_buf = buf;
                    *out_size = n;
                    return true;
                }
                fclose(f);
            }
        }
    }

#ifdef FT_ANDROID_APP
    if (p->android_asset_mgr && p->vfs_index) {
        const FTAssetEntry* e = index_find((const FTAssetIndex*)p->vfs_index, rel);
        if (e && !e->is_dir) {
            AAssetManager* am = (AAssetManager*)p->android_asset_mgr;
            AAsset* a = AAssetManager_open(am, e->actual_path, AASSET_MODE_BUFFER);
            if (a) {
                size_t sz = (size_t)AAsset_getLength(a);
                uint8_t* buf = (uint8_t*)malloc(sz + 1);
                if (buf) {
                    int rd = AAsset_read(a, buf, sz);
                    if (rd < 0) rd = 0;
                    buf[rd] = 0;
                    AAsset_close(a);
                    *out_buf = buf;
                    *out_size = (size_t)rd;
                    return true;
                }
                AAsset_close(a);
            }
        }
    }
#endif

    if (p->assets_dir[0] && resolve_ci_under(p->assets_dir, rel, host_path, sizeof(host_path))) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISREG(st.st_mode)) {
            FILE* f = fopen(host_path, "rb");
            if (f) {
                uint8_t* buf = (uint8_t*)malloc((size_t)st.st_size + 1);
                if (buf) {
                    size_t n = fread(buf, 1, (size_t)st.st_size, f);
                    buf[n] = 0;
                    fclose(f);
                    *out_buf = buf;
                    *out_size = n;
                    return true;
                }
                fclose(f);
            }
        }
    }
    return false;
}

FILE* ft_vfs_open_read(FTProcess* p, const char* win_path, size_t* out_size) {
    if (out_size) *out_size = 0;
    char host_path[1024];
    if (is_save_path(p, win_path, host_path, sizeof(host_path))) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISREG(st.st_mode)) {
            FILE* f = fopen(host_path, "rb");
            if (f && out_size) *out_size = (size_t)st.st_size;
            return f;
        }
        return NULL;
    }

    char rel[1024];
    normalize_asset_rel(win_path, rel, sizeof(rel));

    if (resolve_ci_under(p->save_dir, rel, host_path, sizeof(host_path))) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISREG(st.st_mode)) {
            FILE* f = fopen(host_path, "rb");
            if (f && out_size) *out_size = (size_t)st.st_size;
            return f;
        }
    }

#ifdef FT_ANDROID_APP
    if (p->android_asset_mgr && p->vfs_index) {
        uint8_t* buf = NULL;
        size_t sz = 0;
        if (ft_vfs_read_all(p, win_path, &buf, &sz)) {
            if (out_size) *out_size = sz;
            return ft_mem_fopen_owned(buf, sz);
        }
    }
#endif

    if (p->assets_dir[0] && resolve_ci_under(p->assets_dir, rel, host_path, sizeof(host_path))) {
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISREG(st.st_mode)) {
            FILE* f = fopen(host_path, "rb");
            if (f && out_size) *out_size = (size_t)st.st_size;
            return f;
        }
    }
    return NULL;
}

FILE* ft_vfs_open_write(FTProcess* p, const char* win_path, bool create_always, bool append) {
    char host_path[1024];
    ft_vfs_resolve_writable(p, win_path, host_path, sizeof(host_path));
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s", host_path);
    char* slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        vfs_mkdir_p(dir);
    }
    const char* mode = append ? "ab+" : (create_always ? "wb+" : "rb+");
    FILE* f = fopen(host_path, mode);
    if (!f && !create_always && !append) {
        f = fopen(host_path, "wb+");
    }
    return f;
}

bool ft_vfs_exists(FTProcess* p, const char* win_path, bool* is_dir) {
    if (is_dir) *is_dir = false;
    char host_path[1024];
    struct stat st;
    if (is_save_path(p, win_path, host_path, sizeof(host_path))) {
        if (stat(host_path, &st) == 0) {
            if (is_dir) *is_dir = S_ISDIR(st.st_mode);
            return true;
        }
        return false;
    }
    char rel[1024];
    normalize_asset_rel(win_path, rel, sizeof(rel));
    if (resolve_ci_under(p->save_dir, rel, host_path, sizeof(host_path)) && stat(host_path, &st) == 0) {
        if (is_dir) *is_dir = S_ISDIR(st.st_mode);
        return true;
    }
#ifdef FT_ANDROID_APP
    if (p->vfs_index) {
        const FTAssetEntry* e = index_find((const FTAssetIndex*)p->vfs_index, rel);
        if (e) {
            if (is_dir) *is_dir = e->is_dir;
            return true;
        }
    }
#endif
    if (p->assets_dir[0] && resolve_ci_under(p->assets_dir, rel, host_path, sizeof(host_path)) && stat(host_path, &st) == 0) {
        if (is_dir) *is_dir = S_ISDIR(st.st_mode);
        return true;
    }
    return false;
}

bool ft_vfs_mkdir(FTProcess* p, const char* win_path) {
    char host_path[1024];
    ft_vfs_resolve_writable(p, win_path, host_path, sizeof(host_path));
    vfs_mkdir_p(host_path);
    return true;
}

bool ft_vfs_delete(FTProcess* p, const char* win_path) {
    char host_path[1024];
    ft_vfs_resolve_writable(p, win_path, host_path, sizeof(host_path));
    return unlink(host_path) == 0;
}

bool ft_vfs_move(FTProcess* p, const char* src_win, const char* dst_win) {
    char src[1024], dst[1024];
    ft_vfs_resolve_writable(p, src_win, src, sizeof(src));
    ft_vfs_resolve_writable(p, dst_win, dst, sizeof(dst));
    return rename(src, dst) == 0;
}
