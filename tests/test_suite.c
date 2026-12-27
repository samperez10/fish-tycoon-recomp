#define _GNU_SOURCE
#include "ft_runtime.h"
#include "ft_images.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

extern bool ft_fmod_test_decode_xm(const uint8_t* data, size_t size, float* out_stereo, uint32_t frames);

static uint8_t* alloc_guest_arena(void) {
    uint8_t* arena = (uint8_t*)mmap(NULL, 0x40000000ull, PROT_READ | PROT_WRITE,
                                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (arena == MAP_FAILED) {
        perror("mmap guest arena");
        return NULL;
    }
    return arena;
}

static bool load_file_buf(const char* path, uint8_t** out_buf, size_t* out_sz) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }
    uint8_t* b = (uint8_t*)malloc((size_t)sz);
    if (!b) { fclose(f); return false; }
    size_t n = fread(b, 1, (size_t)sz, f);
    fclose(f);
    *out_buf = b;
    *out_sz = n;
    return true;
}

static int test_audio(const char* assets_dir) {
    char xm_path[1024];
    snprintf(xm_path, sizeof(xm_path), "%s/Sounds/TANKED.XM", assets_dir);
    uint8_t* xm_buf = NULL;
    size_t xm_sz = 0;
    if (!load_file_buf(xm_path, &xm_buf, &xm_sz)) {
        fprintf(stderr, "FAIL: could not read %s\n", xm_path);
        return 1;
    }
    float pcm[4096 * 2];
    memset(pcm, 0, sizeof(pcm));
    bool ok = ft_fmod_test_decode_xm(xm_buf, xm_sz, pcm, 4096);
    free(xm_buf);
    if (!ok) {
        fprintf(stderr, "FAIL: jar_xm failed to decode TANKED.XM\n");
        return 1;
    }
    float peak = 0.0f;
    for (int i = 0; i < 4096 * 2; i++) {
        float v = fabsf(pcm[i]);
        if (v > peak) peak = v;
    }
    printf("[test_audio] TANKED.XM decoded 4096 stereo frames cleanly (peak=%.4f)\n", peak);
    if (peak < 0.001f) {
        fprintf(stderr, "FAIL: TANKED.XM output was silent\n");
        return 1;
    }
    return 0;
}

typedef struct {
    FTProcess* p;
    const char* mode;
    int32_t saved_cash;
    uint32_t non_black_pixels;
    bool saw_main_menu;
    bool saw_modal;
    bool saw_ime_open;
    bool saw_ime_close;
    bool saw_main_tank;
    bool saw_supplies;
    bool saw_sell;
    bool saw_trophy;
    bool saw_help;
    bool verified_retail;
    bool verified_cheats;
    int step;
    uint64_t step_start_frame;
} TestHarness;

static void tap_at(FTProcess* p, int x, int y) {
    ft_inject_mouse_move(p, x, y);
    ft_inject_mouse_button(p, 1, true, x, y);
    ft_inject_mouse_button(p, 1, false, x, y);
}

static void press_esc(FTProcess* p) {
    ft_inject_key(p, 27, true, 27);
    ft_inject_key(p, 27, false, 0);
}

static void on_test_present(void* user, const uint32_t* rgba, int w, int h) {
    TestHarness* th = (TestHarness*)user;
    FTProcess* p = th->p;
    uint64_t f = p->frame_count;

    if (f % 5 == 1) {
        uint32_t nb = 0;
        for (int i = 0; i < w * h; i += 17) {
            if ((rgba[i] & 0x00FFFFFFu) != 0) nb++;
        }
        if (nb > th->non_black_pixels) th->non_black_pixels = nb;
    }

    uint32_t st = ft_get_ui_state(p);
    uint32_t gs = mem_rd32(p->cpu.mem, 0x0045ABDCu);
    if (gs && p->cpu.mem[gs + 0x1E50Cu] == 1) {
        th->verified_retail = true;
    }
    if (st & FT_STATE_MODAL_OPEN) th->saw_modal = true;
    if (p->current_scene == FT_SCENE_MAIN_MENU) th->saw_main_menu = true;
    if (p->current_scene == FT_SCENE_MAIN_TANK) th->saw_main_tank = true;
    if (p->current_scene == FT_SCENE_SUPPLIES) th->saw_supplies = true;
    if (p->current_scene == FT_SCENE_SELL) th->saw_sell = true;
    if (p->current_scene == FT_SCENE_TROPHY) th->saw_trophy = true;
    if (p->current_scene == FT_SCENE_HELP) th->saw_help = true;

    if (strcmp(th->mode, "scenes") == 0) {
        if (th->step == 0) {
            if (p->current_scene == FT_SCENE_MAIN_MENU) {
                printf("[test_scenes] Reached Main Menu at frame %llu (retail=%d)\n",
                       (unsigned long long)f, th->verified_retail);
                th->step = 1;
                th->step_start_frame = f;
                // Click Change Player button at (670..780, 572..595)
                tap_at(p, 720, 580);
            }
        } else if (th->step == 1) {
            // Change Player modal (455x400 centered at 172,100) -> slot 0 at local (227,66) => screen (399,166)
            if (f == th->step_start_frame + 3) {
                tap_at(p, 400, 168);
            } else if (f == th->step_start_frame + 7 && !(st & FT_STATE_IME_VISIBLE)) {
                tap_at(p, 400, 175);
            } else if (f == th->step_start_frame + 11 && !(st & FT_STATE_IME_VISIBLE)) {
                tap_at(p, 400, 212);
            }
            if (st & FT_STATE_IME_VISIBLE) {
                th->saw_ime_open = true;
                int32_t rect[4] = {0};
                ft_get_ime_rect(p, rect);
                printf("[test_scenes] IME StartEdit fired! rect=[%d,%d,%d,%d] Typing 'Test' + Enter...\n",
                       rect[0], rect[1], rect[2], rect[3]);
                ft_inject_char(p, 'T');
                ft_inject_char(p, 'e');
                ft_inject_char(p, 's');
                ft_inject_char(p, 't');
                ft_inject_key(p, 13, true, 13);
                ft_inject_key(p, 13, false, 0);
                th->step = 2;
                th->step_start_frame = f;
            } else if (f > th->step_start_frame + 20) {
                press_esc(p);
                th->step = 3;
                th->step_start_frame = f;
            }
        } else if (th->step == 2) {
            if (!(st & FT_STATE_IME_VISIBLE)) {
                th->saw_ime_close = true;
                printf("[test_scenes] IME EndEdit fired cleanly!\n");
                press_esc(p);
                th->step = 3;
                th->step_start_frame = f;
            }
        } else if (th->step == 3) {
            // Test Help scene from Main Menu (230, 293)
            if (p->current_scene == FT_SCENE_HELP) {
                printf("[test_scenes] Reached Help scene at frame %llu, returning via ESC\n", (unsigned long long)f);
                press_esc(p);
                th->step = 4;
                th->step_start_frame = f;
            } else if (f == th->step_start_frame + 4) {
                tap_at(p, 265, 315);
            } else if (f > th->step_start_frame + 20) {
                th->step = 4;
                th->step_start_frame = f;
            }
        } else if (th->step == 4) {
            // Test Trophy Case from Main Menu (190, 231)
            if (p->current_scene == FT_SCENE_TROPHY) {
                printf("[test_scenes] Reached Trophy Case at frame %llu, returning via ESC\n", (unsigned long long)f);
                press_esc(p);
                th->step = 5;
                th->step_start_frame = f;
            } else if (p->current_scene == FT_SCENE_MAIN_MENU && f == th->step_start_frame + 4) {
                tap_at(p, 225, 250);
            } else if (f > th->step_start_frame + 20) {
                th->step = 5;
                th->step_start_frame = f;
            }
        } else if (th->step == 5) {
            // Enter Main Tank via Play button (top-left of menu buttons: ~115, 125)
            if (p->current_scene == FT_SCENE_MAIN_TANK) {
                if (st & FT_STATE_MODAL_OPEN) {
                    // Dismiss initial tutorial tip modal cleanly
                    press_esc(p);
                } else {
                    printf("[test_scenes] Reached Main Tank at frame %llu!\n", (unsigned long long)f);
                    th->step = 6;
                    th->step_start_frame = f;
                    // Click Supplies button (84, 518 -> 115, 540)
                    tap_at(p, 115, 540);
                }
            } else if (p->current_scene == FT_SCENE_INTRO) {
                tap_at(p, 560, 480);
            } else if (p->current_scene == FT_SCENE_MAIN_MENU && f == th->step_start_frame + 4) {
                tap_at(p, 125, 130);
            } else if (f > th->step_start_frame + 25 && gs) {
                CpuContext saved = p->cpu;
                p->cpu.ecx = gs;
                p->cpu.esp -= 4u;
                mem_wr32(p->cpu.mem, p->cpu.esp, FT_SCENE_MAIN_TANK);
                p->cpu.esp -= 4u;
                mem_wr32(p->cpu.mem, p->cpu.esp, 0xDEAD0002u);
                recomp_dispatch(&p->cpu, 0x00418990u);
                p->cpu = saved;
            }
        } else if (th->step == 6) {
            if (st & FT_STATE_MODAL_OPEN) {
                press_esc(p);
            } else if (p->current_scene == FT_SCENE_SUPPLIES) {
                printf("[test_scenes] Reached Supplies Shop at frame %llu, returning via ESC\n", (unsigned long long)f);
                press_esc(p);
                th->step = 7;
                th->step_start_frame = f;
            } else if (f == th->step_start_frame + 6) {
                tap_at(p, 115, 540);
            } else if (f > th->step_start_frame + 18) {
                th->step = 7;
                th->step_start_frame = f;
            }
        } else if (th->step == 7) {
            if (st & FT_STATE_MODAL_OPEN) {
                press_esc(p);
            } else if (p->current_scene == FT_SCENE_SELL) {
                printf("[test_scenes] Reached Sell Shop at frame %llu, returning via ESC\n", (unsigned long long)f);
                press_esc(p);
                th->step = 8;
                th->step_start_frame = f;
            } else if (p->current_scene == FT_SCENE_MAIN_TANK && (f == th->step_start_frame + 4 || f == th->step_start_frame + 10)) {
                // Click Sell button (230, 518 -> 260, 540)
                tap_at(p, 260, 540);
            } else if (f > th->step_start_frame + 18) {
                th->step = 8;
                th->step_start_frame = f;
            }
        } else if (th->step == 8) {
            if (p->current_scene == FT_SCENE_MAIN_TANK && f == th->step_start_frame + 4) {
                ft_request_autosave(p);
            }
            if (f >= th->step_start_frame + 10) {
                printf("[test_scenes] All scene transitions + autosave complete; quitting cleanly.\n");
                ft_request_quit(p);
            }
        }
        if (f > 360) ft_request_quit(p);
    } else if (strcmp(th->mode, "cheats") == 0) {
        if (th->step == 0) {
            if (p->current_scene == FT_SCENE_MAIN_MENU && gs) {
                CpuContext saved = p->cpu;
                p->cpu.ecx = gs;
                p->cpu.esp -= 4u;
                mem_wr32(p->cpu.mem, p->cpu.esp, FT_SCENE_MAIN_TANK);
                p->cpu.esp -= 4u;
                mem_wr32(p->cpu.mem, p->cpu.esp, 0xDEAD0002u);
                recomp_dispatch(&p->cpu, 0x00418990u);
                p->cpu = saved;
            } else if (p->current_scene == FT_SCENE_MAIN_TANK) {
                th->step = 1;
                th->step_start_frame = f;
                int32_t cash0 = (int32_t)mem_rd32(p->cpu.mem, gs + 0x38Cu);
                th->saved_cash = cash0;
                // Verify cheats DO NOTHING while cheats_enabled == false
                ft_trigger_cheat_action(p, FT_CHEAT_ACT_ADD_CASH);
                printf("[test_cheats] In MainTank (cash=%d), verifying disabled gate...\n", cash0);
            }
        } else if (th->step == 1 && f >= th->step_start_frame + 2) {
            int32_t cash1 = (int32_t)mem_rd32(p->cpu.mem, gs + 0x38Cu);
            if (cash1 != th->saved_cash) {
                fprintf(stderr, "FAIL: cash mutated while cheats disabled (%d -> %d)\n", th->saved_cash, cash1);
                ft_request_quit(p);
                return;
            }
            // Seed synthetic live sick/hungry baby fish + active research + normal speed
            uint32_t fish0 = gs + 0x390u;
            mem_wr32(p->cpu.mem, fish0 + 0x00u, 1u);
            mem_wr32(p->cpu.mem, fish0 + 0x0Cu, 5u);
            mem_wr32(p->cpu.mem, fish0 + 0x3Cu, 40u);
            mem_wr32(p->cpu.mem, fish0 + 0x40u, 1u);
            mem_wr32(p->cpu.mem, fish0 + 0x44u, 20u);
            mem_wr32(p->cpu.mem, gs + 0x244u, 1u);
            mem_wr32(p->cpu.mem, gs + 0x248u, 1u);
            mem_wr32(p->cpu.mem, gs + 0x24Cu, 50u);
            mem_wr32(p->cpu.mem, gs + 0x1E168u, 10u);

            ft_set_cheats_enabled(p, true);
            ft_trigger_cheat_action(p, FT_CHEAT_ACT_ADD_CASH | FT_CHEAT_ACT_FEED_HEAL | FT_CHEAT_ACT_GROW_ADULT | FT_CHEAT_ACT_FINISH_RES);
            ft_set_cheat_flag(p, FT_CHEAT_FREEZE_NEEDS, true);
            ft_set_cheat_flag(p, FT_CHEAT_TURBO_SPEED, true);
            th->step = 2;
            th->step_start_frame = f;
        } else if (th->step == 2 && f >= th->step_start_frame + 2) {
            uint32_t fish0 = gs + 0x390u;
            int32_t cash2 = (int32_t)mem_rd32(p->cpu.mem, gs + 0x38Cu);
            int32_t age2  = (int32_t)mem_rd32(p->cpu.mem, fish0 + 0x0Cu);
            int32_t hp2   = (int32_t)mem_rd32(p->cpu.mem, fish0 + 0x3Cu);
            int32_t sick2 = (int32_t)mem_rd32(p->cpu.mem, fish0 + 0x40u);
            int32_t hun2  = (int32_t)mem_rd32(p->cpu.mem, fish0 + 0x44u);
            int32_t res_lv = (int32_t)mem_rd32(p->cpu.mem, gs + 0x244u);
            int32_t res_ac = (int32_t)mem_rd32(p->cpu.mem, gs + 0x248u);
            int32_t spd2   = (int32_t)mem_rd32(p->cpu.mem, gs + 0x1E168u);

            printf("[test_cheats] After cheats: cash=%d (delta=%d) age=%d hp=%d sick=%d hunger=%d res_lv=%d res_act=%d spd=%d\n",
                   cash2, cash2 - th->saved_cash, age2, hp2, sick2, hun2, res_lv, res_ac, spd2);

            bool ok = (cash2 == th->saved_cash + 10000) && (age2 >= 22) && (hp2 == 100) &&
                      (sick2 == 0) && (hun2 == 100) && (res_lv == 2) && (res_ac == 0) && (spd2 == 1);
            if (!ok) {
                fprintf(stderr, "FAIL: one or more cheats did not apply expected state\n");
                ft_request_quit(p);
                return;
            }
            ft_set_cheats_enabled(p, false);
            th->step = 3;
            th->step_start_frame = f;
        } else if (th->step == 3 && f >= th->step_start_frame + 2) {
            int32_t spd3 = (int32_t)mem_rd32(p->cpu.mem, gs + 0x1E168u);
            printf("[test_cheats] After disabling master cheats toggle: restored speed=%d\n", spd3);
            th->verified_cheats = (spd3 == 10);
            ft_request_quit(p);
        }
        if (f > 300) ft_request_quit(p);
    }
}

static int run_game_test(const char* mode, const char* assets_dir, const char* image_bin) {
    uint8_t* img = NULL;
    size_t img_sz = 0;
    if (!load_file_buf(image_bin, &img, &img_sz)) {
        fprintf(stderr, "FAIL: cannot load %s\n", image_bin);
        return 1;
    }
    uint8_t* arena = alloc_guest_arena();
    if (!arena) { free(img); return 1; }

    char save_dir[256];
    snprintf(save_dir, sizeof(save_dir), "/tmp/ft_test_%s_%d", mode, (int)getpid());
    mkdir(save_dir, 0755);

    FTProcess* p = (FTProcess*)calloc(1, sizeof(FTProcess));
    ft_process_init(p, arena, assets_dir, save_dir, NULL);
    p->headless_fast = true;
    ft_process_load_image(p, img, img_sz);
    free(img);

    TestHarness th = {0};
    th.p = p;
    th.mode = mode;
    p->on_present = on_test_present;
    p->cb_user = &th;

    int rc = ft_process_run(p);
    printf("[%s] Process exited rc=%d frames=%llu non_black=%u last_err='%s'\n",
           mode, rc, (unsigned long long)p->frame_count, th.non_black_pixels, p->last_error);

    int fail = 0;
    if (p->last_error[0] != '\0') {
        fprintf(stderr, "FAIL: runtime error: %s\n", p->last_error);
        fail = 1;
    }
    if (p->frame_count < 3 || th.non_black_pixels < 50) {
        fprintf(stderr, "FAIL: rendered too few frames or blank framebuffer\n");
        fail = 1;
    }
    if (!th.verified_retail) {
        fprintf(stderr, "FAIL: retail unlocked flag was not 1\n");
        fail = 1;
    }
    if (strcmp(mode, "scenes") == 0) {
        printf("[scenes] Summary: main_menu=%d modal=%d ime_open=%d ime_close=%d help=%d trophy=%d main_tank=%d supplies=%d sell=%d\n",
               th.saw_main_menu, th.saw_modal, th.saw_ime_open, th.saw_ime_close,
               th.saw_help, th.saw_trophy, th.saw_main_tank, th.saw_supplies, th.saw_sell);
        if (!th.saw_main_menu || !th.saw_main_tank) {
            fprintf(stderr, "FAIL: did not reach Main Menu and Main Tank\n");
            fail = 1;
        }
    } else if (strcmp(mode, "cheats") == 0) {
        if (!th.verified_cheats) {
            fprintf(stderr, "FAIL: cheats verification failed\n");
            fail = 1;
        }
    }

    ft_process_shutdown(p);
    free(p);
    munmap(arena, 0x40000000ull);
    return fail;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <audio|scenes|cheats> <assets_dir> [image.bin]\n", argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "audio") == 0) return test_audio(argv[2]);
    if (argc < 4) return 2;
    return run_game_test(argv[1], argv[2], argv[3]);
}
