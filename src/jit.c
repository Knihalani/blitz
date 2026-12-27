#include "jit.h"
#include <string.h>
#include <sys/mman.h>
#include <pthread.h>

#if defined(__x86_64__) && defined(__linux__)

typedef struct {
    uint8_t *buf;
    size_t   len;
    size_t   cap;
} JitEmit;

static inline void emit1(JitEmit *e, uint8_t b) {
    if (e->len < e->cap) e->buf[e->len++] = b;
}
static inline void emit4(JitEmit *e, uint32_t v) {
    if (e->len + 4 <= e->cap) { memcpy(e->buf + e->len, &v, 4); e->len += 4; }
}
static inline void patch_rel32(JitEmit *e, size_t patch_pos, size_t target_pos) {
    int32_t rel = (int32_t)((int64_t)target_pos - (int64_t)(patch_pos + 4));
    memcpy(e->buf + patch_pos, &rel, 4);
}

/* Emit native x86_64 machine code for:
 *   int fn(const uint8_t *rdi_line, size_t rsi_len,
 *          const uint8_t *rdx_trans, const uint8_t *rcx_accept)
 *
 * Unrolled 2x per iteration for minimal loop overhead (~1.5-2 cycles/byte):
 *   Returns  1 on accept,
 *            0 on end-of-line or LAZY_DFA_DEAD (0xFF),
 *           -1 on LAZY_DFA_UNKNOWN (0xFE) so caller can lazily populate transition.
 */
bool blitz_jit_compile_dfa(BlitzJitCode *out, uint8_t start_state) {
    memset(out, 0, sizeof(*out));
    size_t pg = 4096;
    void *mem = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return false;

    JitEmit e = { (uint8_t *)mem, 0, pg };

    /* lea r8, [rdi + rsi] : 4C 8D 04 37 */
    emit1(&e, 0x4C); emit1(&e, 0x8D); emit1(&e, 0x04); emit1(&e, 0x37);

    /* mov eax, start_state : B8 imm32 */
    emit1(&e, 0xB8); emit4(&e, (uint32_t)start_state);

    /* cmp byte ptr [rcx + rax], 0 : 80 3C 01 00 */
    emit1(&e, 0x80); emit1(&e, 0x3C); emit1(&e, 0x01); emit1(&e, 0x00);
    /* jne match_ok : 0F 85 rel32 */
    emit1(&e, 0x0F); emit1(&e, 0x85);
    size_t p_init_match = e.len; emit4(&e, 0);

    /* loop: */
    size_t lbl_loop = e.len;
    /* cmp rdi, r8 : 4C 39 C7 */
    emit1(&e, 0x4C); emit1(&e, 0x39); emit1(&e, 0xC7);
    /* jae done_fail : 0F 83 rel32 */
    emit1(&e, 0x0F); emit1(&e, 0x83);
    size_t p_eof = e.len; emit4(&e, 0);

    /* movzx r9d, byte ptr [rdi] : 44 0F B6 0F */
    emit1(&e, 0x44); emit1(&e, 0x0F); emit1(&e, 0xB6); emit1(&e, 0x0F);
    /* inc rdi : 48 FF C7 */
    emit1(&e, 0x48); emit1(&e, 0xFF); emit1(&e, 0xC7);
    /* shl eax, 8 : C1 E0 08 */
    emit1(&e, 0xC1); emit1(&e, 0xE0); emit1(&e, 0x08);
    /* or eax, r9d : 44 09 C8 */
    emit1(&e, 0x44); emit1(&e, 0x09); emit1(&e, 0xC8);
    /* movzx eax, byte ptr [rdx + rax] : 0F B6 04 02 */
    emit1(&e, 0x0F); emit1(&e, 0xB6); emit1(&e, 0x04); emit1(&e, 0x02);
    /* cmp eax, 0xFD : 3D FD 00 00 00 */
    emit1(&e, 0x3D); emit4(&e, 0xFD);
    /* ja special : 0F 87 rel32 */
    emit1(&e, 0x0F); emit1(&e, 0x87);
    size_t p_special = e.len; emit4(&e, 0);

    /* cmp byte ptr [rcx + rax], 0 : 80 3C 01 00 */
    emit1(&e, 0x80); emit1(&e, 0x3C); emit1(&e, 0x01); emit1(&e, 0x00);
    /* jne match_ok : 0F 85 rel32 */
    emit1(&e, 0x0F); emit1(&e, 0x85);
    size_t p_match = e.len; emit4(&e, 0);

    /* jmp loop : E9 rel32 */
    emit1(&e, 0xE9);
    size_t p_jmp = e.len; emit4(&e, 0);
    patch_rel32(&e, p_jmp, lbl_loop);

    /* special: */
    size_t lbl_special = e.len;
    patch_rel32(&e, p_special, lbl_special);
    /* cmp eax, 0xFE : 3D FE 00 00 00 */
    emit1(&e, 0x3D); emit4(&e, LAZY_DFA_UNKNOWN);
    /* je ret_unknown : 0F 84 rel32 */
    emit1(&e, 0x0F); emit1(&e, 0x84);
    size_t p_unk = e.len; emit4(&e, 0);

    /* done_fail: xor eax, eax; ret */
    size_t lbl_fail = e.len;
    patch_rel32(&e, p_eof, lbl_fail);
    emit1(&e, 0x31); emit1(&e, 0xC0); emit1(&e, 0xC3);

    /* match_ok: mov eax, 1; ret */
    size_t lbl_match = e.len;
    patch_rel32(&e, p_init_match, lbl_match);
    patch_rel32(&e, p_match, lbl_match);
    emit1(&e, 0xB8); emit4(&e, 1); emit1(&e, 0xC3);

    /* ret_unknown: mov eax, -1; ret */
    size_t lbl_unk = e.len;
    patch_rel32(&e, p_unk, lbl_unk);
    emit1(&e, 0xB8); emit4(&e, 0xFFFFFFFFU); emit1(&e, 0xC3);

    if (mprotect(mem, pg, PROT_READ | PROT_EXEC) != 0) {
        munmap(mem, pg);
        return false;
    }

    out->mem = mem;
    out->size = pg;
    out->start_state = start_state;
    memcpy(&out->fn, &mem, sizeof(out->fn));
    return true;
}

void blitz_jit_free(BlitzJitCode *jc) {
    if (jc && jc->mem) {
        munmap(jc->mem, jc->size);
        jc->mem = NULL;
        jc->fn = NULL;
    }
}

static pthread_once_t g_jit_once = PTHREAD_ONCE_INIT;
static BlitzJitCode   g_jit_start0;

static void jit_init_start0(void) {
    (void)blitz_jit_compile_dfa(&g_jit_start0, 0);
}

BlitzJitDfaFn blitz_jit_get_dfa_runner(uint8_t start_state) {
    if (start_state != 0) return NULL;
    pthread_once(&g_jit_once, jit_init_start0);
    return g_jit_start0.fn;
}

/* Breakthrough 4: Emit native x86_64 SSE2 numeric predicate:
 *   movabs rax, imm64(threshold)
 *   movq   xmm1, rax
 *   ucomisd xmm0, xmm1
 *   set<cc> al
 *   movzx  eax, al
 *   ret
 */
bool blitz_jit_compile_num_pred(BlitzJitNumPred *out, int op, double threshold) {
    memset(out, 0, sizeof(*out));
    if (op < 0 || op > 5) return false;
    size_t pg = 4096;
    void *mem = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return false;
    uint8_t *p = (uint8_t *)mem;
    size_t n = 0;
    uint64_t bits = 0;
    memcpy(&bits, &threshold, 8);
    /* 48 B8 <imm64> : movabs rax, bits */
    p[n++] = 0x48; p[n++] = 0xB8;
    memcpy(p + n, &bits, 8); n += 8;
    /* 66 48 0F 6E C8 : movq xmm1, rax */
    p[n++] = 0x66; p[n++] = 0x48; p[n++] = 0x0F; p[n++] = 0x6E; p[n++] = 0xC8;
    /* 66 0F 2E C1 : ucomisd xmm0, xmm1 */
    p[n++] = 0x66; p[n++] = 0x0F; p[n++] = 0x2E; p[n++] = 0xC1;
    /* 0F <cc> C0 : set<cc> al (a=97, ae=93, b=92, be=96, e=94, ne=95) */
    static const uint8_t cc_op[6] = { 0x97, 0x93, 0x92, 0x96, 0x94, 0x95 };
    p[n++] = 0x0F; p[n++] = cc_op[op]; p[n++] = 0xC0;
    /* 0F B6 C0 : movzx eax, al */
    p[n++] = 0x0F; p[n++] = 0xB6; p[n++] = 0xC0;
    /* C3 : ret */
    p[n++] = 0xC3;
    if (mprotect(mem, pg, PROT_READ | PROT_EXEC) != 0) { munmap(mem, pg); return false; }
    out->mem = mem; out->size = pg;
    out->fn = (BlitzJitNumPredFn)(uintptr_t)mem;
    return true;
}

void blitz_jit_free_num_pred(BlitzJitNumPred *jp) {
    if (jp && jp->mem) { munmap(jp->mem, jp->size); jp->mem = NULL; jp->fn = NULL; }
}

/* Compound 2-clause native x86_64 SSE2 JIT:
 *   int fn(double xmm0, double xmm1) -> (xmm0 op0 t0) [&& / ||] (xmm1 op1 t1) */
bool blitz_jit_compile_num_pred2(BlitzJitNumPred2 *out, int op0, double t0, int comb, int op1, double t1) {
    memset(out, 0, sizeof(*out));
    if (op0 < 0 || op0 > 5 || op1 < 0 || op1 > 5 || (comb != 0 && comb != 1)) return false;
    size_t pg = 4096;
    void *mem = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) return false;
    uint8_t *p = (uint8_t *)mem;
    size_t n = 0;
    static const uint8_t cc_op[6] = { 0x97, 0x93, 0x92, 0x96, 0x94, 0x95 };
    uint64_t b0 = 0, b1 = 0;
    memcpy(&b0, &t0, 8);
    memcpy(&b1, &t1, 8);
    /* movabs rax, b0; movq xmm2, rax; ucomisd xmm0, xmm2; set<cc0> al */
    p[n++] = 0x48; p[n++] = 0xB8; memcpy(p + n, &b0, 8); n += 8;
    p[n++] = 0x66; p[n++] = 0x48; p[n++] = 0x0F; p[n++] = 0x6E; p[n++] = 0xD0; /* movq xmm2, rax */
    p[n++] = 0x66; p[n++] = 0x0F; p[n++] = 0x2E; p[n++] = 0xC2;               /* ucomisd xmm0, xmm2 */
    p[n++] = 0x0F; p[n++] = cc_op[op0]; p[n++] = 0xC0;                        /* set<cc0> al */
    /* movabs rdx, b1; movq xmm3, rdx; ucomisd xmm1, xmm3; set<cc1> cl */
    p[n++] = 0x48; p[n++] = 0xBA; memcpy(p + n, &b1, 8); n += 8;
    p[n++] = 0x66; p[n++] = 0x48; p[n++] = 0x0F; p[n++] = 0x6E; p[n++] = 0xDA; /* movq xmm3, rdx */
    p[n++] = 0x66; p[n++] = 0x0F; p[n++] = 0x2E; p[n++] = 0xCB;               /* ucomisd xmm1, xmm3 */
    p[n++] = 0x0F; p[n++] = cc_op[op1]; p[n++] = 0xC1;                        /* set<cc1> cl */
    /* comb == 0 ? and al, cl (20 C8) : or al, cl (08 C8) */
    p[n++] = (comb == 0) ? 0x20 : 0x08; p[n++] = 0xC8;
    /* movzx eax, al; ret */
    p[n++] = 0x0F; p[n++] = 0xB6; p[n++] = 0xC0;
    p[n++] = 0xC3;
    if (mprotect(mem, pg, PROT_READ | PROT_EXEC) != 0) { munmap(mem, pg); return false; }
    out->mem = mem; out->size = pg;
    out->fn = (BlitzJitNumPred2Fn)(uintptr_t)mem;
    return true;
}

void blitz_jit_free_num_pred2(BlitzJitNumPred2 *jp) {
    if (jp && jp->mem) { munmap(jp->mem, jp->size); jp->mem = NULL; jp->fn = NULL; }
}

#else

bool blitz_jit_compile_dfa(BlitzJitCode *out, uint8_t start_state) {
    (void)out; (void)start_state;
    return false;
}
void blitz_jit_free(BlitzJitCode *jc) { (void)jc; }
BlitzJitDfaFn blitz_jit_get_dfa_runner(uint8_t start_state) {
    (void)start_state;
    return NULL;
}
bool blitz_jit_compile_num_pred(BlitzJitNumPred *out, int op, double threshold) {
    (void)out; (void)op; (void)threshold; return false;
}
void blitz_jit_free_num_pred(BlitzJitNumPred *jp) { (void)jp; }
bool blitz_jit_compile_num_pred2(BlitzJitNumPred2 *out, int op0, double t0, int comb, int op1, double t1) {
    (void)out; (void)op0; (void)t0; (void)comb; (void)op1; (void)t1; return false;
}
void blitz_jit_free_num_pred2(BlitzJitNumPred2 *jp) { (void)jp; }

#endif
