/*
 * XENLY - high-level and general-purpose programming language
 * created, designed, and developed by Cyril John Magayaga (cjmagayaga957@gmail.com, cyrilmagayaga@proton.me).
 */
/*
 * xenlycc_asm.c — Xenly's own x86-64 assembler (xasm)
 *
 * Replaces the `as` call in xenlycc_link.c. Single forward pass over the
 * .s file: every symbolic operand (call/jmp/jcc target, `label(%rip)`)
 * is encoded as a zero placeholder plus an ELF relocation, so no second
 * pass or address back-patching is ever needed — resolving those values
 * is exactly xlnk's job at link time, and it already does it correctly
 * (that machinery was proven out earlier getting `xenlyc cc` working at
 * all). This assembler only has to get instruction *encoding* right.
 *
 * Instruction/operand/register inventory this file implements (verified
 * by generating assembly for every example under examples/ and grepping
 * the mnemonics, operand shapes, and registers that actually appear —
 * codegen.c's x86-64 backend is small and regular enough that this is a
 * closed set, not a guess):
 *
 *   Directives : .section .text|.rodata|.bss|other(ignored)
 *                .globl NAME   .asciz "..."   .balign N   .zero N
 *                NAME:  (labels, including .L-prefixed local labels)
 *
 *   Registers  : 64-bit  rax rcx rdx rbx rsp rbp rsi rdi r8-r15
 *                32-bit  eax ecx edx ebx esp ebp esi edi r8d-r15d
 *                8-bit   al cl dl bl (low byte, no REX needed)
 *                SSE     xmm0-xmm15
 *
 *   Memory     : disp(%base)   — e.g. -8(%rbp), 0(%rsp), (%rdi)
 *                label(%rip)   — RIP-relative, always via relocation
 *                (no SIB/index forms are ever emitted by codegen.c)
 *
 *   Mnemonics  : addq andq subq cmpl cmpq testl testq xorl xorq  (ALU)
 *                movq movl movabsq movzbl leaq                   (data)
 *                movsd addsd subsd mulsd divsd ucomisd            (SSE)
 *                call jmp je jz jne jnz jae                       (control)
 *                pushq popq ret                                   (stack)
 *                seta setae setb setbe sete setne                 (flags)
 *
 * Anything outside this set fails loudly (with the offending line) rather
 * than silently mis-assembling — this is deliberately narrow, not a
 * reimplementation of GNU as.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <ctype.h>
#include <stdarg.h>
#include <errno.h>

#include "xenlycc_asm.h"

/* ── ELF64 types (mirrors xenly_linker.c's private copy; duplicated here
 * rather than shared via a header so this file has zero dependency on the
 * linker's internals — it only needs to know what a valid ET_REL object
 * looks like, which is a stable, public format). ───────────────────────── */
typedef uint64_t Elf64_Addr;
typedef uint64_t Elf64_Off;
typedef uint32_t Elf64_Word;
typedef uint64_t Elf64_Xword;
typedef int64_t  Elf64_Sxword;
typedef uint16_t Elf64_Half;

typedef struct {
    unsigned char e_ident[16];
    Elf64_Half e_type, e_machine;
    Elf64_Word e_version;
    Elf64_Addr e_entry;
    Elf64_Off  e_phoff, e_shoff;
    Elf64_Word e_flags;
    Elf64_Half e_ehsize, e_phentsize, e_phnum;
    Elf64_Half e_shentsize, e_shnum, e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    Elf64_Word  sh_name, sh_type;
    Elf64_Xword sh_flags;
    Elf64_Addr  sh_addr;
    Elf64_Off   sh_offset;
    Elf64_Xword sh_size;
    Elf64_Word  sh_link, sh_info;
    Elf64_Xword sh_addralign, sh_entsize;
} Elf64_Shdr;

typedef struct {
    Elf64_Word    st_name;
    unsigned char st_info, st_other;
    Elf64_Half    st_shndx;
    Elf64_Addr    st_value;
    Elf64_Xword   st_size;
} Elf64_Sym;

typedef struct {
    Elf64_Addr   r_offset;
    Elf64_Xword  r_info;
    Elf64_Sxword r_addend;
} Elf64_Rela;

#define ELF_MAG0 0x7F
#define ELF_MAG1 'E'
#define ELF_MAG2 'L'
#define ELF_MAG3 'F'
#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define ET_REL     1
#define EM_X86_64 62

#define SHT_NULL     0
#define SHT_PROGBITS 1
#define SHT_SYMTAB   2
#define SHT_STRTAB   3
#define SHT_RELA     4
#define SHT_NOBITS   8

#define SHF_WRITE     0x1
#define SHF_ALLOC     0x2
#define SHF_EXECINSTR 0x4

#define STB_LOCAL  0
#define STB_GLOBAL 1
#define STT_NOTYPE 0
#define STT_FUNC   2
#define STT_OBJECT 1
#define SHN_UNDEF  0

#define ELF64_ST_INFO(b,t) (((b)<<4)+((t)&0xf))
#define ELF64_R_INFO(s,t)  (((uint64_t)(s)<<32)+(uint64_t)(t))

#define R_X86_64_PC32  2
#define R_X86_64_PLT32 4

/* ═══════════════════════════════════════════════════════════════════════
 * Dynamic byte buffer
 * ═══════════════════════════════════════════════════════════════════════ */
typedef struct { uint8_t *data; size_t len, cap; } Buf;

static void buf_init(Buf *b) { b->data = NULL; b->len = 0; b->cap = 0; }
static void buf_reserve(Buf *b, size_t extra) {
    if (b->len + extra <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2 : 256;
    while (ncap < b->len + extra) ncap *= 2;
    b->data = (uint8_t *)realloc(b->data, ncap);
    b->cap = ncap;
}
static void buf_u8(Buf *b, uint8_t v)  { buf_reserve(b, 1); b->data[b->len++] = v; }
static void buf_bytes(Buf *b, const void *p, size_t n) {
    buf_reserve(b, n); memcpy(b->data + b->len, p, n); b->len += n;
}
static void buf_u32le(Buf *b, uint32_t v) {
    uint8_t t[4] = { (uint8_t)v, (uint8_t)(v>>8), (uint8_t)(v>>16), (uint8_t)(v>>24) };
    buf_bytes(b, t, 4);
}
static void buf_u64le(Buf *b, uint64_t v) {
    uint8_t t[8]; for (int i = 0; i < 8; i++) t[i] = (uint8_t)(v >> (8*i));
    buf_bytes(b, t, 8);
}
static void buf_zero(Buf *b, size_t n) { buf_reserve(b, n); memset(b->data + b->len, 0, n); b->len += n; }

/* ═══════════════════════════════════════════════════════════════════════
 * Symbol table (hash map name -> index, open addressing)
 * ═══════════════════════════════════════════════════════════════════════ */
typedef enum { SEC_TEXT = 0, SEC_RODATA = 1, SEC_BSS = 2, SEC_DISCARD = 3, SEC_NONE = -1 } Section;

typedef struct {
    char    *name;
    int      section;     /* Section enum, or SEC_NONE if undefined */
    uint64_t value;       /* offset within its section */
    int      is_global;   /* explicit .globl, OR implicitly (undefined externs are always global) */
    int      is_defined;
} Sym;

typedef struct {
    Sym    *syms;
    int     n, cap;
    int    *table;   /* hash table of indices into syms[], -1 = empty */
    int     table_cap;
} SymTab;

static uint32_t fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) { h ^= (unsigned char)*s; h *= 16777619u; }
    return h;
}

static void symtab_init(SymTab *t) {
    t->syms = NULL; t->n = 0; t->cap = 0;
    t->table_cap = 1024;
    t->table = (int *)malloc(sizeof(int) * (size_t)t->table_cap);
    for (int i = 0; i < t->table_cap; i++) t->table[i] = -1;
}

static void symtab_rehash(SymTab *t, int new_cap) {
    int *nt = (int *)malloc(sizeof(int) * (size_t)new_cap);
    for (int i = 0; i < new_cap; i++) nt[i] = -1;
    for (int i = 0; i < t->n; i++) {
        uint32_t h = fnv1a(t->syms[i].name) % (uint32_t)new_cap;
        while (nt[h] != -1) h = (h + 1) % (uint32_t)new_cap;
        nt[h] = i;
    }
    free(t->table);
    t->table = nt;
    t->table_cap = new_cap;
}

/* Find or create. Newly-created symbols start undefined (section=SEC_NONE). */
static Sym *symtab_get(SymTab *t, const char *name) {
    uint32_t h = fnv1a(name) % (uint32_t)t->table_cap;
    while (t->table[h] != -1) {
        if (strcmp(t->syms[t->table[h]].name, name) == 0)
            return &t->syms[t->table[h]];
        h = (h + 1) % (uint32_t)t->table_cap;
    }
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 256;
        t->syms = (Sym *)realloc(t->syms, sizeof(Sym) * (size_t)t->cap);
    }
    int idx = t->n++;
    t->syms[idx].name = strdup(name);
    t->syms[idx].section = SEC_NONE;
    t->syms[idx].value = 0;
    t->syms[idx].is_global = 0;
    t->syms[idx].is_defined = 0;
    if (t->n * 2 > t->table_cap) symtab_rehash(t, t->table_cap * 2);
    /* symtab_rehash invalidated `h`'s slot meaning; just insert via lookup again */
    uint32_t h2 = fnv1a(name) % (uint32_t)t->table_cap;
    while (t->table[h2] != -1) h2 = (h2 + 1) % (uint32_t)t->table_cap;
    t->table[h2] = idx;
    return &t->syms[idx];
}

/* ═══════════════════════════════════════════════════════════════════════
 * Relocations (one list per real output section: TEXT, RODATA)
 * ═══════════════════════════════════════════════════════════════════════ */
typedef struct { uint64_t offset; int sym_index; uint32_t type; int64_t addend; } Reloc;
typedef struct { Reloc *v; int n, cap; } RelocList;

static void reloc_add(RelocList *rl, uint64_t offset, int sym_index, uint32_t type, int64_t addend) {
    if (rl->n == rl->cap) {
        rl->cap = rl->cap ? rl->cap * 2 : 64;
        rl->v = (Reloc *)realloc(rl->v, sizeof(Reloc) * (size_t)rl->cap);
    }
    rl->v[rl->n++] = (Reloc){ offset, sym_index, type, addend };
}

/* ═══════════════════════════════════════════════════════════════════════
 * Assembler state
 * ═══════════════════════════════════════════════════════════════════════ */
typedef struct {
    Buf        text, rodata;
    uint64_t   bss_size;
    Section    cur_section;
    SymTab     syms;
    RelocList  text_relocs;
    const char *asm_path;
    int        line_no;
    int        verbose;
    int        had_error;
} AsmCtx;

static void asm_errorf(AsmCtx *ctx, const char *fmt, ...) {
    fprintf(stderr, "[xasm] %s:%d: error: ", ctx->asm_path, ctx->line_no);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fprintf(stderr, "\n");
    ctx->had_error = 1;
}

static Buf *cur_buf(AsmCtx *ctx) {
    if (ctx->cur_section == SEC_TEXT) return &ctx->text;
    if (ctx->cur_section == SEC_RODATA) return &ctx->rodata;
    return NULL; /* BSS/DISCARD have no byte buffer */
}

static uint64_t cur_offset(AsmCtx *ctx) {
    if (ctx->cur_section == SEC_TEXT) return ctx->text.len;
    if (ctx->cur_section == SEC_RODATA) return ctx->rodata.len;
    if (ctx->cur_section == SEC_BSS) return ctx->bss_size;
    return 0;
}

/* Reference to a symbol from an instruction operand: ensures the symbol
 * exists (creating it undefined if this is the first mention) and returns
 * its index for use in a relocation. */
static int sym_ref(AsmCtx *ctx, const char *name) {
    Sym *s = symtab_get(&ctx->syms, name);
    return (int)(s - ctx->syms.syms);
}

/* ═══════════════════════════════════════════════════════════════════════
 * Registers
 * ═══════════════════════════════════════════════════════════════════════ */
typedef enum { RK_NONE, RK_R64, RK_R32, RK_R8, RK_XMM } RegKind;
typedef struct { RegKind kind; int num; } Reg;

static const char *R64[] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi",
                             "r8","r9","r10","r11","r12","r13","r14","r15"};
static const char *R32[] = {"eax","ecx","edx","ebx","esp","ebp","esi","edi",
                             "r8d","r9d","r10d","r11d","r12d","r13d","r14d","r15d"};
static const char *R8L[] = {"al","cl","dl","bl"}; /* low-byte, no-REX forms only */

static Reg parse_reg(const char *tok) {
    Reg r = { RK_NONE, 0 };
    if (tok[0] != '%') return r;
    const char *n = tok + 1;
    if (strncmp(n, "xmm", 3) == 0 && isdigit((unsigned char)n[3])) {
        r.kind = RK_XMM; r.num = atoi(n + 3); return r;
    }
    for (int i = 0; i < 16; i++) if (strcmp(n, R64[i]) == 0) { r.kind = RK_R64; r.num = i; return r; }
    for (int i = 0; i < 16; i++) if (strcmp(n, R32[i]) == 0) { r.kind = RK_R32; r.num = i; return r; }
    for (int i = 0; i < 4;  i++) if (strcmp(n, R8L[i]) == 0) { r.kind = RK_R8;  r.num = i; return r; }
    return r;
}

/* ═══════════════════════════════════════════════════════════════════════
 * Operand parsing
 * ═══════════════════════════════════════════════════════════════════════ */
typedef enum { OP_NONE, OP_REG, OP_IMM, OP_MEM, OP_RIPMEM, OP_SYM } OpKind;
typedef struct {
    OpKind  kind;
    Reg     reg;          /* OP_REG */
    int64_t imm;          /* OP_IMM */
    int     base_reg;     /* OP_MEM: base register number (always <8 in practice) */
    int64_t disp;         /* OP_MEM, and the "+N" part of SYM+N(%rip) for OP_RIPMEM */
    char    sym[320];     /* OP_RIPMEM / OP_SYM */
} Operand;

static void trim(char *s) {
    char *start = s; while (isspace((unsigned char)*start)) start++;
    size_t len = strlen(start);
    while (len > 0 && isspace((unsigned char)start[len-1])) len--;
    memmove(s, start, len); s[len] = '\0';
}

static int parse_operand(AsmCtx *ctx, const char *tok_in, Operand *op) {
    char tok[320];
    snprintf(tok, sizeof(tok), "%s", tok_in);
    trim(tok);
    memset(op, 0, sizeof(*op));
    if (tok[0] == '\0') { op->kind = OP_NONE; return 1; }

    if (tok[0] == '$') {
        op->kind = OP_IMM;
        /* negative doubles' bit patterns arrive as UNSIGNED decimals above
         * LLONG_MAX; strtoll would clamp them to 0x7FFF... (a NaN). */
        {
            const char *num = tok + 1;
            if (*num == '-') op->imm = strtoll(num, NULL, 0);
            else op->imm = (long long)strtoull(num, NULL, 0);
        }
        return 1;
    }
    if (tok[0] == '%') {
        Reg r = parse_reg(tok);
        if (r.kind == RK_NONE) { asm_errorf(ctx, "unknown register '%s'", tok); return 0; }
        op->kind = OP_REG; op->reg = r;
        return 1;
    }
    /* Memory forms: [disp](%reg)  or  SYM(%rip) */
    char *paren = strchr(tok, '(');
    if (paren) {
        char pre[256]; size_t prelen = (size_t)(paren - tok);
        if (prelen >= sizeof(pre)) prelen = sizeof(pre) - 1;
        memcpy(pre, tok, prelen); pre[prelen] = '\0';
        char *close = strrchr(paren, ')');
        if (!close) { asm_errorf(ctx, "unterminated memory operand '%s'", tok); return 0; }
        char inside[256];
        size_t inlen = (size_t)(close - paren - 1);
        if (inlen >= sizeof(inside)) inlen = sizeof(inside) - 1;
        memcpy(inside, paren + 1, inlen); inside[inlen] = '\0';
        trim(inside);
        if (strcmp(inside, "%rip") == 0) {
            /* pre is either a bare symbol ("foo") or "SYM+N" — codegen.c
             * emits the latter for globals-table slots (__xly_globals+N).
             * Split off the "+N" so the base symbol resolves correctly;
             * N folds into the relocation's addend (on top of the usual
             * -4 PC-relative adjustment) rather than into the name. */
            op->kind = OP_RIPMEM;
            char base[256]; snprintf(base, sizeof(base), "%s", pre);
            char *plus = strchr(base, '+');
            if (plus) {
                op->disp = strtoll(plus + 1, NULL, 0);
                *plus = '\0';
            } else {
                op->disp = 0;
            }
            snprintf(op->sym, sizeof(op->sym), "%s", base);
            return 1;
        }
        Reg br = parse_reg(inside);
        if (br.kind != RK_R64) { asm_errorf(ctx, "unsupported memory base '%s'", inside); return 0; }
        op->kind = OP_MEM;
        op->base_reg = br.num;
        op->disp = (prelen == 0) ? 0 : strtoll(pre, NULL, 0);
        return 1;
    }
    /* Bare symbol (call/jmp/jcc target) */
    op->kind = OP_SYM;
    snprintf(op->sym, sizeof(op->sym), "%s", tok);
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 * Instruction encoding helpers
 * ═══════════════════════════════════════════════════════════════════════ */

/* Emit REX prefix iff needed. W=64-bit operand size, R extends modrm.reg,
 * X extends SIB.index (unused — we never emit SIB with an index), B
 * extends modrm.rm (or the base in a memory operand, or opcode+rd). */
static void emit_rex(Buf *b, int w, int r, int x, int bb) {
    if (w || r || x || bb)
        buf_u8(b, (uint8_t)(0x40 | (w<<3) | (r<<2) | (x<<1) | bb));
}

/* ModRM + optional SIB + shortest displacement: none (mod=00) for 0, disp8
 * (mod=01) if it fits, else disp32. Base RBP/R13 can't use mod=00 (that
 * pattern means RIP-relative). SIB is mandatory for base RSP/R12. Sizes
 * depend only on operand VALUE, never a symbol, so no relaxation pass. */
static void emit_mem(Buf *b, int reg_field, int base_reg, int64_t disp) {
    int base_lo = base_reg & 7;
    int mod;
    if (disp == 0 && base_lo != 5) mod = 0x00;
    else if (disp >= -128 && disp <= 127) mod = 0x40;
    else mod = 0x80;
    buf_u8(b, (uint8_t)(mod | ((reg_field & 7) << 3) | base_lo));
    if (base_lo == 4) buf_u8(b, 0x24);
    if (mod == 0x40) buf_u8(b, (uint8_t)(int8_t)disp);
    else if (mod == 0x80) buf_u32le(b, (uint32_t)(int32_t)disp);
}

/* ModRM mod=00 rm=101 (RIP-relative) + disp32 placeholder; caller adds the
 * relocation separately since the symbol may still be undefined. */
static uint64_t emit_ripmem(Buf *b, int reg_field) {
    uint8_t modrm = (uint8_t)(0x00 | ((reg_field & 7) << 3) | 0x05);
    buf_u8(b, modrm);
    uint64_t disp_off = b->len;
    buf_u32le(b, 0);
    return disp_off;
}

static void emit_modrm_reg(Buf *b, int reg_field, int rm_reg) {
    buf_u8(b, (uint8_t)(0xC0 | ((reg_field & 7) << 3) | (rm_reg & 7)));
}

/* rel32 call/jmp/jcc to a symbol: opcode bytes already written by caller;
 * this writes the placeholder + records the relocation. addend=-4 is the
 * standard x86-64 convention (rel32 is relative to the END of the 4-byte
 * field, i.e. the address of the following instruction — see the big
 * comment in xenly_linker.c's apply_relocations_x86_64 PC32/PLT32 case:
 * val = S + addend - P, so addend=-4 makes that S - (P+4)). */
static void emit_rel32_sym(AsmCtx *ctx, const char *sym, uint32_t reloc_type) {
    uint64_t off = ctx->text.len;
    buf_u32le(&ctx->text, 0);
    reloc_add(&ctx->text_relocs, off, sym_ref(ctx, sym), reloc_type, -4);
}

static void emit_ripmem_sym(AsmCtx *ctx, Buf *b, int reg_field, const char *sym, int64_t extra_addend) {
    uint64_t disp_off = emit_ripmem(b, reg_field);
    reloc_add(&ctx->text_relocs, disp_off, sym_ref(ctx, sym), R_X86_64_PC32, -4 + extra_addend);
}

/* ═══════════════════════════════════════════════════════════════════════
 * Per-mnemonic encoders
 * ═══════════════════════════════════════════════════════════════════════ */

static int require(AsmCtx *ctx, int cond, const char *what) {
    if (!cond) { asm_errorf(ctx, "unsupported operand form (%s)", what); }
    return cond;
}

/* ALU group1: op $imm, r64   (ADD=0 AND=4 SUB=5 CMP=7) */
static int enc_group1_imm_r64(AsmCtx *ctx, int ext, Operand *src, Operand *dst) {
    if (!require(ctx, src->kind == OP_IMM && dst->kind == OP_REG && dst->reg.kind == RK_R64, "group1 imm,r64"))
        return 0;
    emit_rex(&ctx->text, 1, 0, 0, (dst->reg.num >> 3) & 1);
    if (src->imm >= -128 && src->imm <= 127) {
        buf_u8(&ctx->text, 0x83);
        emit_modrm_reg(&ctx->text, ext, dst->reg.num);
        buf_u8(&ctx->text, (uint8_t)(int8_t)src->imm);
    } else {
        buf_u8(&ctx->text, 0x81);
        emit_modrm_reg(&ctx->text, ext, dst->reg.num);
        buf_u32le(&ctx->text, (uint32_t)(int32_t)src->imm);
    }
    return 1;
}

static int enc_cmpl(AsmCtx *ctx, Operand *src, Operand *dst) {
    /* cmpl $imm, disp(base) — 32-bit compare against memory */
    if (!require(ctx, src->kind == OP_IMM && dst->kind == OP_MEM, "cmpl imm,mem")) return 0;
    emit_rex(&ctx->text, 0, 0, 0, (dst->base_reg >> 3) & 1);
    if (src->imm >= -128 && src->imm <= 127) {
        buf_u8(&ctx->text, 0x83);
        emit_mem(&ctx->text, 7 /* CMP ext */, dst->base_reg, dst->disp);
        buf_u8(&ctx->text, (uint8_t)(int8_t)src->imm);
    } else {
        buf_u8(&ctx->text, 0x81);
        emit_mem(&ctx->text, 7 /* CMP ext */, dst->base_reg, dst->disp);
        buf_u32le(&ctx->text, (uint32_t)(int32_t)src->imm);
    }
    return 1;
}

static int enc_cmpq(AsmCtx *ctx, Operand *src, Operand *dst) {
    /* cmpq disp(base), r64 — CMP r64, r/m64 (3B /r): computes dst - src */
    if (!require(ctx, src->kind == OP_MEM && dst->kind == OP_REG && dst->reg.kind == RK_R64, "cmpq mem,r64")) return 0;
    emit_rex(&ctx->text, 1, (dst->reg.num >> 3) & 1, 0, (src->base_reg >> 3) & 1);
    buf_u8(&ctx->text, 0x3B);
    emit_mem(&ctx->text, dst->reg.num, src->base_reg, src->disp);
    return 1;
}

static int enc_testl_testq(AsmCtx *ctx, Operand *a, Operand *b, int w) {
    if (!require(ctx, a->kind == OP_REG && b->kind == OP_REG, "test reg,reg")) return 0;
    emit_rex(&ctx->text, w, (a->reg.num >> 3) & 1, 0, (b->reg.num >> 3) & 1);
    buf_u8(&ctx->text, 0x85);
    emit_modrm_reg(&ctx->text, a->reg.num, b->reg.num);
    return 1;
}

static int enc_xorl_xorq(AsmCtx *ctx, Operand *a, Operand *b, int w) {
    if (!require(ctx, a->kind == OP_REG && b->kind == OP_REG, "xor reg,reg")) return 0;
    emit_rex(&ctx->text, w, (a->reg.num >> 3) & 1, 0, (b->reg.num >> 3) & 1);
    buf_u8(&ctx->text, 0x31);
    emit_modrm_reg(&ctx->text, a->reg.num, b->reg.num);
    return 1;
}

static int enc_call(AsmCtx *ctx, Operand *target) {
    if (!require(ctx, target->kind == OP_SYM, "call sym")) return 0;
    buf_u8(&ctx->text, 0xE8);
    emit_rel32_sym(ctx, target->sym, R_X86_64_PLT32);
    return 1;
}

static int enc_jmp(AsmCtx *ctx, Operand *target) {
    if (!require(ctx, target->kind == OP_SYM, "jmp sym")) return 0;
    buf_u8(&ctx->text, 0xE9);
    emit_rel32_sym(ctx, target->sym, R_X86_64_PC32);
    return 1;
}

static int enc_jcc(AsmCtx *ctx, Operand *target, uint8_t opcode2) {
    if (!require(ctx, target->kind == OP_SYM, "jcc sym")) return 0;
    buf_u8(&ctx->text, 0x0F);
    buf_u8(&ctx->text, opcode2);
    emit_rel32_sym(ctx, target->sym, R_X86_64_PC32);
    return 1;
}

static int enc_leaq(AsmCtx *ctx, Operand *src, Operand *dst) {
    if (!require(ctx, src->kind == OP_RIPMEM && dst->kind == OP_REG && dst->reg.kind == RK_R64, "leaq sym(rip),r64"))
        return 0;
    emit_rex(&ctx->text, 1, (dst->reg.num >> 3) & 1, 0, 0);
    buf_u8(&ctx->text, 0x8D);
    emit_ripmem_sym(ctx, &ctx->text, dst->reg.num, src->sym, src->disp);
    return 1;
}

static int enc_movabsq(AsmCtx *ctx, Operand *src, Operand *dst) {
    if (!require(ctx, src->kind == OP_IMM && dst->kind == OP_REG && dst->reg.kind == RK_R64, "movabsq imm,r64"))
        return 0;
    if (src->imm >= 0 && src->imm <= 0xFFFFFFFFLL) {
        if ((dst->reg.num >> 3) & 1) emit_rex(&ctx->text, 0, 0, 0, 1);
        buf_u8(&ctx->text, (uint8_t)(0xB8 + (dst->reg.num & 7)));
        buf_u32le(&ctx->text, (uint32_t)src->imm);
        return 1;
    }
    if (src->imm < 0 && src->imm >= -2147483648LL) {
        emit_rex(&ctx->text, 1, 0, 0, (dst->reg.num >> 3) & 1);
        buf_u8(&ctx->text, 0xC7);
        emit_modrm_reg(&ctx->text, 0, dst->reg.num);
        buf_u32le(&ctx->text, (uint32_t)(int32_t)src->imm);
        return 1;
    }
    emit_rex(&ctx->text, 1, 0, 0, (dst->reg.num >> 3) & 1);
    buf_u8(&ctx->text, (uint8_t)(0xB8 + (dst->reg.num & 7)));
    buf_u64le(&ctx->text, (uint64_t)src->imm);
    return 1;
}

static int enc_movl(AsmCtx *ctx, Operand *src, Operand *dst) {
    if (!require(ctx, src->kind == OP_IMM && dst->kind == OP_REG && dst->reg.kind == RK_R32, "movl imm,r32"))
        return 0;
    if ((dst->reg.num >> 3) & 1) emit_rex(&ctx->text, 0, 0, 0, 1);
    buf_u8(&ctx->text, (uint8_t)(0xB8 + (dst->reg.num & 7)));
    buf_u32le(&ctx->text, (uint32_t)(int32_t)src->imm);
    return 1;
}

static int enc_movq(AsmCtx *ctx, Operand *src, Operand *dst) {
    Buf *b = &ctx->text;
    if (src->kind == OP_MEM && dst->kind == OP_REG && dst->reg.kind == RK_R64) {
        emit_rex(b, 1, (dst->reg.num >> 3) & 1, 0, (src->base_reg >> 3) & 1);
        buf_u8(b, 0x8B);
        emit_mem(b, dst->reg.num, src->base_reg, src->disp);
        return 1;
    }
    if (src->kind == OP_REG && src->reg.kind == RK_R64 && dst->kind == OP_MEM) {
        emit_rex(b, 1, (src->reg.num >> 3) & 1, 0, (dst->base_reg >> 3) & 1);
        buf_u8(b, 0x89);
        emit_mem(b, src->reg.num, dst->base_reg, dst->disp);
        return 1;
    }
    if (src->kind == OP_IMM && dst->kind == OP_MEM) {
        if (!require(ctx, src->imm >= -2147483648LL && src->imm <= 2147483647LL, "movq imm64,mem (immediate exceeds 32 bits)")) return 0;
        emit_rex(b, 1, 0, 0, (dst->base_reg >> 3) & 1);
        buf_u8(b, 0xC7);
        emit_mem(b, 0, dst->base_reg, dst->disp);
        buf_u32le(b, (uint32_t)(int32_t)src->imm);
        return 1;
    }
    if (src->kind == OP_IMM && dst->kind == OP_REG && dst->reg.kind == RK_R64) {
        if (src->imm >= 0 && src->imm <= 0xFFFFFFFFLL) {
            if ((dst->reg.num >> 3) & 1) emit_rex(b, 0, 0, 0, 1);
            buf_u8(b, (uint8_t)(0xB8 + (dst->reg.num & 7)));
            buf_u32le(b, (uint32_t)src->imm);
            return 1;
        }
        if (src->imm > 2147483647LL || src->imm < -2147483648LL) {
            emit_rex(b, 1, 0, 0, (dst->reg.num >> 3) & 1);
            buf_u8(b, (uint8_t)(0xB8 + (dst->reg.num & 7)));
            buf_u64le(b, (uint64_t)src->imm);
            return 1;
        }
        emit_rex(b, 1, 0, 0, (dst->reg.num >> 3) & 1);
        buf_u8(b, 0xC7);
        emit_modrm_reg(b, 0, dst->reg.num);
        buf_u32le(b, (uint32_t)(int32_t)src->imm);
        return 1;
    }
    if (src->kind == OP_RIPMEM && dst->kind == OP_REG && dst->reg.kind == RK_R64) {
        emit_rex(b, 1, (dst->reg.num >> 3) & 1, 0, 0);
        buf_u8(b, 0x8B);
        emit_ripmem_sym(ctx, b, dst->reg.num, src->sym, src->disp);
        return 1;
    }
    if (src->kind == OP_REG && src->reg.kind == RK_R64 && dst->kind == OP_RIPMEM) {
        emit_rex(b, 1, (src->reg.num >> 3) & 1, 0, 0);
        buf_u8(b, 0x89);
        emit_ripmem_sym(ctx, b, src->reg.num, dst->sym, dst->disp);
        return 1;
    }
    if (src->kind == OP_REG && src->reg.kind == RK_R64 && dst->kind == OP_REG && dst->reg.kind == RK_R64) {
        emit_rex(b, 1, (src->reg.num >> 3) & 1, 0, (dst->reg.num >> 3) & 1);
        buf_u8(b, 0x89);
        emit_modrm_reg(b, src->reg.num, dst->reg.num);
        return 1;
    }
    return require(ctx, 0, "movq");
}

static int enc_movsd(AsmCtx *ctx, Operand *src, Operand *dst) {
    Buf *b = &ctx->text;
    if (src->kind == OP_MEM && dst->kind == OP_REG && dst->reg.kind == RK_XMM) {
        buf_u8(b, 0xF2);
        emit_rex(b, 0, (dst->reg.num >> 3) & 1, 0, (src->base_reg >> 3) & 1);
        buf_u8(b, 0x0F); buf_u8(b, 0x10);
        emit_mem(b, dst->reg.num, src->base_reg, src->disp);
        return 1;
    }
    if (src->kind == OP_REG && src->reg.kind == RK_XMM && dst->kind == OP_MEM) {
        buf_u8(b, 0xF2);
        emit_rex(b, 0, (src->reg.num >> 3) & 1, 0, (dst->base_reg >> 3) & 1);
        buf_u8(b, 0x0F); buf_u8(b, 0x11);
        emit_mem(b, src->reg.num, dst->base_reg, dst->disp);
        return 1;
    }
    if (src->kind == OP_RIPMEM && dst->kind == OP_REG && dst->reg.kind == RK_XMM) {
        buf_u8(b, 0xF2);
        emit_rex(b, 0, (dst->reg.num >> 3) & 1, 0, 0);
        buf_u8(b, 0x0F); buf_u8(b, 0x10);
        emit_ripmem_sym(ctx, b, dst->reg.num, src->sym, src->disp);
        return 1;
    }
    if (src->kind == OP_REG && src->reg.kind == RK_XMM && dst->kind == OP_REG && dst->reg.kind == RK_XMM) {
        buf_u8(b, 0xF2);
        emit_rex(b, 0, (dst->reg.num >> 3) & 1, 0, (src->reg.num >> 3) & 1);
        buf_u8(b, 0x0F); buf_u8(b, 0x10);
        emit_modrm_reg(b, dst->reg.num, src->reg.num);
        return 1;
    }
    return require(ctx, 0, "movsd");
}

static int enc_movzbl(AsmCtx *ctx, Operand *src, Operand *dst) {
    if (!require(ctx, src->kind == OP_REG && src->reg.kind == RK_R8 &&
                       dst->kind == OP_REG && dst->reg.kind == RK_R32, "movzbl r8,r32"))
        return 0;
    emit_rex(&ctx->text, 0, (dst->reg.num >> 3) & 1, 0, (src->reg.num >> 3) & 1);
    buf_u8(&ctx->text, 0x0F); buf_u8(&ctx->text, 0xB6);
    emit_modrm_reg(&ctx->text, dst->reg.num, src->reg.num);
    return 1;
}

static int enc_xmm_rr(AsmCtx *ctx, Operand *src, Operand *dst, uint8_t opcode) {
    if (!require(ctx, src->kind == OP_REG && src->reg.kind == RK_XMM &&
                       dst->kind == OP_REG && dst->reg.kind == RK_XMM, "xmm,xmm"))
        return 0;
    buf_u8(&ctx->text, 0xF2);
    emit_rex(&ctx->text, 0, (dst->reg.num >> 3) & 1, 0, (src->reg.num >> 3) & 1);
    buf_u8(&ctx->text, 0x0F); buf_u8(&ctx->text, opcode);
    emit_modrm_reg(&ctx->text, dst->reg.num, src->reg.num);
    return 1;
}

static int enc_ucomisd(AsmCtx *ctx, Operand *src, Operand *dst) {
    if (!require(ctx, src->kind == OP_REG && src->reg.kind == RK_XMM &&
                       dst->kind == OP_REG && dst->reg.kind == RK_XMM, "ucomisd xmm,xmm"))
        return 0;
    buf_u8(&ctx->text, 0x66);
    emit_rex(&ctx->text, 0, (dst->reg.num >> 3) & 1, 0, (src->reg.num >> 3) & 1);
    buf_u8(&ctx->text, 0x0F); buf_u8(&ctx->text, 0x2E);
    emit_modrm_reg(&ctx->text, dst->reg.num, src->reg.num);
    return 1;
}

static int enc_pushq_popq(AsmCtx *ctx, Operand *r, int is_push) {
    if (!require(ctx, r->kind == OP_REG && r->reg.kind == RK_R64, "push/pop r64")) return 0;
    if ((r->reg.num >> 3) & 1) emit_rex(&ctx->text, 0, 0, 0, 1);
    buf_u8(&ctx->text, (uint8_t)((is_push ? 0x50 : 0x58) + (r->reg.num & 7)));
    return 1;
}

static int enc_setcc(AsmCtx *ctx, Operand *r, uint8_t opcode2) {
    if (!require(ctx, r->kind == OP_REG && r->reg.kind == RK_R8, "setcc r8")) return 0;
    buf_u8(&ctx->text, 0x0F); buf_u8(&ctx->text, opcode2);
    emit_modrm_reg(&ctx->text, 0, r->reg.num);
    return 1;
}

/* ═══════════════════════════════════════════════════════════════════════
 * Line-by-line parsing
 * ═══════════════════════════════════════════════════════════════════════ */

static void decode_asciz(AsmCtx *ctx, const char *src, Buf *out) {
    /* src points just past the opening '"'; stop at the closing '"'.
     * Mirrors codegen.c's escaping exactly: \n \t \r \\ \" and \DDD octal. */
    const char *p = src;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
            switch (*p) {
                case 'n': buf_u8(out, '\n'); p++; break;
                case 't': buf_u8(out, '\t'); p++; break;
                case 'r': buf_u8(out, '\r'); p++; break;
                case '\\': buf_u8(out, '\\'); p++; break;
                case '"': buf_u8(out, '"'); p++; break;
                case '0': case '1': case '2': case '3':
                case '4': case '5': case '6': case '7': {
                    int v = 0, n = 0;
                    while (n < 3 && *p >= '0' && *p <= '7') { v = v * 8 + (*p - '0'); p++; n++; }
                    buf_u8(out, (uint8_t)v);
                    break;
                }
                default:
                    asm_errorf(ctx, "unknown escape '\\%c' in .asciz", *p);
                    buf_u8(out, (uint8_t)*p); p++;
                    break;
            }
        } else {
            buf_u8(out, (uint8_t)*p);
            p++;
        }
    }
    buf_u8(out, 0); /* NUL terminator */
}

/* Split "mn  op1, op2" into mnemonic + up to 2 operand strings. Our
 * instruction set never has >2 operands and operands never contain a
 * literal comma (no SIB index forms), so a plain comma split is safe. */
static int split_insn(char *line, char **mnemonic, char *ops[2], int *nops) {
    char *p = line;
    while (isspace((unsigned char)*p)) p++;
    *mnemonic = p;
    while (*p && !isspace((unsigned char)*p)) p++;
    if (*p) { *p = '\0'; p++; }
    while (isspace((unsigned char)*p)) p++;
    *nops = 0;
    if (*p == '\0') return 1;
    char *comma = strchr(p, ',');
    if (comma) {
        *comma = '\0';
        ops[0] = p; ops[1] = comma + 1; *nops = 2;
    } else {
        ops[0] = p; *nops = 1;
    }
    return 1;
}

static void process_line_impl(AsmCtx *ctx, char *line, char *trimmed);
static void process_line(AsmCtx *ctx, char *raw) {
    size_t n = strlen(raw);
    char *line = (char *)malloc(n + 1), *trimmed = (char *)malloc(n + 1);
    if (!line || !trimmed) { free(line); free(trimmed); asm_errorf(ctx, "out of memory"); return; }
    memcpy(line, raw, n + 1);
    process_line_impl(ctx, line, trimmed);
    free(line); free(trimmed);
}

static void process_line_impl(AsmCtx *ctx, char *line, char *trimmed) {
    /* Strip '#' comments, but only OUTSIDE a quoted string (honoring
     * backslash escapes): .asciz "Color: #FF0000" must keep its '#'. */
    {
        int in_str = 0;
        for (char *c = line; *c; c++) {
            if (in_str) {
                if (*c == '\\' && c[1]) c++;
                else if (*c == '"') in_str = 0;
            } else if (*c == '"') in_str = 1;
            else if (*c == '#') { *c = '\0'; break; }
        }
    }

    memcpy(trimmed, line, strlen(line) + 1);
    trim(trimmed);
    if (trimmed[0] == '\0') return;

    /* Label? "name:" possibly with trailing instruction on same line is
     * never emitted by codegen.c, so a line either starts a label or is a
     * directive/instruction, never both. */
    size_t tl = strlen(trimmed);
    if (trimmed[tl - 1] == ':') {
        trimmed[tl - 1] = '\0';
        if (ctx->cur_section == SEC_DISCARD) return; /* labels in discarded sections are harmless no-ops */
        Sym *s = symtab_get(&ctx->syms, trimmed);
        s->section = ctx->cur_section;
        s->value = cur_offset(ctx);
        s->is_defined = 1;
        return;
    }

    if (trimmed[0] == '.') {
        /* Directive */
        char *sp = strchr(trimmed, ' ');
        char dir[64];
        size_t dirlen = sp ? (size_t)(sp - trimmed) : strlen(trimmed);
        if (dirlen >= sizeof(dir)) dirlen = sizeof(dir) - 1;
        memcpy(dir, trimmed, dirlen); dir[dirlen] = '\0';
        char *arg = sp ? sp + 1 : "";
        while (isspace((unsigned char)*arg)) arg++;

        if (strcmp(dir, ".section") == 0) {
            if (strncmp(arg, ".text", 5) == 0) ctx->cur_section = SEC_TEXT;
            else if (strncmp(arg, ".rodata", 7) == 0) ctx->cur_section = SEC_RODATA;
            else if (strncmp(arg, ".bss", 4) == 0) ctx->cur_section = SEC_BSS;
            else ctx->cur_section = SEC_DISCARD;
        } else if (strcmp(dir, ".text") == 0) {
            ctx->cur_section = SEC_TEXT;
        } else if (strcmp(dir, ".globl") == 0 || strcmp(dir, ".global") == 0) {
            char name[256]; snprintf(name, sizeof(name), "%s", arg); trim(name);
            symtab_get(&ctx->syms, name)->is_global = 1;
        } else if (strcmp(dir, ".asciz") == 0 || strcmp(dir, ".string") == 0) {
            char *q = strchr(arg, '"');
            if (!q) { asm_errorf(ctx, "malformed .asciz"); return; }
            Buf *b = cur_buf(ctx);
            if (!b) { asm_errorf(ctx, ".asciz outside text/rodata"); return; }
            decode_asciz(ctx, q + 1, b);
        } else if (strcmp(dir, ".balign") == 0 || strcmp(dir, ".align") == 0) {
            long n = strtol(arg, NULL, 0);
            if (n > 0) {
                if (ctx->cur_section == SEC_BSS) {
                    uint64_t rem = ctx->bss_size % (uint64_t)n;
                    if (rem) ctx->bss_size += (uint64_t)n - rem;
                } else {
                    Buf *b = cur_buf(ctx);
                    if (b) { uint64_t rem = b->len % (uint64_t)n; if (rem) buf_zero(b, (size_t)((uint64_t)n - rem)); }
                }
            }
        } else if (strcmp(dir, ".zero") == 0) {
            long n = strtol(arg, NULL, 0);
            if (n < 0) n = 0;
            if (ctx->cur_section == SEC_BSS) ctx->bss_size += (uint64_t)n;
            else { Buf *b = cur_buf(ctx); if (b) buf_zero(b, (size_t)n); }
        }
        /* Unknown directives (.type/.size/etc. never emitted by codegen.c)
         * are silently ignored rather than treated as fatal — harmless by
         * construction since we don't rely on them for anything. */
        return;
    }

    /* Instruction */
    char *mnemonic; char *opstrs[2]; int nops;
    split_insn(trimmed, &mnemonic, opstrs, &nops);
    if (ctx->cur_section != SEC_TEXT) {
        asm_errorf(ctx, "instruction '%s' outside .text", mnemonic);
        return;
    }

    Operand ops[2];
    for (int i = 0; i < nops; i++) {
        if (!parse_operand(ctx, opstrs[i], &ops[i])) return;
    }
    /* AT&T order is src, dst for 2-operand forms */
    Operand *src = nops >= 1 ? &ops[0] : NULL;
    Operand *dst = nops >= 2 ? &ops[1] : NULL;

    int ok = 1;
    if      (!strcmp(mnemonic, "addq"))   ok = enc_group1_imm_r64(ctx, 0, src, dst);
    else if (!strcmp(mnemonic, "andq"))   ok = enc_group1_imm_r64(ctx, 4, src, dst);
    else if (!strcmp(mnemonic, "subq"))   ok = enc_group1_imm_r64(ctx, 5, src, dst);
    else if (!strcmp(mnemonic, "cmpl"))   ok = enc_cmpl(ctx, src, dst);
    else if (!strcmp(mnemonic, "cmpq"))   ok = enc_cmpq(ctx, src, dst);
    else if (!strcmp(mnemonic, "testl"))  ok = enc_testl_testq(ctx, src, dst, 0);
    else if (!strcmp(mnemonic, "testq"))  ok = enc_testl_testq(ctx, src, dst, 1);
    else if (!strcmp(mnemonic, "xorl"))   ok = enc_xorl_xorq(ctx, src, dst, 0);
    else if (!strcmp(mnemonic, "xorq"))   ok = enc_xorl_xorq(ctx, src, dst, 1);
    else if (!strcmp(mnemonic, "call"))   ok = enc_call(ctx, src);
    else if (!strcmp(mnemonic, "jmp"))    ok = enc_jmp(ctx, src);
    else if (!strcmp(mnemonic, "je") || !strcmp(mnemonic, "jz"))  ok = enc_jcc(ctx, src, 0x84);
    else if (!strcmp(mnemonic, "jne") || !strcmp(mnemonic, "jnz")) ok = enc_jcc(ctx, src, 0x85);
    else if (!strcmp(mnemonic, "jae"))    ok = enc_jcc(ctx, src, 0x83);
    else if (!strcmp(mnemonic, "leaq"))   ok = enc_leaq(ctx, src, dst);
    else if (!strcmp(mnemonic, "movabsq"))ok = enc_movabsq(ctx, src, dst);
    else if (!strcmp(mnemonic, "movl"))   ok = enc_movl(ctx, src, dst);
    else if (!strcmp(mnemonic, "movq"))   ok = enc_movq(ctx, src, dst);
    else if (!strcmp(mnemonic, "movsd"))  ok = enc_movsd(ctx, src, dst);
    else if (!strcmp(mnemonic, "movzbl")) ok = enc_movzbl(ctx, src, dst);
    else if (!strcmp(mnemonic, "addsd"))  ok = enc_xmm_rr(ctx, src, dst, 0x58);
    else if (!strcmp(mnemonic, "subsd"))  ok = enc_xmm_rr(ctx, src, dst, 0x5C);
    else if (!strcmp(mnemonic, "mulsd"))  ok = enc_xmm_rr(ctx, src, dst, 0x59);
    else if (!strcmp(mnemonic, "divsd"))  ok = enc_xmm_rr(ctx, src, dst, 0x5E);
    else if (!strcmp(mnemonic, "ucomisd"))ok = enc_ucomisd(ctx, src, dst);
    else if (!strcmp(mnemonic, "pushq"))  ok = enc_pushq_popq(ctx, src, 1);
    else if (!strcmp(mnemonic, "popq"))   ok = enc_pushq_popq(ctx, src, 0);
    else if (!strcmp(mnemonic, "ret"))    { buf_u8(&ctx->text, 0xC3); ok = 1; }
    else if (!strcmp(mnemonic, "nop"))    { buf_u8(&ctx->text, 0x90); ok = 1; }
    else if (!strcmp(mnemonic, "sete"))   ok = enc_setcc(ctx, src, 0x94);
    else if (!strcmp(mnemonic, "setne"))  ok = enc_setcc(ctx, src, 0x95);
    else if (!strcmp(mnemonic, "setb"))   ok = enc_setcc(ctx, src, 0x92);
    else if (!strcmp(mnemonic, "setae"))  ok = enc_setcc(ctx, src, 0x93);
    else if (!strcmp(mnemonic, "seta"))   ok = enc_setcc(ctx, src, 0x97);
    else if (!strcmp(mnemonic, "setbe"))  ok = enc_setcc(ctx, src, 0x96);
    else {
        asm_errorf(ctx, "unsupported mnemonic '%s' (xasm only implements the subset codegen.c emits)", mnemonic);
        ok = 0;
    }
    (void)ok;
}

/* ═══════════════════════════════════════════════════════════════════════
 * ELF64 ET_REL object writer
 * ═══════════════════════════════════════════════════════════════════════ */

typedef struct { char *data; size_t len, cap; } StrTab;
static void strtab_init(StrTab *s) { s->len = 1; s->cap = 256; s->data = (char *)malloc(s->cap); s->data[0] = '\0'; }
static uint32_t strtab_add(StrTab *s, const char *str) {
    size_t n = strlen(str) + 1;
    if (s->len + n > s->cap) { while (s->len + n > s->cap) s->cap *= 2; s->data = (char *)realloc(s->data, s->cap); }
    uint32_t off = (uint32_t)s->len;
    memcpy(s->data + s->len, str, n);
    s->len += n;
    return off;
}

static int write_object(AsmCtx *ctx, const char *out_path) {
    /* Partition symbols into locals (not global, defined) and globals
     * (explicit .globl, OR never defined in this file — an undefined
     * reference is inherently global from the object's point of view,
     * exactly like GNU as treats a used-but-never-declared symbol). */
    int n_local = 0, n_global = 0;
    for (int i = 0; i < ctx->syms.n; i++) {
        Sym *s = &ctx->syms.syms[i];
        if (!s->is_defined) s->is_global = 1; /* undefined => external => global */
        if (s->is_global) n_global++; else n_local++;
    }

    int *order = (int *)malloc(sizeof(int) * (size_t)(n_local + n_global));
    int *sym_to_elfidx = (int *)malloc(sizeof(int) * (size_t)ctx->syms.n);
    int k = 0;
    for (int i = 0; i < ctx->syms.n; i++) if (!ctx->syms.syms[i].is_global) { order[k] = i; sym_to_elfidx[i] = 1 + k; k++; }
    int first_global = 1 + k;
    for (int i = 0; i < ctx->syms.n; i++) if (ctx->syms.syms[i].is_global) { order[k] = i; sym_to_elfidx[i] = 1 + k; k++; }
    (void)n_local;

    StrTab strtab; strtab_init(&strtab);
    StrTab shstrtab; strtab_init(&shstrtab);

    /* Section layout: 0=NULL 1=.text 2=.rodata? 3=.bss? .symtab .strtab .rela.text? .shstrtab */
    int have_rodata = ctx->rodata.len > 0;
    int have_bss = ctx->bss_size > 0;
    int have_relocs = ctx->text_relocs.n > 0;

    int idx = 1;
    int sec_text = idx++;
    int sec_rodata = have_rodata ? idx++ : -1;
    int sec_bss = have_bss ? idx++ : -1;
    int sec_symtab = idx++;
    int sec_strtab = idx++;
    int sec_rela_text = have_relocs ? idx++ : -1;
    int sec_shstrtab = idx++;
    int nsec = idx;

    uint32_t nm_text = strtab_add(&shstrtab, ".text");
    uint32_t nm_rodata = have_rodata ? strtab_add(&shstrtab, ".rodata") : 0;
    uint32_t nm_bss = have_bss ? strtab_add(&shstrtab, ".bss") : 0;
    uint32_t nm_symtab = strtab_add(&shstrtab, ".symtab");
    uint32_t nm_strtab = strtab_add(&shstrtab, ".strtab");
    uint32_t nm_rela_text = have_relocs ? strtab_add(&shstrtab, ".rela.text") : 0;
    uint32_t nm_shstrtab = strtab_add(&shstrtab, ".shstrtab");

    /* Symbol name strings + Elf64_Sym array, in [local..., global...] order */
    int total_syms = 1 + k;
    Elf64_Sym *symarr = (Elf64_Sym *)calloc((size_t)total_syms, sizeof(Elf64_Sym));
    for (int oi = 0; oi < k; oi++) {
        Sym *s = &ctx->syms.syms[order[oi]];
        Elf64_Sym *e = &symarr[1 + oi];
        e->st_name = strtab_add(&strtab, s->name);
        int bind = s->is_global ? STB_GLOBAL : STB_LOCAL;
        int type = s->is_defined && s->section == SEC_TEXT ? STT_FUNC
                 : s->is_defined ? STT_OBJECT : STT_NOTYPE;
        e->st_info = (unsigned char)ELF64_ST_INFO(bind, type);
        if (!s->is_defined) {
            e->st_shndx = SHN_UNDEF; e->st_value = 0;
        } else {
            e->st_shndx = (Elf64_Half)(s->section == SEC_TEXT ? sec_text
                                      : s->section == SEC_RODATA ? sec_rodata
                                      : sec_bss);
            e->st_value = s->value;
        }
    }

    /* Relocations, translated to final symtab indices */
    Elf64_Rela *relarr = NULL;
    if (have_relocs) {
        relarr = (Elf64_Rela *)malloc(sizeof(Elf64_Rela) * (size_t)ctx->text_relocs.n);
        for (int i = 0; i < ctx->text_relocs.n; i++) {
            Reloc *r = &ctx->text_relocs.v[i];
            relarr[i].r_offset = r->offset;
            relarr[i].r_info = ELF64_R_INFO((uint64_t)sym_to_elfidx[r->sym_index], r->type);
            relarr[i].r_addend = r->addend;
        }
    }

    /* Lay out file offsets */
    uint64_t off = sizeof(Elf64_Ehdr);
    uint64_t off_text = off; off += ctx->text.len;
    uint64_t off_rodata = 0; if (have_rodata) { off_rodata = off; off += ctx->rodata.len; }
    uint64_t off_symtab = off; off += (uint64_t)total_syms * sizeof(Elf64_Sym);
    uint64_t off_strtab = off; off += strtab.len;
    uint64_t off_rela = 0; if (have_relocs) { off_rela = off; off += (uint64_t)ctx->text_relocs.n * sizeof(Elf64_Rela); }
    uint64_t off_shstrtab = off; off += shstrtab.len;
    /* Section header table, 8-byte aligned */
    if (off % 8) off += 8 - (off % 8);
    uint64_t off_shdrs = off;

    FILE *f = fopen(out_path, "wb");
    if (!f) { fprintf(stderr, "[xasm] cannot open '%s' for writing: %s\n", out_path, strerror(errno)); return 1; }

    Elf64_Ehdr eh; memset(&eh, 0, sizeof(eh));
    eh.e_ident[0] = ELF_MAG0; eh.e_ident[1] = ELF_MAG1; eh.e_ident[2] = ELF_MAG2; eh.e_ident[3] = ELF_MAG3;
    eh.e_ident[4] = ELFCLASS64; eh.e_ident[5] = ELFDATA2LSB; eh.e_ident[6] = 1;
    eh.e_type = ET_REL; eh.e_machine = EM_X86_64; eh.e_version = 1;
    eh.e_shoff = off_shdrs;
    eh.e_ehsize = sizeof(Elf64_Ehdr);
    eh.e_shentsize = sizeof(Elf64_Shdr);
    eh.e_shnum = (Elf64_Half)nsec;
    eh.e_shstrndx = (Elf64_Half)sec_shstrtab;
    fwrite(&eh, sizeof(eh), 1, f);

    fwrite(ctx->text.data, 1, ctx->text.len, f);
    if (have_rodata) fwrite(ctx->rodata.data, 1, ctx->rodata.len, f);
    fwrite(symarr, sizeof(Elf64_Sym), (size_t)total_syms, f);
    fwrite(strtab.data, 1, strtab.len, f);
    if (have_relocs) fwrite(relarr, sizeof(Elf64_Rela), (size_t)ctx->text_relocs.n, f);
    fwrite(shstrtab.data, 1, shstrtab.len, f);
    {
        long cur = ftell(f);
        while ((uint64_t)cur < off_shdrs) { fputc(0, f); cur++; }
    }

    Elf64_Shdr sh[8]; memset(sh, 0, sizeof(sh));
    /* [0] NULL already zero */
    sh[sec_text].sh_name = nm_text; sh[sec_text].sh_type = SHT_PROGBITS;
    sh[sec_text].sh_flags = SHF_ALLOC | SHF_EXECINSTR;
    sh[sec_text].sh_offset = off_text; sh[sec_text].sh_size = ctx->text.len;
    sh[sec_text].sh_addralign = 16;

    if (have_rodata) {
        sh[sec_rodata].sh_name = nm_rodata; sh[sec_rodata].sh_type = SHT_PROGBITS;
        sh[sec_rodata].sh_flags = SHF_ALLOC;
        sh[sec_rodata].sh_offset = off_rodata; sh[sec_rodata].sh_size = ctx->rodata.len;
        sh[sec_rodata].sh_addralign = 1;
    }
    if (have_bss) {
        sh[sec_bss].sh_name = nm_bss; sh[sec_bss].sh_type = SHT_NOBITS;
        sh[sec_bss].sh_flags = SHF_ALLOC | SHF_WRITE;
        sh[sec_bss].sh_offset = off_text; /* NOBITS: no real file content, offset unused by most tools */
        sh[sec_bss].sh_size = ctx->bss_size;
        sh[sec_bss].sh_addralign = 32;
    }
    sh[sec_symtab].sh_name = nm_symtab; sh[sec_symtab].sh_type = SHT_SYMTAB;
    sh[sec_symtab].sh_offset = off_symtab; sh[sec_symtab].sh_size = (uint64_t)total_syms * sizeof(Elf64_Sym);
    sh[sec_symtab].sh_link = (Elf64_Word)sec_strtab; sh[sec_symtab].sh_info = (Elf64_Word)first_global;
    sh[sec_symtab].sh_addralign = 8; sh[sec_symtab].sh_entsize = sizeof(Elf64_Sym);

    sh[sec_strtab].sh_name = nm_strtab; sh[sec_strtab].sh_type = SHT_STRTAB;
    sh[sec_strtab].sh_offset = off_strtab; sh[sec_strtab].sh_size = strtab.len;
    sh[sec_strtab].sh_addralign = 1;

    if (have_relocs) {
        sh[sec_rela_text].sh_name = nm_rela_text; sh[sec_rela_text].sh_type = SHT_RELA;
        sh[sec_rela_text].sh_offset = off_rela; sh[sec_rela_text].sh_size = (uint64_t)ctx->text_relocs.n * sizeof(Elf64_Rela);
        sh[sec_rela_text].sh_link = (Elf64_Word)sec_symtab; sh[sec_rela_text].sh_info = (Elf64_Word)sec_text;
        sh[sec_rela_text].sh_addralign = 8; sh[sec_rela_text].sh_entsize = sizeof(Elf64_Rela);
    }

    sh[sec_shstrtab].sh_name = nm_shstrtab; sh[sec_shstrtab].sh_type = SHT_STRTAB;
    sh[sec_shstrtab].sh_offset = off_shstrtab; sh[sec_shstrtab].sh_size = shstrtab.len;
    sh[sec_shstrtab].sh_addralign = 1;

    fwrite(sh, sizeof(Elf64_Shdr), (size_t)nsec, f);
    fclose(f);

    if (ctx->verbose)
        fprintf(stderr, "[xasm] %s: .text=%zu .rodata=%zu .bss=%llu syms=%d relocs=%d\n",
                out_path, ctx->text.len, ctx->rodata.len,
                (unsigned long long)ctx->bss_size, total_syms, ctx->text_relocs.n);

    free(order); free(sym_to_elfidx); free(symarr); free(relarr);
    free(strtab.data); free(shstrtab.data);
    return 0;
}

/* ═══════════════════════════════════════════════════════════════════════
 * Public entry point
 * ═══════════════════════════════════════════════════════════════════════ */
int xenlycc_assemble(const char *asm_path, const char *obj_path, int verbose) {
    FILE *in = fopen(asm_path, "r");
    if (!in) { fprintf(stderr, "[xasm] cannot open '%s': %s\n", asm_path, strerror(errno)); return 1; }

    AsmCtx ctx; memset(&ctx, 0, sizeof(ctx));
    buf_init(&ctx.text); buf_init(&ctx.rodata);
    symtab_init(&ctx.syms);
    ctx.cur_section = SEC_TEXT;
    ctx.asm_path = asm_path;
    ctx.verbose = verbose;

    /* getline(): .asciz literals can be arbitrarily long; a fixed buffer
     * would split a line mid-string and garble it. */
    char *line = NULL; size_t line_cap = 0; ssize_t got;
    while ((got = getline(&line, &line_cap, in)) >= 0) {
        ctx.line_no++;
        if (got > 0 && line[got - 1] == '\n') line[got - 1] = '\0';
        process_line(&ctx, line);
    }
    free(line);
    fclose(in);

    if (ctx.had_error) {
        fprintf(stderr, "[xasm] assembly failed\n");
        return 1;
    }

    int rc = write_object(&ctx, obj_path);
    free(ctx.text.data); free(ctx.rodata.data);
    free(ctx.text_relocs.v);
    for (int i = 0; i < ctx.syms.n; i++) free(ctx.syms.syms[i].name);
    free(ctx.syms.syms); free(ctx.syms.table);
    return rc;
}
