#define _GNU_SOURCE
#include "ft_runtime.h"
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#ifdef FT_ANDROID_APP
#include <android/log.h>
#define HOOK_LOG(...) __android_log_print(ANDROID_LOG_INFO, "FTHooks", __VA_ARGS__)
#else
#define HOOK_LOG(...) ((void)0)
#endif

// Verified guest VAs & struct offsets in retail Fish Tycoon.exe (v1.6.2)
#define VA_GAMESTATE_PTR        0x0045ABDCu
#define VA_GAMESTATE_SAVE_CUR   0x004190C0u // ftGameState::SaveCurrentGame() (verified at 0x417d9a)

#define VA_DIALOG_DOMODAL       0x00401D00u
#define VA_DRAW_IMAGE           0x00407D60u
#define VA_DRAW_CURSOR_RET      0x004086FBu // return address inside ldwGameWindowImpl::EndFrame cursor blit
#define VA_TEXT_START_EDIT      0x0040B9F0u
#define VA_TEXT_END_EDIT        0x0040BA30u
#define VA_TEXT_SET_TEXT        0x0040BC40u
#define VA_MAINMENU_VER_RET     0x0041C785u // return address in ftMainMenuSceneImpl setting "Version 1.6.2"
#define VA_TEXT_WRAP_START_EDIT 0x0040BCC0u
#define VA_TEXT_WRAP_END_EDIT   0x0040BD00u
#define VA_TEXT_HANDLE_MSG      0x0040C0B0u
#define VA_TEXT_DTOR            0x0040C0F0u
#define VA_SET_CURRENT_SCENE    0x00418990u
#define VA_MAINTANK_UPDATE      0x004220A0u

// ftGameState verified offsets
#define GS_OFF_CASH             0x0038Cu    // int32 Isola-bucks
#define GS_OFF_FISH_BASE        0x00390u    // Tank 0..2 (21 fish each), Tank 3 slot 0 = IsoTank (0xF954)
#define GS_TANK_STRIDE          0x051ECu
#define GS_FISH_STRIDE          0x00288u
#define GS_FISH_PER_TANK        21
#define GS_OFF_GAME_SPEED       0x1E168u    // int32 (0x270F=Paused, 15=Slow, 10=Normal, 5=Fast, 1=Turbo)
#define GS_OFF_SCREENSAVER      0x1E4F9u    // uint8 inScreensaver

// Research track structs (stride 0x14): [cost, level(1..3), researching(0/1), progress, ...]
#define GS_OFF_RES_FOOD         0x00240u
#define GS_OFF_RES_ENV          0x00254u
#define GS_OFF_RES_ADV          0x00268u

// FishType verified offsets (0x288 bytes)
#define FISH_OFF_OCCUPIED       0x00u       // int32 != 0 if slot occupied
#define FISH_OFF_AGE_PREV       0x08u       // int32 previous age
#define FISH_OFF_AGE            0x0Cu       // int32 age (>= 20 is adult)
#define FISH_OFF_HEALTH         0x3Cu       // int32 0..100 (0 = dead)
#define FISH_OFF_SICK           0x40u       // int32 disease state (0 = healthy, >0 = sick/ick/fungus)
#define FISH_OFF_HUNGER         0x44u       // int32 0..100 fullness (100 = completely full)

// ldwTextControlImpl verified offsets
#define TC_OFF_RECT             0x08u       // left, top, right, bottom (4x int32)
#define TC_OFF_PARENT_SCENE     0x18u       // ldwScene* (for dialog screen offset)
#define TC_OFF_CAN_EDIT         0x24u       // uint8
#define TC_OFF_IS_EDITING       0x25u       // uint8
#define TC_OFF_IS_NUMBER        0x2Du       // uint8

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t get_gamestate(FTProcess* p) {
    return mem_rd32(p->cpu.mem, VA_GAMESTATE_PTR);
}

static void apply_fish_needs(FTProcess* p, uint32_t gs, bool grow_to_adult) {
    uint8_t* m = p->cpu.mem;
    // Tanks 0..2 have 21 slots; Tank 3 (Isolation Tank) has 1 slot at 0xF954
    for (int t = 0; t < 4; t++) {
        int count = (t < 3) ? GS_FISH_PER_TANK : 1;
        for (int i = 0; i < count; i++) {
            uint32_t fish = gs + GS_OFF_FISH_BASE + (uint32_t)t * GS_TANK_STRIDE + (uint32_t)i * GS_FISH_STRIDE;
            int32_t occ = (int32_t)mem_rd32(m, fish + FISH_OFF_OCCUPIED);
            int32_t hp  = (int32_t)mem_rd32(m, fish + FISH_OFF_HEALTH);
            if (occ == 0 || hp <= 0) continue; // empty slot or already dead fish
            mem_wr32(m, fish + FISH_OFF_HEALTH, 100u);
            mem_wr32(m, fish + FISH_OFF_HUNGER, 100u);
            mem_wr32(m, fish + FISH_OFF_SICK, 0u);
            if (grow_to_adult) {
                int32_t age = (int32_t)mem_rd32(m, fish + FISH_OFF_AGE);
                if (age < 22) {
                    mem_wr32(m, fish + FISH_OFF_AGE, 22u);
                    mem_wr32(m, fish + FISH_OFF_AGE_PREV, 22u);
                }
            }
        }
    }
}

static void apply_finish_research(FTProcess* p, uint32_t gs) {
    uint8_t* m = p->cpu.mem;
    static const uint32_t tracks[3] = { GS_OFF_RES_FOOD, GS_OFF_RES_ENV, GS_OFF_RES_ADV };
    for (int i = 0; i < 3; i++) {
        uint32_t base = gs + tracks[i];
        int32_t level = (int32_t)mem_rd32(m, base + 4u);
        int32_t active = (int32_t)mem_rd32(m, base + 8u);
        if (active != 0 && level < 3) {
            mem_wr32(m, base + 4u, (uint32_t)(level + 1));
            mem_wr32(m, base + 8u, 0u);
            mem_wr32(m, base + 12u, 0u);
        }
    }
}

void ft_tick_game_thread(FTProcess* p) {
    uint32_t gs = get_gamestate(p);
    if (!gs) return;

    pthread_mutex_lock(&g_state_lock);
    bool enabled = p->cheats_enabled;
    uint32_t flags = p->cheat_flags;
    uint32_t actions = p->cheat_pending_actions;
    p->cheat_pending_actions = 0;
    bool want_save = p->autosave_requested;
    p->autosave_requested = false;
    pthread_mutex_unlock(&g_state_lock);

    // Update live screensaver flag
    p->in_screensaver = (p->cpu.mem[gs + GS_OFF_SCREENSAVER] != 0);

    if (!enabled) {
        // Restore speed cleanly if turbo was previously enabled
        if (p->has_saved_speed) {
            mem_wr32(p->cpu.mem, gs + GS_OFF_GAME_SPEED, (uint32_t)p->saved_game_speed);
            p->has_saved_speed = false;
        }
    } else {
        // One-shot actions
        if (actions & FT_CHEAT_ACT_ADD_CASH) {
            int32_t cash = (int32_t)mem_rd32(p->cpu.mem, gs + GS_OFF_CASH);
            if (cash < 990000000) cash += 10000;
            mem_wr32(p->cpu.mem, gs + GS_OFF_CASH, (uint32_t)cash);
            HOOK_LOG("Cheat: +$10,000 cash -> $%d", cash);
        }
        if (actions & FT_CHEAT_ACT_FEED_HEAL) {
            apply_fish_needs(p, gs, false);
            HOOK_LOG("Cheat: Feed & Heal all fish");
        }
        if (actions & FT_CHEAT_ACT_GROW_ADULT) {
            apply_fish_needs(p, gs, true);
            HOOK_LOG("Cheat: Grow all fish to adult");
        }
        if (actions & FT_CHEAT_ACT_FINISH_RES) {
            apply_finish_research(p, gs);
            HOOK_LOG("Cheat: Finished active research");
        }

        // Continuous toggles
        if (flags & FT_CHEAT_FREEZE_NEEDS) {
            apply_fish_needs(p, gs, false);
        }
        if (flags & FT_CHEAT_TURBO_SPEED) {
            int32_t cur = (int32_t)mem_rd32(p->cpu.mem, gs + GS_OFF_GAME_SPEED);
            if (!p->has_saved_speed && cur != 1) {
                p->saved_game_speed = cur;
                p->has_saved_speed = true;
            }
            if (cur != 0x270F) { // Respect manual Pause in Options!
                mem_wr32(p->cpu.mem, gs + GS_OFF_GAME_SPEED, 1u);
            }
        } else if (p->has_saved_speed) {
            mem_wr32(p->cpu.mem, gs + GS_OFF_GAME_SPEED, (uint32_t)p->saved_game_speed);
            p->has_saved_speed = false;
        }
    }

    if (want_save && gs) {
        ft_call_guest_thiscall(p, VA_GAMESTATE_SAVE_CUR, gs);
        HOOK_LOG("Autosave flushed cleanly");
    }
}

static void ime_notify_start(FTProcess* p, uint32_t impl) {
    uint8_t* m = p->cpu.mem;
    if (!impl || m[impl + TC_OFF_IS_EDITING] == 0) return;
    int32_t sx = 0, sy = 0;
    uint32_t parent = mem_rd32(m, impl + TC_OFF_PARENT_SCENE);
    if (parent) {
        // ldwScene::GetBounds (0x40a960): impl = [parent + 4]; left = [impl + 4], top = [impl + 8]
        uint32_t pimpl = mem_rd32(m, parent + 0x04u);
        if (pimpl) {
            sx = (int32_t)mem_rd32(m, pimpl + 0x04u);
            sy = (int32_t)mem_rd32(m, pimpl + 0x08u);
            if (sx < 0 || sx > FT_SCREEN_W) sx = 0;
            if (sy < 0 || sy > FT_SCREEN_H) sy = 0;
        }
    }
    pthread_mutex_lock(&g_state_lock);
    p->active_edit_ctrl = impl;
    p->ime_visible = true;
    p->ime_numeric = (m[impl + TC_OFF_IS_NUMBER] != 0);
    p->ime_rect[0] = sx + (int32_t)mem_rd32(m, impl + TC_OFF_RECT + 0u);
    p->ime_rect[1] = sy + (int32_t)mem_rd32(m, impl + TC_OFF_RECT + 4u);
    p->ime_rect[2] = sx + (int32_t)mem_rd32(m, impl + TC_OFF_RECT + 8u);
    p->ime_rect[3] = sy + (int32_t)mem_rd32(m, impl + TC_OFF_RECT + 12u);
    pthread_mutex_unlock(&g_state_lock);
    HOOK_LOG("IME StartEdit impl=0x%08x numeric=%d rect=[%d,%d,%d,%d]",
             impl, p->ime_numeric, p->ime_rect[0], p->ime_rect[1], p->ime_rect[2], p->ime_rect[3]);
}

static void ime_notify_end(FTProcess* p, uint32_t impl) {
    pthread_mutex_lock(&g_state_lock);
    if (!impl || p->active_edit_ctrl == impl) {
        p->active_edit_ctrl = 0;
        p->ime_visible = false;
        p->ime_numeric = false;
    }
    pthread_mutex_unlock(&g_state_lock);
    HOOK_LOG("IME EndEdit impl=0x%08x", impl);
}

bool recomp_cheat_hook(CpuContext* ctx, uint32_t va, void (*orig)(CpuContext*)) {
    FTProcess* p = (FTProcess*)ctx;
    uint8_t* m = ctx->mem;

    if (va == VA_DRAW_IMAGE) {
        if (p->hide_idle_cursor &&
            mem_rd32(m, ctx->esp) == VA_DRAW_CURSOR_RET &&
            p->mouse_buttons == 0 && !p->is_dragging) {
            // __thiscall void ldwGameWindowImpl::DrawImage(ldwImage*, int, int) -> ret 0x0C
            (void)pop32(ctx);
            ctx->esp += 12u;
            return true;
        }
        orig(ctx);
        return true;
    }

    if (va == VA_TEXT_SET_TEXT) {
        if (mem_rd32(m, ctx->esp) == VA_MAINMENU_VER_RET) {
            static const char kVerCredit[] = "Version 1.6.2 - xnote12";
            uint32_t str_va = ft_heap_alloc(p, (uint32_t)sizeof(kVerCredit), false);
            if (str_va) {
                memcpy(m + str_va, kVerCredit, sizeof(kVerCredit));
                mem_wr32(m, ctx->esp + 4u, str_va);
                orig(ctx);
                ft_heap_free(p, str_va);
                return true;
            }
        }
        orig(ctx);
        return true;
    }

    if (va == VA_TEXT_START_EDIT) {
        uint32_t impl = ctx->ecx;
        orig(ctx);
        ime_notify_start(p, impl);
        return true;
    }

    if (va == VA_TEXT_WRAP_START_EDIT) {
        uint32_t ctrl = ctx->ecx;
        uint32_t impl = ctrl ? mem_rd32(m, ctrl + 0x10u) : 0;
        orig(ctx);
        ime_notify_start(p, impl);
        return true;
    }

    if (va == VA_TEXT_END_EDIT) {
        uint32_t impl = ctx->ecx;
        orig(ctx);
        ime_notify_end(p, impl);
        return true;
    }

    if (va == VA_TEXT_WRAP_END_EDIT) {
        uint32_t ctrl = ctx->ecx;
        uint32_t impl = ctrl ? mem_rd32(m, ctrl + 0x10u) : 0;
        orig(ctx);
        ime_notify_end(p, impl);
        return true;
    }

    if (va == VA_TEXT_HANDLE_MSG) {
        uint32_t ctrl = ctx->ecx;
        orig(ctx);
        if (ctrl && m[ctrl + TC_OFF_IS_EDITING] == 0) {
            pthread_mutex_lock(&g_state_lock);
            if (p->active_edit_ctrl == ctrl) {
                p->active_edit_ctrl = 0;
                p->ime_visible = false;
                p->ime_numeric = false;
            }
            pthread_mutex_unlock(&g_state_lock);
        }
        return true;
    }

    if (va == VA_TEXT_DTOR) {
        uint32_t ctrl = ctx->ecx;
        pthread_mutex_lock(&g_state_lock);
        if (p->active_edit_ctrl == ctrl) {
            p->active_edit_ctrl = 0;
            p->ime_visible = false;
            p->ime_numeric = false;
        }
        pthread_mutex_unlock(&g_state_lock);
        orig(ctx);
        return true;
    }

    if (va == VA_SET_CURRENT_SCENE) {
        int32_t scene_id = (int32_t)mem_rd32(m, ctx->esp + 4u);
        pthread_mutex_lock(&g_state_lock);
        p->current_scene = scene_id;
        pthread_mutex_unlock(&g_state_lock);
        HOOK_LOG("Scene -> %d", scene_id);
        orig(ctx);
        return true;
    }

    if (va == VA_DIALOG_DOMODAL) {
        pthread_mutex_lock(&g_state_lock);
        p->modal_depth++;
        pthread_mutex_unlock(&g_state_lock);
        orig(ctx);
        pthread_mutex_lock(&g_state_lock);
        if (p->modal_depth > 0) p->modal_depth--;
        if (p->modal_depth == 0) {
            p->active_edit_ctrl = 0;
            p->ime_visible = false;
            p->ime_numeric = false;
        }
        pthread_mutex_unlock(&g_state_lock);
        return true;
    }

    if (va == VA_MAINTANK_UPDATE) {
        uint32_t impl = ctx->ecx;
        if (impl) p->is_dragging = (m[impl] != 0);
        orig(ctx);
        return true;
    }

    return false;
}

// ---------------- Thread-safe UI / Cheat Control API ----------------
uint32_t ft_get_ui_state(FTProcess* p) {
    uint32_t mask = 0;
    pthread_mutex_lock(&g_state_lock);
    if (p->ime_visible) mask |= FT_STATE_IME_VISIBLE;
    if (p->ime_numeric) mask |= FT_STATE_IME_NUMERIC;
    if (p->current_scene == FT_SCENE_MAIN_MENU && p->modal_depth == 0) mask |= FT_STATE_ON_MAIN_MENU;
    if (p->current_scene == FT_SCENE_MAIN_TANK) mask |= FT_STATE_IN_TANK;
    if (p->in_screensaver) mask |= FT_STATE_SCREENSAVER;
    if (p->modal_depth > 0) mask |= FT_STATE_MODAL_OPEN;
    if (p->exited) mask |= FT_STATE_QUIT;
    if (p->is_dragging) mask |= FT_STATE_DRAGGING;
    pthread_mutex_unlock(&g_state_lock);
    return mask;
}

bool ft_get_ime_rect(FTProcess* p, int32_t out_rect[4]) {
    pthread_mutex_lock(&g_state_lock);
    bool vis = p->ime_visible;
    if (vis && out_rect) {
        memcpy(out_rect, p->ime_rect, 4 * sizeof(int32_t));
    }
    pthread_mutex_unlock(&g_state_lock);
    return vis;
}

void ft_set_cheats_enabled(FTProcess* p, bool enabled) {
    pthread_mutex_lock(&g_state_lock);
    p->cheats_enabled = enabled;
    if (!enabled) {
        p->cheat_flags = 0;
        p->cheat_pending_actions = 0;
    }
    pthread_mutex_unlock(&g_state_lock);
}

void ft_set_cheat_flag(FTProcess* p, uint32_t flag, bool on) {
    pthread_mutex_lock(&g_state_lock);
    if (p->cheats_enabled) {
        if (on) p->cheat_flags |= flag;
        else p->cheat_flags &= ~flag;
    }
    pthread_mutex_unlock(&g_state_lock);
}

void ft_trigger_cheat_action(FTProcess* p, uint32_t action_bit) {
    pthread_mutex_lock(&g_state_lock);
    if (p->cheats_enabled) {
        p->cheat_pending_actions |= action_bit;
    }
    pthread_mutex_unlock(&g_state_lock);
}

void ft_request_autosave(FTProcess* p) {
    pthread_mutex_lock(&g_state_lock);
    p->autosave_requested = true;
    pthread_mutex_unlock(&g_state_lock);
}

void ft_set_muted(FTProcess* p, bool muted) {
    ft_fmod_set_muted(p, muted);
}
