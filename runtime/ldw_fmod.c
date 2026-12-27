#define _GNU_SOURCE
#include "ft_runtime.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_ENCODING
#define MA_NO_GENERATION
#ifndef FT_ANDROID_APP
// Headless host builds don't need OS audio backends unless desired; null backend works cleanly in CI
#define MA_ENABLE_NULL
#endif
#include "miniaudio.h"

#define JAR_XM_IMPLEMENTATION
#include "jar_xm.h"

#ifdef FT_ANDROID_APP
#include <android/log.h>
#define FMOD_LOG(...) __android_log_print(ANDROID_LOG_INFO, "FTAudio", __VA_ARGS__)
#else
#define FMOD_LOG(...) ((void)0)
#endif

#define FMOD_MIX_RATE    44100
#define FMOD_MAX_SAMPLES 128
#define FMOD_MAX_CHANS   32
#define FMOD_MAX_SONGS   8
#define FMOD_MAX_STREAMS 8

// FMOD 3.x mode flags
#define FSOUND_LOOP_OFF    0x00000001u
#define FSOUND_LOOP_NORMAL 0x00000002u

typedef struct {
    bool used;
    float* pcm;      // stereo interleaved float @ 44100 Hz
    uint64_t frames;
    bool looping;
} FTSample;

typedef struct {
    bool active;
    int sample_idx;
    uint64_t pos;
    float volume;    // 0.0 .. 1.0
    bool looping;
} FTChannel;

typedef struct {
    bool used;
    jar_xm_context_t* xm;
    bool playing;
    bool looping;
    float volume;    // 0.0 .. 1.0
} FTSong;

typedef struct {
    bool used;
    float* pcm;
    uint64_t frames;
    uint64_t pos;
    bool playing;
    bool looping;
    float volume;
} FTStream;

typedef struct {
    pthread_mutex_t lock;
    ma_device device;
    bool device_started;
    bool initialized;
    bool paused;
    bool muted;
    float sfx_master_vol; // 0.0 .. 1.0
    FTSample samples[FMOD_MAX_SAMPLES];
    FTChannel chans[FMOD_MAX_CHANS];
    FTSong songs[FMOD_MAX_SONGS];
    FTStream streams[FMOD_MAX_STREAMS];
    float xm_tmp[4096 * 2];
} FTAudioState;

static void fmod_mix_callback(ma_device* dev, void* output, const void* input, ma_uint32 frame_count) {
    (void)input;
    FTAudioState* a = (FTAudioState*)dev->pUserData;
    float* out = (float*)output;
    memset(out, 0, (size_t)frame_count * 2u * sizeof(float));
    if (!a || a->paused || a->muted) return;

    pthread_mutex_lock(&a->lock);

    // 1. Mix active XM tracker music
    for (int i = 0; i < FMOD_MAX_SONGS; i++) {
        FTSong* s = &a->songs[i];
        if (!s->used || !s->playing || !s->xm) continue;
        ma_uint32 done = 0;
        while (done < frame_count) {
            ma_uint32 chunk = frame_count - done;
            if (chunk > 4096) chunk = 4096;
            jar_xm_generate_samples(s->xm, a->xm_tmp, chunk);
            float vol = s->volume;
            for (ma_uint32 k = 0; k < chunk * 2u; k++) {
                out[done * 2u + k] += a->xm_tmp[k] * vol;
            }
            if (!s->looping && jar_xm_get_loop_count(s->xm) > 0) {
                s->playing = false;
                break;
            }
            done += chunk;
        }
    }

    // 2. Mix active streams
    for (int i = 0; i < FMOD_MAX_STREAMS; i++) {
        FTStream* st = &a->streams[i];
        if (!st->used || !st->playing || !st->pcm || st->frames == 0) continue;
        float vol = st->volume;
        for (ma_uint32 f = 0; f < frame_count; f++) {
            if (st->pos >= st->frames) {
                if (st->looping) st->pos = 0;
                else { st->playing = false; break; }
            }
            out[f * 2u + 0u] += st->pcm[st->pos * 2u + 0u] * vol;
            out[f * 2u + 1u] += st->pcm[st->pos * 2u + 1u] * vol;
            st->pos++;
        }
    }

    // 3. Mix active SFX channels
    float sfx_master = a->sfx_master_vol;
    for (int i = 0; i < FMOD_MAX_CHANS; i++) {
        FTChannel* ch = &a->chans[i];
        if (!ch->active) continue;
        if (ch->sample_idx < 0 || ch->sample_idx >= FMOD_MAX_SAMPLES || !a->samples[ch->sample_idx].used) {
            ch->active = false;
            continue;
        }
        FTSample* smp = &a->samples[ch->sample_idx];
        if (!smp->pcm || smp->frames == 0) { ch->active = false; continue; }
        float vol = ch->volume * sfx_master;
        for (ma_uint32 f = 0; f < frame_count; f++) {
            if (ch->pos >= smp->frames) {
                if (ch->looping) ch->pos = 0;
                else { ch->active = false; break; }
            }
            out[f * 2u + 0u] += smp->pcm[ch->pos * 2u + 0u] * vol;
            out[f * 2u + 1u] += smp->pcm[ch->pos * 2u + 1u] * vol;
            ch->pos++;
        }
    }

    pthread_mutex_unlock(&a->lock);

    // Soft-clip master bus
    for (ma_uint32 k = 0; k < frame_count * 2u; k++) {
        float v = out[k];
        if (v > 1.0f) v = 1.0f;
        else if (v < -1.0f) v = -1.0f;
        out[k] = v;
    }
}

static bool decode_pcm_mem(const uint8_t* data, size_t size, float** out_pcm, uint64_t* out_frames) {
    *out_pcm = NULL;
    *out_frames = 0;
    ma_decoder_config cfg = ma_decoder_config_init(ma_format_f32, 2, FMOD_MIX_RATE);
    ma_decoder dec;
    if (ma_decoder_init_memory(data, size, &cfg, &dec) != MA_SUCCESS) return false;
    ma_uint64 cap = 44100;
    float* buf = (float*)malloc((size_t)cap * 2u * sizeof(float));
    ma_uint64 total = 0;
    while (buf) {
        if (total + 4096 > cap) {
            cap *= 2;
            float* nb = (float*)realloc(buf, (size_t)cap * 2u * sizeof(float));
            if (!nb) { free(buf); buf = NULL; break; }
            buf = nb;
        }
        ma_uint64 got = 0;
        ma_result r = ma_decoder_read_pcm_frames(&dec, buf + total * 2u, 4096, &got);
        total += got;
        if (got == 0 || r != MA_SUCCESS) break;
    }
    ma_decoder_uninit(&dec);
    if (!buf || total == 0) { free(buf); return false; }
    *out_pcm = buf;
    *out_frames = total;
    return true;
}

void ft_fmod_init(FTProcess* p) {
    FTAudioState* a = (FTAudioState*)calloc(1, sizeof(FTAudioState));
    if (!a) return;
    pthread_mutex_init(&a->lock, NULL);
    a->sfx_master_vol = 1.0f;
    a->muted = p->muted;
    p->audio_state = a;
}

static void fmod_start_device(FTProcess* p) {
    FTAudioState* a = (FTAudioState*)p->audio_state;
    if (!a || a->device_started) return;
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_f32;
    cfg.playback.channels = 2;
    cfg.sampleRate = FMOD_MIX_RATE;
    cfg.dataCallback = fmod_mix_callback;
    cfg.pUserData = a;
#ifndef FT_ANDROID_APP
    if (p->headless_fast) {
        // Keep headless CI completely silent and deterministic without touching ALSA/Pulse
        a->initialized = true;
        return;
    }
#endif
    if (ma_device_init(NULL, &cfg, &a->device) == MA_SUCCESS) {
        if (ma_device_start(&a->device) == MA_SUCCESS) {
            a->device_started = true;
            FMOD_LOG("miniaudio playback started @ %d Hz stereo", FMOD_MIX_RATE);
        } else {
            ma_device_uninit(&a->device);
        }
    }
    a->initialized = true;
}

void ft_fmod_set_paused(FTProcess* p, bool paused) {
    FTAudioState* a = (FTAudioState*)p->audio_state;
    if (!a) return;
    a->paused = paused;
}

void ft_fmod_set_muted(FTProcess* p, bool muted) {
    p->muted = muted;
    FTAudioState* a = (FTAudioState*)p->audio_state;
    if (a) a->muted = muted;
}

void ft_fmod_shutdown(FTProcess* p) {
    FTAudioState* a = (FTAudioState*)p->audio_state;
    if (!a) return;
    if (a->device_started) {
        ma_device_uninit(&a->device);
        a->device_started = false;
    }
    pthread_mutex_lock(&a->lock);
    for (int i = 0; i < FMOD_MAX_SAMPLES; i++) {
        free(a->samples[i].pcm);
        a->samples[i].pcm = NULL;
        a->samples[i].used = false;
    }
    for (int i = 0; i < FMOD_MAX_SONGS; i++) {
        if (a->songs[i].xm) jar_xm_free_context(a->songs[i].xm);
        a->songs[i].xm = NULL;
        a->songs[i].used = false;
    }
    for (int i = 0; i < FMOD_MAX_STREAMS; i++) {
        free(a->streams[i].pcm);
        a->streams[i].pcm = NULL;
        a->streams[i].used = false;
    }
    pthread_mutex_unlock(&a->lock);
    pthread_mutex_destroy(&a->lock);
    free(a);
    p->audio_state = NULL;
}

// Helper for host unit test: render N frames of an XM buffer directly
bool ft_fmod_test_decode_xm(const uint8_t* data, size_t size, float* out_stereo, uint32_t frames) {
    jar_xm_context_t* xm = NULL;
    if (jar_xm_create_context_safe(&xm, (const char*)data, size, FMOD_MIX_RATE) != 0 || !xm) {
        return false;
    }
    jar_xm_generate_samples(xm, out_stereo, frames);
    jar_xm_free_context(xm);
    return true;
}

static inline uint32_t arg_u32(CpuContext* c, uint32_t idx) {
    return mem_rd32(c->mem, c->esp + 4u + idx * 4u);
}

static inline void ret_stdcall(CpuContext* c, uint32_t nargs, uint32_t retval) {
    c->eax = retval;
    c->esp += 4u + nargs * 4u;
}

#define FMOD_SAMPLE_HANDLE_BASE 0x51000000u
#define FMOD_SONG_HANDLE_BASE   0x52000000u
#define FMOD_STREAM_HANDLE_BASE 0x53000000u

bool ft_fmod_call(FTProcess* p, const char* dll, const char* sym) {
    if (strcasecmp(dll, "fmod.dll") != 0) return false;
    CpuContext* c = &p->cpu;
    FTAudioState* a = (FTAudioState*)p->audio_state;

    if (!strcmp(sym, "_FSOUND_Init@12")) {
        fmod_start_device(p);
        ret_stdcall(c, 3, 1u);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_Close@0")) {
        ret_stdcall(c, 0, 0u);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_Sample_Load@20")) {
        const char* path = (const char*)(c->mem + arg_u32(c, 1));
        uint32_t mode = arg_u32(c, 2);
        uint32_t handle = 0;
        uint8_t* buf = NULL;
        size_t sz = 0;
        if (a && path && ft_vfs_read_all(p, path, &buf, &sz)) {
            float* pcm = NULL;
            uint64_t frames = 0;
            if (decode_pcm_mem(buf, sz, &pcm, &frames)) {
                pthread_mutex_lock(&a->lock);
                for (int i = 0; i < FMOD_MAX_SAMPLES; i++) {
                    if (!a->samples[i].used) {
                        a->samples[i].used = true;
                        a->samples[i].pcm = pcm;
                        a->samples[i].frames = frames;
                        a->samples[i].looping = (mode & FSOUND_LOOP_NORMAL) != 0;
                        handle = FMOD_SAMPLE_HANDLE_BASE + (uint32_t)i;
                        break;
                    }
                }
                pthread_mutex_unlock(&a->lock);
                if (!handle) free(pcm);
            }
            free(buf);
        }
        ret_stdcall(c, 5, handle);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_Sample_Free@4")) {
        uint32_t h = arg_u32(c, 0);
        if (a && h >= FMOD_SAMPLE_HANDLE_BASE && h < FMOD_SAMPLE_HANDLE_BASE + FMOD_MAX_SAMPLES) {
            int idx = (int)(h - FMOD_SAMPLE_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            for (int ch = 0; ch < FMOD_MAX_CHANS; ch++) {
                if (a->chans[ch].sample_idx == idx) a->chans[ch].active = false;
            }
            free(a->samples[idx].pcm);
            a->samples[idx].pcm = NULL;
            a->samples[idx].used = false;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, 0u);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_Sample_SetMode@8")) {
        uint32_t h = arg_u32(c, 0), mode = arg_u32(c, 1);
        if (a && h >= FMOD_SAMPLE_HANDLE_BASE && h < FMOD_SAMPLE_HANDLE_BASE + FMOD_MAX_SAMPLES) {
            int idx = (int)(h - FMOD_SAMPLE_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            a->samples[idx].looping = (mode & FSOUND_LOOP_NORMAL) != 0;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_PlaySound@8")) {
        int32_t req_ch = (int32_t)arg_u32(c, 0);
        uint32_t h = arg_u32(c, 1);
        int32_t out_ch = -1;
        if (a && h >= FMOD_SAMPLE_HANDLE_BASE && h < FMOD_SAMPLE_HANDLE_BASE + FMOD_MAX_SAMPLES) {
            int sidx = (int)(h - FMOD_SAMPLE_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            if (a->samples[sidx].used) {
                int slot = (req_ch >= 0 && req_ch < FMOD_MAX_CHANS) ? req_ch : -1;
                if (slot < 0) {
                    for (int i = 0; i < FMOD_MAX_CHANS; i++) {
                        if (!a->chans[i].active) { slot = i; break; }
                    }
                    if (slot < 0) slot = 0;
                }
                a->chans[slot].active = true;
                a->chans[slot].sample_idx = sidx;
                a->chans[slot].pos = 0;
                a->chans[slot].volume = 1.0f;
                a->chans[slot].looping = a->samples[sidx].looping;
                out_ch = slot;
            }
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 2, (uint32_t)out_ch);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_StopSound@4")) {
        int32_t ch = (int32_t)arg_u32(c, 0);
        if (a) {
            pthread_mutex_lock(&a->lock);
            if (ch == -3) { // FSOUND_ALL
                for (int i = 0; i < FMOD_MAX_CHANS; i++) a->chans[i].active = false;
            } else if (ch >= 0 && ch < FMOD_MAX_CHANS) {
                a->chans[ch].active = false;
            }
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_IsPlaying@4")) {
        int32_t ch = (int32_t)arg_u32(c, 0);
        uint32_t playing = 0;
        if (a && ch >= 0 && ch < FMOD_MAX_CHANS) {
            pthread_mutex_lock(&a->lock);
            playing = a->chans[ch].active ? 1u : 0u;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, playing);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_SetVolume@8")) {
        int32_t ch = (int32_t)arg_u32(c, 0);
        int32_t vol = (int32_t)arg_u32(c, 1);
        if (vol < 0) vol = 0;
        if (vol > 255) vol = 255;
        if (a) {
            pthread_mutex_lock(&a->lock);
            if (ch == -3) {
                for (int i = 0; i < FMOD_MAX_CHANS; i++) a->chans[i].volume = (float)vol / 255.0f;
            } else if (ch >= 0 && ch < FMOD_MAX_CHANS) {
                a->chans[ch].volume = (float)vol / 255.0f;
            }
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_SetSFXMasterVolume@4")) {
        int32_t vol = (int32_t)arg_u32(c, 0);
        if (vol < 0) vol = 0;
        if (vol > 255) vol = 255;
        if (a) a->sfx_master_vol = (float)vol / 255.0f;
        ret_stdcall(c, 1, 0u);
        return true;
    }

    // ---- FMUSIC (XM tracker: TANKED.XM) ----
    if (!strcmp(sym, "_FMUSIC_LoadSong@4")) {
        const char* path = (const char*)(c->mem + arg_u32(c, 0));
        uint32_t handle = 0;
        uint8_t* buf = NULL;
        size_t sz = 0;
        if (a && path && ft_vfs_read_all(p, path, &buf, &sz)) {
            jar_xm_context_t* xm = NULL;
            if (jar_xm_create_context_safe(&xm, (const char*)buf, sz, FMOD_MIX_RATE) == 0 && xm) {
                pthread_mutex_lock(&a->lock);
                for (int i = 0; i < FMOD_MAX_SONGS; i++) {
                    if (!a->songs[i].used) {
                        a->songs[i].used = true;
                        a->songs[i].xm = xm;
                        a->songs[i].playing = false;
                        a->songs[i].looping = true;
                        a->songs[i].volume = 1.0f;
                        handle = FMOD_SONG_HANDLE_BASE + (uint32_t)i;
                        break;
                    }
                }
                pthread_mutex_unlock(&a->lock);
                if (!handle) jar_xm_free_context(xm);
                else FMOD_LOG("Loaded XM song: %s (%zu bytes)", path, sz);
            }
            free(buf);
        }
        ret_stdcall(c, 1, handle);
        return true;
    }
    if (!strcmp(sym, "_FMUSIC_FreeSong@4")) {
        uint32_t h = arg_u32(c, 0);
        if (a && h >= FMOD_SONG_HANDLE_BASE && h < FMOD_SONG_HANDLE_BASE + FMOD_MAX_SONGS) {
            int idx = (int)(h - FMOD_SONG_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            if (a->songs[idx].xm) jar_xm_free_context(a->songs[idx].xm);
            a->songs[idx].xm = NULL;
            a->songs[idx].used = false;
            a->songs[idx].playing = false;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "_FMUSIC_PlaySong@4")) {
        uint32_t h = arg_u32(c, 0);
        if (a && h >= FMOD_SONG_HANDLE_BASE && h < FMOD_SONG_HANDLE_BASE + FMOD_MAX_SONGS) {
            int idx = (int)(h - FMOD_SONG_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            if (a->songs[idx].used && a->songs[idx].xm) {
                jar_xm_reset(a->songs[idx].xm);
                a->songs[idx].playing = true;
            }
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "_FMUSIC_StopSong@4")) {
        uint32_t h = arg_u32(c, 0);
        if (a && h >= FMOD_SONG_HANDLE_BASE && h < FMOD_SONG_HANDLE_BASE + FMOD_MAX_SONGS) {
            int idx = (int)(h - FMOD_SONG_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            a->songs[idx].playing = false;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "_FMUSIC_StopAllSongs@0")) {
        if (a) {
            pthread_mutex_lock(&a->lock);
            for (int i = 0; i < FMOD_MAX_SONGS; i++) a->songs[i].playing = false;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 0, 0u);
        return true;
    }
    if (!strcmp(sym, "_FMUSIC_IsPlaying@4")) {
        uint32_t h = arg_u32(c, 0);
        uint32_t playing = 0;
        if (a && h >= FMOD_SONG_HANDLE_BASE && h < FMOD_SONG_HANDLE_BASE + FMOD_MAX_SONGS) {
            int idx = (int)(h - FMOD_SONG_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            playing = (a->songs[idx].used && a->songs[idx].playing) ? 1u : 0u;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, playing);
        return true;
    }
    if (!strcmp(sym, "_FMUSIC_SetLooping@8")) {
        uint32_t h = arg_u32(c, 0), loop = arg_u32(c, 1);
        if (a && h >= FMOD_SONG_HANDLE_BASE && h < FMOD_SONG_HANDLE_BASE + FMOD_MAX_SONGS) {
            int idx = (int)(h - FMOD_SONG_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            a->songs[idx].looping = (loop != 0);
            if (a->songs[idx].xm) jar_xm_set_max_loop_count(a->songs[idx].xm, loop ? 0 : 1);
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 2, 1u);
        return true;
    }
    if (!strcmp(sym, "_FMUSIC_SetMasterVolume@8")) {
        uint32_t h = arg_u32(c, 0);
        int32_t vol = (int32_t)arg_u32(c, 1);
        if (vol < 0) vol = 0;
        if (vol > 256) vol = 256;
        if (a && h >= FMOD_SONG_HANDLE_BASE && h < FMOD_SONG_HANDLE_BASE + FMOD_MAX_SONGS) {
            int idx = (int)(h - FMOD_SONG_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            a->songs[idx].volume = (float)vol / 256.0f;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 2, 1u);
        return true;
    }

    // ---- FSOUND Streams ----
    if (!strcmp(sym, "_FSOUND_Stream_Open@16")) {
        const char* path = (const char*)(c->mem + arg_u32(c, 0));
        uint32_t mode = arg_u32(c, 1);
        uint32_t handle = 0;
        uint8_t* buf = NULL;
        size_t sz = 0;
        if (a && path && ft_vfs_read_all(p, path, &buf, &sz)) {
            float* pcm = NULL;
            uint64_t frames = 0;
            if (decode_pcm_mem(buf, sz, &pcm, &frames)) {
                pthread_mutex_lock(&a->lock);
                for (int i = 0; i < FMOD_MAX_STREAMS; i++) {
                    if (!a->streams[i].used) {
                        a->streams[i].used = true;
                        a->streams[i].pcm = pcm;
                        a->streams[i].frames = frames;
                        a->streams[i].pos = 0;
                        a->streams[i].playing = false;
                        a->streams[i].looping = (mode & FSOUND_LOOP_NORMAL) != 0;
                        a->streams[i].volume = 1.0f;
                        handle = FMOD_STREAM_HANDLE_BASE + (uint32_t)i;
                        break;
                    }
                }
                pthread_mutex_unlock(&a->lock);
                if (!handle) free(pcm);
            }
            free(buf);
        }
        ret_stdcall(c, 4, handle);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_Stream_Play@8")) {
        uint32_t h = arg_u32(c, 1);
        int32_t ch = -1;
        if (a && h >= FMOD_STREAM_HANDLE_BASE && h < FMOD_STREAM_HANDLE_BASE + FMOD_MAX_STREAMS) {
            int idx = (int)(h - FMOD_STREAM_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            a->streams[idx].pos = 0;
            a->streams[idx].playing = true;
            ch = FMOD_MAX_CHANS + idx;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 2, (uint32_t)ch);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_Stream_Stop@4")) {
        uint32_t h = arg_u32(c, 0);
        if (a && h >= FMOD_STREAM_HANDLE_BASE && h < FMOD_STREAM_HANDLE_BASE + FMOD_MAX_STREAMS) {
            int idx = (int)(h - FMOD_STREAM_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            a->streams[idx].playing = false;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_Stream_Close@4")) {
        uint32_t h = arg_u32(c, 0);
        if (a && h >= FMOD_STREAM_HANDLE_BASE && h < FMOD_STREAM_HANDLE_BASE + FMOD_MAX_STREAMS) {
            int idx = (int)(h - FMOD_STREAM_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            free(a->streams[idx].pcm);
            a->streams[idx].pcm = NULL;
            a->streams[idx].used = false;
            a->streams[idx].playing = false;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 1, 1u);
        return true;
    }
    if (!strcmp(sym, "_FSOUND_Stream_SetMode@8")) {
        uint32_t h = arg_u32(c, 0), mode = arg_u32(c, 1);
        if (a && h >= FMOD_STREAM_HANDLE_BASE && h < FMOD_STREAM_HANDLE_BASE + FMOD_MAX_STREAMS) {
            int idx = (int)(h - FMOD_STREAM_HANDLE_BASE);
            pthread_mutex_lock(&a->lock);
            a->streams[idx].looping = (mode & FSOUND_LOOP_NORMAL) != 0;
            pthread_mutex_unlock(&a->lock);
        }
        ret_stdcall(c, 2, 1u);
        return true;
    }

    return false;
}
