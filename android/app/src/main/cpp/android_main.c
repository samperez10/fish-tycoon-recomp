#define _GNU_SOURCE
#include "ft_runtime.h"
#include "ft_images.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "FTAndroid", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "FTAndroid", __VA_ARGS__)

typedef struct {
    bool running;
    bool paused;
    bool aspect_fill;
    bool muted;
    int32_t ime_inset_px;

    char save_dir[512];
    jobject asset_mgr_global;
    AAssetManager* asset_mgr;

    uint8_t* arena;
    FTProcess proc;

    // Triple-buffered 800x600 RGBA8888 presentation (game thread -> render thread)
    pthread_mutex_t fb_lock;
    pthread_cond_t render_cond;
    uint32_t* fb_front;
    uint32_t* fb_upload;
    uint64_t fb_seq;
    uint64_t gl_uploaded_seq;
    bool render_dirty;

    // EGL / GLES2 surface (owned solely by render thread)
    pthread_mutex_t surf_lock;
    ANativeWindow* pending_win;
    bool win_changed;
    bool win_destroyed;
    int32_t surf_w, surf_h;
    int32_t vp_x, vp_y, vp_w, vp_h; // GL viewport in surface pixels (bottom-left origin)

    pthread_t game_thread;
    pthread_t render_thread;
    bool game_thread_started;
    bool render_thread_started;
} FTAndroidSession;

static FTAndroidSession* g_sess = NULL;
static pthread_mutex_t g_sess_lock = PTHREAD_MUTEX_INITIALIZER;

static void signal_render(FTAndroidSession* s, bool dirty) {
    pthread_mutex_lock(&s->fb_lock);
    if (dirty) s->render_dirty = true;
    pthread_cond_signal(&s->render_cond);
    pthread_mutex_unlock(&s->fb_lock);
}

static void on_game_present(void* user, const uint32_t* rgba, int w, int h) {
    FTAndroidSession* s = (FTAndroidSession*)user;
    if (!s || !rgba || w != FT_SCREEN_W || h != FT_SCREEN_H) return;
    pthread_mutex_lock(&s->fb_lock);
    if (s->fb_front) {
        memcpy(s->fb_front, rgba, (size_t)w * (size_t)h * 4u);
        s->fb_seq++;
        s->render_dirty = true;
        pthread_cond_signal(&s->render_cond);
    }
    pthread_mutex_unlock(&s->fb_lock);
}

static void on_game_error(void* user, const char* msg) {
    (void)user;
    LOGE("Game runtime error: %s", msg ? msg : "unknown");
}

static void compute_viewport(FTAndroidSession* s, int32_t sw, int32_t sh, int32_t* ox, int32_t* oy, int32_t* ow, int32_t* oh) {
    if (sw <= 0 || sh <= 0) { *ox = *oy = 0; *ow = *oh = 1; return; }
    int32_t vx = 0, vy = 0, vw = sw, vh = sh;
    if (!s->aspect_fill) {
        double src_ar = (double)FT_SCREEN_W / (double)FT_SCREEN_H;
        double dst_ar = (double)sw / (double)sh;
        if (dst_ar > src_ar) {
            vh = sh;
            vw = (int32_t)(sh * src_ar + 0.5);
            vx = (sw - vw) / 2;
            vy = 0;
        } else {
            vw = sw;
            vh = (int32_t)(sw / src_ar + 0.5);
            vx = 0;
            vy = (sh - vh) / 2;
        }
    }
    // Pan upward smoothly if Android soft keyboard overlaps the active ldwTextControl!
    int32_t ime_h = s->ime_inset_px;
    int32_t rect[4] = {0};
    if (ime_h > 0 && ft_get_ime_rect(&s->proc, rect)) {
        // rect[3] is bottom Y in 0..600 top-down coordinates
        int32_t field_bottom_px = (int32_t)(((double)(rect[3] + 24) / (double)FT_SCREEN_H) * vh);
        int32_t top_margin = sh - (vy + vh);
        int32_t screen_field_bottom = top_margin + field_bottom_px;
        int32_t visible_bottom = sh - ime_h - 16;
        if (screen_field_bottom > visible_bottom) {
            int32_t shift = screen_field_bottom - visible_bottom;
            if (shift > ime_h) shift = ime_h;
            // In GL bottom-left coordinates, shifting image UP increases vy!
            vy += shift;
        }
    }
    *ox = vx; *oy = vy; *ow = vw; *oh = vh;
}

// ---------------- GLES2 Presenter Thread ----------------
static const char* VS_SRC =
    "attribute vec2 aPos;\n"
    "attribute vec2 aUv;\n"
    "varying vec2 vUv;\n"
    "void main() { vUv = aUv; gl_Position = vec4(aPos, 0.0, 1.0); }\n";

static const char* FS_SRC =
    "precision mediump float;\n"
    "uniform sampler2D uTex;\n"
    "varying vec2 vUv;\n"
    "void main() { gl_FragColor = vec4(texture2D(uTex, vUv).rgb, 1.0); }\n";

static GLuint compile_shader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    return sh;
}

static void* render_thread_fn(void* arg) {
    FTAndroidSession* s = (FTAndroidSession*)arg;
    EGLDisplay dpy = EGL_NO_DISPLAY;
    EGLContext ctx = EGL_NO_CONTEXT;
    EGLSurface surf = EGL_NO_SURFACE;
    EGLConfig cfg = NULL;
    GLuint prog = 0, tex = 0;
    ANativeWindow* cur_win = NULL;

    static const GLfloat quad[] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };

    while (s->running) {
        // Check surface lifecycle updates
        pthread_mutex_lock(&s->surf_lock);
        bool changed = s->win_changed;
        bool destroyed = s->win_destroyed;
        ANativeWindow* next_win = s->pending_win;
        int32_t sw = s->surf_w, sh = s->surf_h;
        s->win_changed = false;
        s->win_destroyed = false;
        if (changed) s->pending_win = NULL;
        pthread_mutex_unlock(&s->surf_lock);

        if (destroyed && surf != EGL_NO_SURFACE) {
            eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
            eglDestroySurface(dpy, surf);
            surf = EGL_NO_SURFACE;
            if (cur_win) { ANativeWindow_release(cur_win); cur_win = NULL; }
        }

        if (changed && next_win) {
            if (surf != EGL_NO_SURFACE) {
                eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
                eglDestroySurface(dpy, surf);
                surf = EGL_NO_SURFACE;
            }
            if (cur_win) { ANativeWindow_release(cur_win); cur_win = NULL; }
            cur_win = next_win;

            if (dpy == EGL_NO_DISPLAY) {
                dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
                eglInitialize(dpy, NULL, NULL);
                const EGLint cfg_attrs[] = {
                    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                    EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                    EGL_NONE
                };
                EGLint ncfg = 0;
                eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg);
                const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
                ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
            }
            surf = eglCreateWindowSurface(dpy, cfg, cur_win, NULL);
            if (surf != EGL_NO_SURFACE && eglMakeCurrent(dpy, surf, surf, ctx)) {
                eglSwapInterval(dpy, 1);
                if (!prog) {
                    GLuint vs = compile_shader(GL_VERTEX_SHADER, VS_SRC);
                    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS_SRC);
                    prog = glCreateProgram();
                    glAttachShader(prog, vs);
                    glAttachShader(prog, fs);
                    glBindAttribLocation(prog, 0, "aPos");
                    glBindAttribLocation(prog, 1, "aUv");
                    glLinkProgram(prog);
                    glDeleteShader(vs);
                    glDeleteShader(fs);
                    glGenTextures(1, &tex);
                    glBindTexture(GL_TEXTURE_2D, tex);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, FT_SCREEN_W, FT_SCREEN_H, 0,
                                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                }
                s->gl_uploaded_seq = 0;
                signal_render(s, true);
            }
        }

        // Wait for dirty frame or surface change
        bool do_draw = false;
        bool need_upload = false;
        pthread_mutex_lock(&s->fb_lock);
        while (s->running && !s->render_dirty && !s->win_changed && !s->win_destroyed) {
            pthread_cond_wait(&s->render_cond, &s->fb_lock);
        }
        if (s->running && s->render_dirty && surf != EGL_NO_SURFACE && !s->paused) {
            s->render_dirty = false;
            do_draw = true;
            if (s->fb_seq != s->gl_uploaded_seq && s->fb_front && s->fb_upload) {
                memcpy(s->fb_upload, s->fb_front, (size_t)FT_SCREEN_W * FT_SCREEN_H * 4u);
                s->gl_uploaded_seq = s->fb_seq;
                need_upload = true;
            }
        } else {
            s->render_dirty = false;
        }
        pthread_mutex_unlock(&s->fb_lock);

        if (do_draw && surf != EGL_NO_SURFACE) {
            int32_t vx, vy, vw, vh;
            compute_viewport(s, sw, sh, &vx, &vy, &vw, &vh);
            s->vp_x = vx; s->vp_y = vy; s->vp_w = vw; s->vp_h = vh;

            glBindTexture(GL_TEXTURE_2D, tex);
            if (need_upload) {
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, FT_SCREEN_W, FT_SCREEN_H,
                                GL_RGBA, GL_UNSIGNED_BYTE, s->fb_upload);
            }
            glViewport(0, 0, sw, sh);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);

            glViewport(vx, vy, vw, vh);
            glUseProgram(prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, tex);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), quad);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), quad + 2);
            glEnableVertexAttribArray(0);
            glEnableVertexAttribArray(1);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            eglSwapBuffers(dpy, surf);
        }
    }

    if (dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (tex) glDeleteTextures(1, &tex);
        if (prog) glDeleteProgram(prog);
        if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
        if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
        eglTerminate(dpy);
    }
    if (cur_win) ANativeWindow_release(cur_win);
    return NULL;
}

// ---------------- Game Execution Thread ----------------
static void* game_thread_fn(void* arg) {
    FTAndroidSession* s = (FTAndroidSession*)arg;
    LOGI("Game thread started (save_dir=%s)", s->save_dir);

    // Load PE image.bin from APK assets/ft/exe/image.bin
    AAsset* img_asset = AAssetManager_open(s->asset_mgr, "ft/exe/image.bin", AASSET_MODE_BUFFER);
    if (!img_asset) {
        snprintf(s->proc.last_error, sizeof(s->proc.last_error), "Missing APK asset ft/exe/image.bin");
        s->proc.exited = true;
        return NULL;
    }
    size_t img_sz = (size_t)AAsset_getLength(img_asset);
    uint8_t* img_buf = (uint8_t*)malloc(img_sz);
    if (img_buf) {
        AAsset_read(img_asset, img_buf, img_sz);
        ft_process_load_image(&s->proc, img_buf, img_sz);
        free(img_buf);
    }
    AAsset_close(img_asset);

    int rc = ft_process_run(&s->proc);
    LOGI("Game thread exited rc=%d frames=%llu", rc, (unsigned long long)s->proc.frame_count);
    return NULL;
}

// ---------------- JNI Entry Points ----------------
static FTAndroidSession* get_sess(jlong sid) {
    if (sid == 0 || (FTAndroidSession*)(intptr_t)sid != g_sess) return NULL;
    return g_sess;
}

JNIEXPORT jlong JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeStartGame(
    JNIEnv* env, jobject thiz,
    jobject asset_mgr, jstring j_save_dir,
    jobject surface, jint surf_w, jint surf_h,
    jboolean aspect_fill, jboolean muted
) {
    (void)thiz;
    pthread_mutex_lock(&g_sess_lock);
    if (g_sess) {
        pthread_mutex_unlock(&g_sess_lock);
        return (jlong)(intptr_t)g_sess;
    }

    FTAndroidSession* s = (FTAndroidSession*)calloc(1, sizeof(FTAndroidSession));
    if (!s) { pthread_mutex_unlock(&g_sess_lock); return 0; }

    s->arena = (uint8_t*)mmap(NULL, 0x40000000ull, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (s->arena == MAP_FAILED) {
        free(s);
        pthread_mutex_unlock(&g_sess_lock);
        return 0;
    }

    const char* sd = (*env)->GetStringUTFChars(env, j_save_dir, NULL);
    snprintf(s->save_dir, sizeof(s->save_dir), "%s", sd ? sd : "");
    if (sd) (*env)->ReleaseStringUTFChars(env, j_save_dir, sd);

    s->asset_mgr_global = (*env)->NewGlobalRef(env, asset_mgr);
    s->asset_mgr = AAssetManager_fromJava(env, s->asset_mgr_global);
    s->aspect_fill = aspect_fill;
    s->muted = muted;
    s->surf_w = surf_w;
    s->surf_h = surf_h;
    s->running = true;

    pthread_mutex_init(&s->fb_lock, NULL);
    pthread_cond_init(&s->render_cond, NULL);
    pthread_mutex_init(&s->surf_lock, NULL);

    s->fb_front = (uint32_t*)calloc((size_t)FT_SCREEN_W * FT_SCREEN_H, sizeof(uint32_t));
    s->fb_upload = (uint32_t*)calloc((size_t)FT_SCREEN_W * FT_SCREEN_H, sizeof(uint32_t));

    ft_process_init(&s->proc, s->arena, "", s->save_dir, s->asset_mgr);
    // On touch devices, hide the floating idle open-hand cursor automatically when no finger is down/dragging
    s->proc.hide_idle_cursor = true;
    ft_set_muted(&s->proc, muted);
    s->proc.on_present = on_game_present;
    s->proc.on_error = on_game_error;
    s->proc.cb_user = s;

    if (surface) {
        s->pending_win = ANativeWindow_fromSurface(env, surface);
        s->win_changed = true;
    }

    g_sess = s;
    pthread_create(&s->render_thread, NULL, render_thread_fn, s);
    s->render_thread_started = true;
    pthread_create(&s->game_thread, NULL, game_thread_fn, s);
    s->game_thread_started = true;

    pthread_mutex_unlock(&g_sess_lock);
    return (jlong)(intptr_t)s;
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSurfaceCreated(JNIEnv* env, jobject thiz, jlong sid, jobject surface, jint w, jint h) {
    (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s) return;
    ANativeWindow* win = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    pthread_mutex_lock(&s->surf_lock);
    if (s->pending_win) ANativeWindow_release(s->pending_win);
    s->pending_win = win;
    s->surf_w = w;
    s->surf_h = h;
    s->win_changed = true;
    s->win_destroyed = false;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSurfaceChanged(JNIEnv* env, jobject thiz, jlong sid, jint w, jint h) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    s->surf_w = w;
    s->surf_h = h;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSurfaceDestroyed(JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s) return;
    pthread_mutex_lock(&s->surf_lock);
    if (s->pending_win) { ANativeWindow_release(s->pending_win); s->pending_win = NULL; }
    s->win_destroyed = true;
    s->win_changed = false;
    pthread_mutex_unlock(&s->surf_lock);
    signal_render(s, false);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSetPaused(JNIEnv* env, jobject thiz, jlong sid, jboolean paused) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s) return;
    s->paused = paused;
    if (paused) ft_request_autosave(&s->proc);
    ft_set_paused(&s->proc, paused);
    if (!paused) signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSetDisplayOptions(
    JNIEnv* env, jobject thiz, jlong sid, jboolean aspect_fill, jboolean muted
) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s) return;
    s->aspect_fill = aspect_fill;
    s->muted = muted;
    ft_set_muted(&s->proc, muted);
    signal_render(s, true);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSetImeInset(JNIEnv* env, jobject thiz, jlong sid, jint ime_px) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s) return;
    if (s->ime_inset_px != ime_px) {
        s->ime_inset_px = ime_px;
        signal_render(s, true);
    }
}

JNIEXPORT jint JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeMapTouch(JNIEnv* env, jobject thiz, jlong sid, jfloat sx, jfloat sy) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s || s->vp_w <= 0 || s->vp_h <= 0 || s->surf_h <= 0) return (400 << 16) | 300;
    // Convert Android top-down sy to GL bottom-up y, then map into 800x600 top-down game coords
    float gl_y = (float)s->surf_h - sy;
    float u = (sx - (float)s->vp_x) / (float)s->vp_w;
    float v = 1.0f - (gl_y - (float)s->vp_y) / (float)s->vp_h;
    int gx = (int)(u * (float)FT_SCREEN_W);
    int gy = (int)(v * (float)FT_SCREEN_H);
    if (gx < 0) gx = 0; else if (gx >= FT_SCREEN_W) gx = FT_SCREEN_W - 1;
    if (gy < 0) gy = 0; else if (gy >= FT_SCREEN_H) gy = FT_SCREEN_H - 1;
    return ((gx & 0xFFFF) << 16) | (gy & 0xFFFF);
}

JNIEXPORT jboolean JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeGetViewportRect(JNIEnv* env, jobject thiz, jlong sid, jintArray out_rect) {
    (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s || !out_rect || s->vp_w <= 0 || s->vp_h <= 0 || s->surf_h <= 0) return JNI_FALSE;
    jint vals[4];
    vals[0] = s->vp_x;
    vals[1] = s->surf_h - (s->vp_y + s->vp_h);
    vals[2] = s->vp_x + s->vp_w;
    vals[3] = s->surf_h - s->vp_y;
    (*env)->SetIntArrayRegion(env, out_rect, 0, 4, vals);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSendMouseMove(JNIEnv* env, jobject thiz, jlong sid, jint gx, jint gy) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (s) ft_inject_mouse_move(&s->proc, gx, gy);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSendMouseButton(JNIEnv* env, jobject thiz, jlong sid, jint btn, jboolean down, jint gx, jint gy) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (s) ft_inject_mouse_button(&s->proc, btn, down, gx, gy);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSendKey(JNIEnv* env, jobject thiz, jlong sid, jint sdl_sym, jboolean down, jint unicode) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (s) ft_inject_key(&s->proc, sdl_sym, down, (uint16_t)unicode);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSendChar(JNIEnv* env, jobject thiz, jlong sid, jint ch) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (s) ft_inject_char(&s->proc, (uint16_t)ch);
}

JNIEXPORT jint JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeGetUiState(JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    return s ? (jint)ft_get_ui_state(&s->proc) : 0;
}

JNIEXPORT jstring JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeGetLastError(JNIEnv* env, jobject thiz, jlong sid) {
    (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (!s || !s->proc.last_error[0]) return NULL;
    return (*env)->NewStringUTF(env, s->proc.last_error);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSetCheatsEnabled(JNIEnv* env, jobject thiz, jlong sid, jboolean enabled) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (s) ft_set_cheats_enabled(&s->proc, enabled);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeSetCheatFlag(JNIEnv* env, jobject thiz, jlong sid, jint flag, jboolean on) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (s) ft_set_cheat_flag(&s->proc, (uint32_t)flag, on);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeTriggerCheatAction(JNIEnv* env, jobject thiz, jlong sid, jint action_bit) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (s) ft_trigger_cheat_action(&s->proc, (uint32_t)action_bit);
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeRequestQuit(JNIEnv* env, jobject thiz, jlong sid) {
    (void)env; (void)thiz;
    FTAndroidSession* s = get_sess(sid);
    if (s) {
        ft_request_autosave(&s->proc);
        ft_set_paused(&s->proc, false);
        ft_request_quit(&s->proc);
    }
}

JNIEXPORT void JNICALL
Java_com_fishtycoon_recomp_MainActivity_nativeShutdown(JNIEnv* env, jobject thiz) {
    (void)thiz;
    pthread_mutex_lock(&g_sess_lock);
    FTAndroidSession* s = g_sess;
    g_sess = NULL;
    pthread_mutex_unlock(&g_sess_lock);
    if (!s) return;

    s->running = false;
    ft_set_paused(&s->proc, false);
    ft_request_quit(&s->proc);
    signal_render(s, false);

    if (s->game_thread_started) pthread_join(s->game_thread, NULL);
    if (s->render_thread_started) pthread_join(s->render_thread, NULL);

    ft_process_shutdown(&s->proc);
    free(s->fb_front);
    free(s->fb_upload);
    if (s->arena && s->arena != MAP_FAILED) munmap(s->arena, 0x40000000ull);
    if (s->asset_mgr_global) (*env)->DeleteGlobalRef(env, s->asset_mgr_global);
    pthread_mutex_destroy(&s->fb_lock);
    pthread_cond_destroy(&s->render_cond);
    pthread_mutex_destroy(&s->surf_lock);
    free(s);
}
