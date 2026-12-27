#ifndef FT_RUNTIME_H
#define FT_RUNTIME_H

#include "recomp_runtime.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

// Guest memory layout (4 GB mmap arena, PE32 image at 0x00400000..0x00460000)
#define FT_STACK_BASE   0x03800000u
#define FT_STACK_SIZE   0x00400000u  // 4 MB guest stack
#define FT_STACK_TOP    (FT_STACK_BASE + FT_STACK_SIZE - 0x100u)
#define FT_TEB_VA       0x03F00000u
#define FT_HEAP_START   0x04000000u
#define FT_HEAP_LIMIT   0x3C000000u  // ~896 MB guest heap
#define FT_THUNK_BASE   0x7E000000u
#define FT_MAX_THUNKS   256u

#define FT_SCREEN_W     800
#define FT_SCREEN_H     600

// UI state flags exposed to Android MainActivity via nativeGetUiState()
#define FT_STATE_IME_VISIBLE   (1 << 0)
#define FT_STATE_IME_NUMERIC   (1 << 1)
#define FT_STATE_ON_MAIN_MENU  (1 << 2)
#define FT_STATE_IN_TANK       (1 << 3)
#define FT_STATE_SCREENSAVER   (1 << 4)
#define FT_STATE_MODAL_OPEN    (1 << 5)
#define FT_STATE_QUIT          (1 << 6)
#define FT_STATE_DRAGGING      (1 << 7)

// Scene IDs from ftGameState::SetCurrentScene (0x00418990)
#define FT_SCENE_MAIN_MENU   1
#define FT_SCENE_MAIN_TANK   2
#define FT_SCENE_HELP        3
#define FT_SCENE_TROPHY      4
#define FT_SCENE_INTRO       5
#define FT_SCENE_SELL        6
#define FT_SCENE_SPECIES     7
#define FT_SCENE_SPLASH      8
#define FT_SCENE_SUPPLIES    9
#define FT_SCENE_GAME_WIN   10

// Cheat bitflags & one-shot action IDs (gated behind cheats_enabled)
#define FT_CHEAT_FREEZE_NEEDS  (1u << 0)
#define FT_CHEAT_TURBO_SPEED   (1u << 1)

#define FT_CHEAT_ACT_ADD_CASH       (1u << 0)
#define FT_CHEAT_ACT_FEED_HEAL      (1u << 1)
#define FT_CHEAT_ACT_GROW_ADULT     (1u << 2)
#define FT_CHEAT_ACT_FINISH_RES     (1u << 3)

typedef struct {
    char dll[64];
    char name[128];
} FTThunkEntry;

typedef struct {
    bool used;
    FILE* fp;
    char path[512];
    bool writable;
} FTFileHandle;

#define FT_MAX_FILES 256
#define FT_MAX_TLS   64

// Input event queue (UI/test thread -> SDL_PollEvent on game thread)
typedef enum {
    FT_EV_NONE = 0,
    FT_EV_ACTIVE = 1,
    FT_EV_KEYDOWN = 2,
    FT_EV_KEYUP = 3,
    FT_EV_MOUSEMOTION = 4,
    FT_EV_MOUSEBUTTONDOWN = 5,
    FT_EV_MOUSEBUTTONUP = 6,
    FT_EV_QUIT = 12,
} FTEventType;

typedef struct {
    FTEventType type;
    int32_t x, y;
    int32_t button;   // 1 = left
    int32_t sym;      // SDLKey
    int32_t mod;      // SDLMod
    uint16_t unicode; // ASCII/Unicode codepoint
    uint8_t gain;
    uint8_t state;
} FTQueuedEvent;

#define FT_EV_QUEUE_CAP 512

typedef void (*FTPresentCallback)(void* user, const uint32_t* rgba8888, int w, int h);
typedef void (*FTErrorCallback)(void* user, const char* msg);

typedef struct FTProcess {
    CpuContext cpu; // MUST be first field so (FTProcess*)ctx cast is valid!

    // Paths & VFS
    char assets_dir[512];
    char save_dir[512];
    void* android_asset_mgr; // AAssetManager* on Android, NULL on host
    void* vfs_index;

    // Timing
    uint64_t boot_us;
    uint64_t paused_us;
    uint64_t pause_start_us;
    int64_t time_offset_ms;
    bool paused;
    bool headless_fast; // Skip SDL_Delay sleeps during automated host tests

    // Guest heap (power-of-2 freelist)
    uint32_t heap_next;
    uint32_t free_blocks[27];

    // Dynamic thunks (GetProcAddress)
    FTThunkEntry thunks[FT_MAX_THUNKS];
    uint32_t thunk_count;

    // Win32 handles & TLS
    FTFileHandle files[FT_MAX_FILES];
    uint32_t tls_values[FT_MAX_TLS];
    bool tls_used[FT_MAX_TLS];

    // SDL video & presentation
    uint32_t screen_surface_va;
    uint32_t* present_rgba; // 800x600 RGBA8888 host copy
    uint64_t frame_count;
    bool unicode_enabled;
    bool cursor_visible;
    bool hide_idle_cursor;
    int32_t mouse_x, mouse_y;
    uint8_t mouse_buttons;
    FTPresentCallback on_present;
    FTErrorCallback on_error;
    void* cb_user;

    // Input queue (thread-safe ring buffer)
    FTQueuedEvent ev_q[FT_EV_QUEUE_CAP];
    uint32_t ev_head, ev_tail, ev_count;
    bool quit_requested;
    bool exited;
    int exit_code;
    jmp_buf exit_jb;
    bool exit_jb_valid;

    // Hook-observed game UI state (for Android IME & Back button)
    uint32_t active_edit_ctrl;
    bool ime_visible;
    bool ime_numeric;
    int32_t ime_rect[4]; // left, top, right, bottom in 800x600 coords
    int32_t current_scene;
    int32_t modal_depth;
    bool in_screensaver;
    bool is_dragging;

    // Gated cheats state (default ALL OFF)
    bool cheats_enabled;
    uint32_t cheat_flags;
    uint32_t cheat_pending_actions;
    int32_t saved_game_speed;
    bool has_saved_speed;
    bool autosave_requested;

    // Audio state
    bool muted;
    void* audio_state;

    // Last error message
    char last_error[384];
} FTProcess;

// Process lifecycle
bool ft_process_init(FTProcess* p, uint8_t* arena, const char* assets_dir, const char* save_dir, void* android_asset_mgr);
bool ft_process_load_image(FTProcess* p, const void* image_data, size_t image_size);
int ft_process_run(FTProcess* p);
void ft_process_shutdown(FTProcess* p);

// Guest memory & heap helpers
uint32_t ft_heap_alloc(FTProcess* p, uint32_t bytes, bool zero);
uint32_t ft_heap_realloc(FTProcess* p, uint32_t ptr, uint32_t bytes, bool zero);
uint32_t ft_heap_size(FTProcess* p, uint32_t ptr);
bool ft_heap_free(FTProcess* p, uint32_t ptr);
uint32_t ft_register_thunk(FTProcess* p, const char* dll, const char* name);
bool ft_dispatch_external(FTProcess* p, uint32_t va);

// Timing
uint64_t ft_now_us(FTProcess* p);
uint32_t ft_now_ms(FTProcess* p);
void ft_set_paused(FTProcess* p, bool paused);

// VFS
bool ft_vfs_init(FTProcess* p);
void ft_vfs_shutdown(FTProcess* p);
FILE* ft_vfs_open_read(FTProcess* p, const char* win_path, size_t* out_size);
FILE* ft_vfs_open_write(FTProcess* p, const char* win_path, bool create_always, bool append);
bool ft_vfs_read_all(FTProcess* p, const char* win_path, uint8_t** out_buf, size_t* out_size);
bool ft_vfs_exists(FTProcess* p, const char* win_path, bool* is_dir);
bool ft_vfs_mkdir(FTProcess* p, const char* win_path);
bool ft_vfs_delete(FTProcess* p, const char* win_path);
bool ft_vfs_move(FTProcess* p, const char* src_win, const char* dst_win);
void ft_vfs_resolve_writable(FTProcess* p, const char* win_path, char* out, size_t cap);

// Input injection (safe from UI / test thread)
void ft_push_event(FTProcess* p, const FTQueuedEvent* ev);
void ft_inject_mouse_move(FTProcess* p, int32_t gx, int32_t gy);
void ft_inject_mouse_button(FTProcess* p, int32_t btn, bool down, int32_t gx, int32_t gy);
void ft_inject_key(FTProcess* p, int32_t sdl_sym, bool down, uint16_t unicode);
void ft_inject_char(FTProcess* p, uint16_t ch);
void ft_request_quit(FTProcess* p);

// UI state & cheats controls
uint32_t ft_get_ui_state(FTProcess* p);
bool ft_get_ime_rect(FTProcess* p, int32_t out_rect[4]);
void ft_set_cheats_enabled(FTProcess* p, bool enabled);
void ft_set_cheat_flag(FTProcess* p, uint32_t flag, bool on);
void ft_trigger_cheat_action(FTProcess* p, uint32_t action_bit);
void ft_request_autosave(FTProcess* p);
void ft_set_muted(FTProcess* p, bool muted);

// Import handlers by DLL
bool ft_win32_call(FTProcess* p, const char* dll, const char* sym);
bool ft_sdl_call(FTProcess* p, const char* dll, const char* sym);
bool ft_fmod_call(FTProcess* p, const char* dll, const char* sym);

// Subsystem init/shutdown
void ft_sdl_init(FTProcess* p);
void ft_sdl_shutdown(FTProcess* p);
void ft_fmod_init(FTProcess* p);
void ft_fmod_shutdown(FTProcess* p);
void ft_fmod_set_paused(FTProcess* p, bool paused);
void ft_fmod_set_muted(FTProcess* p, bool muted);

// Direct guest call helper (used by hooks/autosave)
void ft_call_guest_thiscall(FTProcess* p, uint32_t fn_va, uint32_t this_va);
void ft_tick_game_thread(FTProcess* p);

#ifdef __cplusplus
}
#endif

#endif // FT_RUNTIME_H
