#include "recomp_runtime.h"
#include "ft_images.h"
#include "ft_runtime.h"
#include <stdio.h>
#include <stdlib.h>

void ft_exe_dispatch(CpuContext* ctx, uint32_t va);

void recomp_dispatch_external(CpuContext* ctx, uint32_t va) {
    FTProcess* p = (FTProcess*)ctx;
    if (!ft_dispatch_external(p, va)) {
        recomp_unimplemented(ctx, va, "unresolved indirect call target");
    }
}

void recomp_dispatch(CpuContext* ctx, uint32_t va) {
    if (va - FT_EXE_IMAGE_BASE < FT_EXE_IMAGE_SIZE) {
        ft_exe_dispatch(ctx, va);
    } else {
        recomp_dispatch_external(ctx, va);
    }
}

void recomp_import_call(CpuContext* ctx, uint32_t iat_va, const char* dll, const char* sym) {
    (void)iat_va;
    FTProcess* p = (FTProcess*)ctx;
    if (ft_sdl_call(p, dll, sym)) return;
    if (ft_fmod_call(p, dll, sym)) return;
    if (ft_win32_call(p, dll, sym)) return;
    char msg[256];
    snprintf(msg, sizeof(msg), "unimplemented import %s!%s", dll ? dll : "?", sym ? sym : "?");
    recomp_unimplemented(ctx, iat_va, msg);
}

void recomp_cpuid(CpuContext* ctx) {
    uint32_t leaf = ctx->eax;
    if (leaf == 0) {
        ctx->eax = 1;
        ctx->ebx = 0x756e6547u; // "Genu"
        ctx->edx = 0x49656e69u; // "ineI"
        ctx->ecx = 0x6c65746eu; // "ntel"
    } else if (leaf == 1) {
        ctx->eax = 0x000006F6u;
        ctx->ebx = 0;
        ctx->ecx = 0;
        // Standard FPU + MMX + SSE + SSE2 bits
        ctx->edx = (1u << 0) | (1u << 15) | (1u << 23) | (1u << 25) | (1u << 26);
    } else {
        ctx->eax = ctx->ebx = ctx->ecx = ctx->edx = 0;
    }
}

void recomp_unimplemented(CpuContext* ctx, uint32_t va, const char* msg) {
    FTProcess* p = (FTProcess*)ctx;
    uint32_t ret0 = (ctx->esp >= FT_STACK_BASE && ctx->esp < FT_STACK_TOP) ? mem_rd32(ctx->mem, ctx->esp) : 0;
    uint32_t ret1 = (ctx->esp + 4 >= FT_STACK_BASE && ctx->esp + 4 < FT_STACK_TOP) ? mem_rd32(ctx->mem, ctx->esp + 4) : 0;
    uint32_t ret2 = (ctx->esp + 8 >= FT_STACK_BASE && ctx->esp + 8 < FT_STACK_TOP) ? mem_rd32(ctx->mem, ctx->esp + 8) : 0;
    snprintf(p->last_error, sizeof(p->last_error), "Trap at 0x%08x (ret=0x%08x esp=0x%08x ecx=0x%08x): %s",
             va, ret0, ctx->esp, ctx->ecx, msg ? msg : "unknown");
    fprintf(stderr, "[FTRecomp] FATAL: %s [stk: %08x %08x %08x]\n", p->last_error, ret0, ret1, ret2);
    if (p->on_error) p->on_error(p->cb_user, p->last_error);
    p->exited = true;
    p->exit_code = -1;
    if (p->exit_jb_valid) {
        longjmp(p->exit_jb, 1);
    }
    abort();
}
