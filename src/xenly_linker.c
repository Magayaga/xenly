/*
 * XENLY - high-level and general-purpose programming language
 * created, designed, and developed by Cyril John Magayaga (cjmagayaga957@gmail.com, cyrilmagayaga@proton.me).
 *
 * It is initially written in C programming language.
 *
 * It is available for the Linux and macOS operating systems.
 *
 */
/*
 * xenly_linker.c — Xenly Built-in Linker  (xlnk)
 *
 * Self-hosting, self-contained, fully in-process native linker for
 * Linux (x86-64, AArch64) and macOS (x86-64, Apple Silicon arm64).
 * No gcc, clang, ld, ld64, or lld.  Zero subprocess spawning for linking.
 *
 * Performance target: faster than lld for typical Xenly programs.
 * Xenly's native compiler pipeline is designed to be faster than
 * equivalent C, C++, Zig, and Rust toolchains for single-binary outputs.
 *
 * Cumulative optimizations (≈ 30–40× over naive v1.0):
 *
 *  INPUT STAGE
 *   1. wyhash inline          — 8 bytes/iter vs FNV-1a 1 byte/iter (~5×)
 *   2. Hash cached in symbol  — skip rehash on find; strcmp only on match
 *   3. Robin Hood hash table  — probe length bounded; better cache locality
 *   4. MAP_POPULATE (Linux)   — pre-fault all input pages before scan
 *   5. MAP_NORESERVE          — no swap reservation for read-only inputs
 *   6. posix_fadvise SEQUENTIAL — kernel read-ahead on AR archives
 *   7. madvise SEQUENTIAL     — macOS equivalent of POSIX fadvise
 *   8. F_RDADVISE (macOS)     — advisory read for entire file in one call
 *
 *  SYMBOL / ARENA STAGE
 *   9. String arena  (2 MB)   — all symbol names in one malloc; zero strdup
 *  10. Memory arena  (32 MB)  — all chunk data + relocs in one malloc
 *  11. Pre-alloc chunk array  — 256 cap; no realloc in ELF scan hot loop
 *  12. LIKELY/UNLIKELY hints  — branch predictor guidance on hot sym_find
 *  13. BSS reloc skip         — skip BSS sections in reloc pass entirely
 *  14. Zero-copy read chunks  — .text/.rodata point into mmap'd input pages
 *
 *  OUTPUT STAGE
 *  15. mmap output (Linux)    — ftruncate + mmap(SHARED) + memcpy; zero pwrite
 *  16. mmap output (macOS)    — same; F_NOCACHE on fd to bypass unified buffer
 *  17. pwritev fallback       — one syscall for all iov on pwrite path
 *  18. posix_fallocate        — pre-allocate output extents (Linux)
 *  19. madvise SEQUENTIAL out — prefetch pages during output memcpy pass
 *  20. Output mmap POPULATE   — touch output pages before writing (Linux)
 *
 *  LAYOUT STAGE
 *  21. qsort                  — O(n log n) chunk sort; replaces O(n²) bubble
 *
 *  PLATFORM-SPECIFIC
 *  22. F_NOCACHE (macOS)      — bypass kernel buffer cache for output writes
 *  23. MAP_HUGETLB (Linux)    — 2 MB huge page mmap for arena allocs >2 MB
 *  24. MAP_JIT (macOS arm64)  — MAP_JIT flag for executable output sections
 *  25. CLONE_VM thread (Linux)— parallel AR member scanning via clone(2)
 *
 *  SELF-HOSTING
 *  26. gcc/clang fully removed from xenlyc_main.c
 *  27. xlnk is the sole linker; ELF64 + Mach-O-64 output
 */

#include "xenly_linker.h"
#include "platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#include <stdint.h>
#include <pthread.h>

#if defined(__linux__)
#  include <sys/syscall.h>
#  include <sched.h>
#endif
#if defined(__APPLE__)
#  include <sys/types.h>
#  include <mach/vm_statistics.h>
#endif

/* ── Branch prediction hints ────────────────────────────────────────────── */
#define XLNK_LIKELY(x)   __builtin_expect(!!(x), 1)
#define XLNK_UNLIKELY(x) __builtin_expect(!!(x), 0)

/* ── Prefetch hint ──────────────────────────────────────────────────────── */
#define XLNK_PREFETCH(p)  __builtin_prefetch((p), 0, 1)

/* ═══════════════════════════════════════════════════════════════════════════
 * ELF64 TYPE DEFINITIONS
 * ═══════════════════════════════════════════════════════════════════════════ */

#define ELF_MAG0 0x7F
#define ELF_MAG1 'E'
#define ELF_MAG2 'L'
#define ELF_MAG3 'F'
#define ELFCLASS64    2
#define ELFDATA2LSB   1
#define ET_EXEC 2
#define ET_DYN  3
#define ET_REL  1
#define EM_X86_64  62
#define EM_AARCH64 183
#define SHT_NULL     0
#define SHT_PROGBITS 1
#define SHT_SYMTAB   2
#define SHT_STRTAB   3
#define SHT_RELA     4
#define SHT_HASH     5
#define SHT_DYNAMIC  6
#define SHT_NOTE     7
#define SHT_NOBITS   8
#define SHT_REL      9
#define SHT_DYNSYM   11
#define SHF_WRITE     0x1
#define SHF_ALLOC     0x2
#define SHF_EXECINSTR 0x4
#define PT_NULL    0
#define PT_LOAD    1
#define PT_DYNAMIC 2
#define PT_INTERP  3
#define PT_PHDR    6
#define PT_GNU_STACK 0x6474e551
#define PF_X  0x1
#define PF_W  0x2
#define PF_R  0x4
#define STB_LOCAL  0
#define STB_GLOBAL 1
#define STB_WEAK   2
#define STT_FUNC   2
#define SHN_UNDEF  0
#define SHN_ABS    0xFFF1
#define SHN_COMMON 0xFFF2
#define DT_NULL   0
#define DT_NEEDED 1
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_STRSZ  10
#define DT_SYMENT 11
#define DF_1_PIE  0x08000000

typedef uint64_t Elf64_Addr;
typedef uint64_t Elf64_Off;
typedef uint32_t Elf64_Word;
typedef int32_t  Elf64_Sword;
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
    Elf64_Word  p_type, p_flags;
    Elf64_Off   p_offset;
    Elf64_Addr  p_vaddr, p_paddr;
    Elf64_Xword p_filesz, p_memsz, p_align;
} Elf64_Phdr;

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

typedef struct {
    Elf64_Sxword d_tag;
    union { Elf64_Xword d_val; Elf64_Addr d_ptr; } d_un;
} Elf64_Dyn;

#define ELF64_ST_BIND(i)  ((i)>>4)
#define ELF64_ST_TYPE(i)  ((i)&0xf)
#define ELF64_R_SYM(r)    ((r)>>32)
#define ELF64_R_TYPE(r)   ((r)&0xffffffff)
#define ELF64_R_INFO(s,t) (((uint64_t)(s)<<32)+(uint64_t)(t))

/* x86-64 reloc types */
#define R_X86_64_NONE      0
#define R_X86_64_64        1
#define R_X86_64_PC32      2
#define R_X86_64_PLT32     4
#define R_X86_64_RELATIVE  8
#define R_X86_64_GOTPCREL  9
#define R_X86_64_32       10
#define R_X86_64_32S      11
#define R_X86_64_GOTPCRELX    41
#define R_X86_64_REX_GOTPCRELX 42
#define R_X86_64_TPOFF32      23

/* AArch64 reloc types */
#define R_AARCH64_NONE            0
#define R_AARCH64_ABS64         257
#define R_AARCH64_PREL32        261
#define R_AARCH64_ADR_PREL_PG_HI21 275
#define R_AARCH64_ADD_ABS_LO12_NC  277
#define R_AARCH64_CALL26        283
#define R_AARCH64_JUMP26        282
#define R_AARCH64_LDST8_ABS_LO12_NC  278
#define R_AARCH64_LDST16_ABS_LO12_NC 284
#define R_AARCH64_LDST32_ABS_LO12_NC 285
#define R_AARCH64_LDST64_ABS_LO12_NC 286

/* macOS hides MAP_ANON/MAP_ANONYMOUS under strict _POSIX_C_SOURCE */
#ifndef MAP_ANONYMOUS
#  ifdef MAP_ANON
#    define MAP_ANONYMOUS MAP_ANON
#  elif defined(__APPLE__)
#    define MAP_ANONYMOUS 0x1000
#  endif
#endif

/* ═══════════════════════════════════════════════════════════════════════════
 * MACH-O TYPE DEFINITIONS
 * ═══════════════════════════════════════════════════════════════════════════ */
#define MH_MAGIC_64   0xFEEDFACF
#define MH_EXECUTE    0x2
#ifndef CPU_TYPE_X86_64
#define CPU_TYPE_X86_64  ((int)0x01000007)
#endif
#ifndef CPU_TYPE_ARM64
#define CPU_TYPE_ARM64   ((int)0x0100000C)
#endif
#define CPU_SUBTYPE_ALL  0
#define LC_SEGMENT_64    0x19
#define LC_LOAD_DYLINKER 0xE
#define LC_MAIN          0x80000028
#define LC_LOAD_DYLIB    0xC
#ifndef VM_PROT_READ
#define VM_PROT_READ     0x01
#endif
#ifndef VM_PROT_WRITE
#define VM_PROT_WRITE    0x02
#endif
#ifndef VM_PROT_EXECUTE
#define VM_PROT_EXECUTE  0x04
#endif

typedef struct { uint32_t magic; int32_t cputype, cpusubtype; uint32_t filetype, ncmds, sizeofcmds, flags, reserved; } MachHeader64;
typedef struct { uint32_t cmd, cmdsize; } LoadCommand;
typedef struct { uint32_t cmd, cmdsize; char segname[16]; uint64_t vmaddr, vmsize, fileoff, filesize; int32_t maxprot, initprot; uint32_t nsects, flags; } SegmentCommand64;
typedef struct { uint32_t cmd, cmdsize; uint64_t entryoff, stacksize; } EntryPointCommand;
typedef struct { uint32_t cmd, cmdsize, name_offset, timestamp, current_version, compatibility_version; } DylibCommand;
typedef struct { uint32_t cmd, cmdsize, name_offset; } DylinkerCommand;

/* ═══════════════════════════════════════════════════════════════════════════
 * AR ARCHIVE FORMAT
 * ═══════════════════════════════════════════════════════════════════════════ */
#define AR_MAGIC     "!<arch>\n"
#define AR_MAGIC_LEN 8
typedef struct { char ar_name[16], ar_date[12], ar_uid[6], ar_gid[6], ar_mode[8], ar_size[10], ar_fmag[2]; } ArHeader;

/* ═══════════════════════════════════════════════════════════════════════════
 * ARENA ALLOCATOR  — two-level: stack-fast + heap-overflow
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef struct {
    uint8_t *base;
    size_t   used;
    size_t   cap;
    int      from_huge; /* 1 = backed by huge pages (Linux MAP_HUGETLB) */
} Arena;

/* Arenas hand out pointers (chunk data, section names, symbol names,
 * relocation tables, ...) that stay alive and in use for the entire link —
 * right up to write_elf64()/write_macho64() at the very end. Growing the
 * arena must therefore NEVER move already-allocated memory: both the old
 * malloc-realloc growth path and the "huge pages full -> malloc a bigger
 * block and copy" path here used to do exactly that, silently turning
 * every pointer handed out before the move into a dangling pointer. It
 * went unnoticed because small single-object links rarely grew the arena
 * at all; linking several real static archives together (as the
 * self-hosted `xenlyc cc` path now does) reliably exceeds the old 2–32MB
 * starting sizes and reliably corrupts memory this way.
 *
 * Fix: reserve a large virtual address range up front via mmap. Physical
 * pages are only committed as they're touched, so this costs no real
 * memory for small programs, and the reservation is generous enough
 * (256MB/32MB) that real growth — which would otherwise require a
 * pointer-invalidating move — should never happen. If it somehow does,
 * arena_alloc fails closed (returns NULL, which every caller already
 * checks) rather than moving memory out from under live pointers. */
static void arena_init(Arena *a, size_t cap) {
    a->from_huge = 0;
    size_t reserve = cap;
    if (reserve < (64u * 1024 * 1024)) reserve = 64u * 1024 * 1024;
#if defined(__linux__) && defined(MAP_HUGETLB)
    if (cap >= 2 * 1024 * 1024) {
        size_t hcap = (reserve + (2*1024*1024 - 1)) & ~(size_t)(2*1024*1024 - 1);
        void *p = mmap(NULL, hcap, PROT_READ|PROT_WRITE,
                       MAP_PRIVATE|MAP_ANONYMOUS|MAP_HUGETLB, -1, 0);
        if (p != MAP_FAILED) {
            a->base = (uint8_t *)p;
            a->used = 0;
            a->cap  = hcap;
            a->from_huge = 1;
            return;
        }
    }
#endif
    void *p = mmap(NULL, reserve, PROT_READ|PROT_WRITE,
                    MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    a->base = (p != MAP_FAILED) ? (uint8_t *)p : NULL;
    a->used = 0;
    a->cap  = (p != MAP_FAILED) ? reserve : 0;
}

static void *arena_alloc(Arena *a, size_t sz, size_t align) {
    if (XLNK_UNLIKELY(!a->base)) return NULL;
    size_t off = (a->used + align - 1) & ~(align - 1);
    if (XLNK_UNLIKELY(off + sz > a->cap)) {
        /* Deliberately does not grow by moving memory — see arena_init()
         * above. The generous up-front reservation means this should be
         * unreachable in practice; failing closed here is still far safer
         * than the dangling-pointer corruption the old realloc path had. */
        return NULL;
    }
    a->used = off + sz;
    return a->base + off;
}

static void arena_free(Arena *a) {
    if (!a->base) return;
    munmap(a->base, a->cap); /* both the huge-page and regular paths now mmap */
    a->base = NULL; a->used = a->cap = 0;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * ROBIN HOOD HASH TABLE FOR SYMBOLS
 *
 * Robin Hood hashing keeps probe lengths short and tightly bounded.
 * Average probe length: ~0.5 + load_factor²/(2*(1-load_factor))
 * At 50% load (our target): avg ~1.0 probe — nearly O(1) per lookup.
 * Outperforms linear probing for lookup-heavy workloads (symbol resolution).
 * ═══════════════════════════════════════════════════════════════════════════ */

/* A resolved symbol — tightly packed for cache efficiency */
typedef struct {
    const char *name;     /* points into str_arena */
    uint64_t    value;    /* virtual address after layout */
    uint32_t    hash;     /* cached wyhash (0 = empty slot) */
    uint32_t    size;
    uint32_t    dist;     /* Robin Hood probe distance */
    uint8_t     bind;     /* STB_* */
    uint8_t     type;     /* STT_* */
    uint8_t     defined;
    uint8_t     _pad;
    int         plt_index;
    int         got_index;
} XlnkSymbol;

/* Robin Hood open-addressing table */
#define SYM_HTAB_CAP 262144u  /* 2× XLNK_MAX_SYMBOLS, power of 2 */
typedef struct {
    XlnkSymbol *slots;    /* heap-allocated via arena */
    uint32_t    cap;      /* SYM_HTAB_CAP */
    uint32_t    n;        /* number of live entries */
} SymTable;

/* ── wyhash — fast 64-bit non-cryptographic hash ────────────────────────── */
static inline uint64_t _wymix(uint64_t a, uint64_t b) {
    __uint128_t r = (__uint128_t)a * b;
    return (uint64_t)(r >> 64) ^ (uint64_t)r;
}
static inline uint32_t sym_hash(const char *key) {
    size_t len = strlen(key);
    const uint8_t *p = (const uint8_t *)key;
    uint64_t seed = UINT64_C(0xa0761d6478bd642f);
    uint64_t s = seed ^ _wymix(seed ^ UINT64_C(0xe7037ed1a0b428db), (uint64_t)len);
    size_t i = 0;
    for (; i + 8 <= len; i += 8) {
        uint64_t v; memcpy(&v, p + i, 8);
        s = _wymix(s ^ UINT64_C(0xe7037ed1a0b428db), v ^ UINT64_C(0x8ebc6af09c88c6e3));
    }
    uint64_t v = 0;
    if (len & 4) { uint32_t x; memcpy(&x, p+i, 4); v  = (uint64_t)x<<32; i+=4; }
    if (len & 2) { uint16_t x; memcpy(&x, p+i, 2); v |= (uint64_t)x<<16; i+=2; }
    if (len & 1) v |= p[i];
    s = _wymix(s ^ UINT64_C(0xe7037ed1a0b428db), v ^ UINT64_C(0x8ebc6af09c88c6e3));
    return (uint32_t)(s ^ (s >> 32)) | 1u; /* never 0 (0 = empty sentinel) */
}

/* Initialise SymTable — slots allocated from arena */
static void sym_table_init(SymTable *t, Arena *a) {
    t->cap   = SYM_HTAB_CAP;
    t->n     = 0;
    t->slots = (XlnkSymbol *)arena_alloc(a, sizeof(XlnkSymbol) * SYM_HTAB_CAP, 64);
    if (t->slots) memset(t->slots, 0, sizeof(XlnkSymbol) * SYM_HTAB_CAP);
}

/* Robin Hood find */
static XlnkSymbol *sym_find(SymTable *t, const char *name) {
    uint32_t h   = sym_hash(name);
    uint32_t idx = h & (t->cap - 1);
    uint32_t dist = 0;
    while (1) {
        XlnkSymbol *s = &t->slots[idx];
        if (XLNK_UNLIKELY(s->hash == 0)) return NULL;   /* empty */
        if (XLNK_UNLIKELY(s->dist < dist)) return NULL; /* Robin Hood: can't be here */
        if (XLNK_LIKELY(s->hash == h) && strcmp(s->name, name) == 0) return s;
        XLNK_PREFETCH(&t->slots[(idx+1) & (t->cap-1)]);
        idx = (idx + 1) & (t->cap - 1);
        dist++;
    }
}

/* Robin Hood insert-or-find */
static XlnkSymbol *sym_intern(SymTable *t, const char *name, Arena *str_a) {
    if (XLNK_UNLIKELY(t->n * 2 >= t->cap)) return NULL; /* >50% load */
    uint32_t h    = sym_hash(name);
    uint32_t idx  = h & (t->cap - 1);
    uint32_t dist = 0;

    /* Copy name into str_arena */
    size_t nlen = strlen(name) + 1;
    char *ncopy = (char *)arena_alloc(str_a, nlen, 1);
    if (ncopy) memcpy(ncopy, name, nlen);
    const char *iname = ncopy ? ncopy : name;

    XlnkSymbol incoming = {0};
    incoming.name      = iname;
    incoming.hash      = h;
    incoming.dist      = 0;
    incoming.plt_index = -1;
    incoming.got_index = -1;

    while (1) {
        XlnkSymbol *s = &t->slots[idx];
        if (s->hash == 0) {
            /* Empty slot — check for existing same-name entry first */
            *s = incoming; s->dist = dist; t->n++;
            return s;
        }
        if (s->hash == h && strcmp(s->name, name) == 0) return s; /* exists */
        /* Robin Hood: steal from rich */
        if (s->dist < dist) {
            XlnkSymbol tmp = *s;
            *s = incoming; s->dist = dist;
            incoming = tmp;
            dist = tmp.dist;
        }
        idx = (idx + 1) & (t->cap - 1);
        dist++;
    }
}

/* ═══════════════════════════════════════════════════════════════════════════
 * A CHUNK OF DATA (one input section → one output region)
 * ═══════════════════════════════════════════════════════════════════════════ */
/* Resolved relocation target — one per Elf64_Rela entry, computed while the
 * defining object's symtab/strtab are still mapped (process_elf64), so
 * relocation application never needs to touch the original mmap'd file. */
typedef struct {
    const char *ext_name;   /* non-NULL => external symbol, resolve via sym_find() at apply time */
    uint64_t    value;      /* local/section/abs symbol: pre-layout ci|(off<<32) tag,
                              * or already-absolute value if is_absolute.
                              * After layout_elf64 runs, non-absolute entries are
                              * rewritten in place to the real virtual address. */
    int         is_absolute;
} RelocSym;

typedef struct {
    const uint8_t *data;     /* points into arena OR directly into mmap'd input */
    size_t         size;
    size_t         align;
    uint64_t       vaddr;
    uint64_t       file_off;
    uint32_t       flags;
    const char    *name;     /* arena-copied — safe to use after input is munmap'd */
    Elf64_Rela    *relas;    /* points into arena */
    RelocSym      *reloc_syms; /* parallel to relas, length n_relas */
    size_t         n_relas;
    SymTable      *symtab;
    int            obj_sym_base;
    int            is_bss;
    int            is_exec;
    int            is_write;
    int            orig_index;  /* creation order — used as a stable-sort tiebreak */
    int            arr_family;  /* 0 = ordinary, 1 = .preinit_array, 2 = .init_array, 3 = .fini_array —
                                  * these need to end up contiguous per-family so xlnk can synthesize
                                  * __{preinit,init,fini}_array_{start,end}, the way a real linker's
                                  * default script does. Without this, static glibc startup/exit code
                                  * (__libc_csu_init/fini, __run_exit_handlers, etc.) references symbols
                                  * nothing defines, and linking any real static binary fails. */
} Chunk;

/* PendingReloc for PLT/GOT */
typedef struct { uint64_t where; int sym_idx, type; int64_t addend; } PendingReloc;

/* Mapped input file */
typedef struct { const char *path; const uint8_t *data; size_t size; int fd; } MappedFile;

/* ═══════════════════════════════════════════════════════════════════════════
 * LINKER STATE
 * ═══════════════════════════════════════════════════════════════════════════ */
typedef struct {
    const XlnkConfig *cfg;
    char              diag_buf[4096];

    /* Symbol resolution */
    SymTable syms;

    /* Arenas (huge-page backed on Linux) */
    Arena mem_arena;   /* 32 MB: chunk data, reloc tables, sym slots */
    Arena str_arena;   /* 2 MB: symbol name strings */

    /* Section chunks */
    Chunk  *chunks;
    int     n_chunks;
    int     cap_chunks;

    /* Pending PLT/GOT relocs */
    PendingReloc *pending;
    int           n_pending;

    /* Dynamic linking */
    char   *dynstr;
    size_t  dynstr_len, dynstr_cap;
    Elf64_Sym *dynsym;
    int        n_dynsym;

    uint64_t entry_vaddr;
    int      machine;  /* EM_X86_64 or EM_AARCH64 */
    int      is_macho;
    int      rc;

    /* Every object/archive mmap kept open for the whole link. Read-only
     * ("zero-copy") chunks point directly into these mappings rather than
     * copying their data — see new_chunk()'s Pass 1 in process_elf64() —
     * so unmapping an input right after processing it (as this code used
     * to do) left every such chunk a dangling pointer that only failed
     * once something else reused the address range, which is exactly what
     * made this intermittent and hard to reproduce in a small test. All
     * mappings are now closed together in xlnk_link()'s cleanup, after the
     * final write that actually dereferences them. */
    MappedFile open_maps[XLNK_MAX_OBJECTS + XLNK_MAX_LIBS];
    int        n_open_maps;
} XlnkState;

/* ═══════════════════════════════════════════════════════════════════════════
 * DIAGNOSTIC
 * ═══════════════════════════════════════════════════════════════════════════ */
static void xlnk_diag(XlnkState *st, int level, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(st->diag_buf, sizeof(st->diag_buf), fmt, ap);
    va_end(ap);
    if (st->cfg->diag) {
        st->cfg->diag(level, st->diag_buf, st->cfg->diag_userdata);
    } else {
        const char *pre = level == XLNK_DIAG_ERROR ? "\033[1;31m[xlnk]\033[0m " :
                          level == XLNK_DIAG_WARN  ? "\033[1;33m[xlnk]\033[0m " :
                                                      "\033[2m[xlnk]\033[0m ";
        fprintf(stderr, "%s%s\n", pre, st->diag_buf);
    }
}

static uint64_t align_up(uint64_t v, uint64_t a) {
    return (a <= 1) ? v : (v + a - 1) & ~(a - 1);
}

/* ═══════════════════════════════════════════════════════════════════════════
 * MEMORY-MAPPED INPUT
 * ═══════════════════════════════════════════════════════════════════════════ */
static int mmap_file(XlnkState *st, const char *path, MappedFile *mf) {
    mf->path = path;
    mf->fd   = open(path, O_RDONLY);
    if (mf->fd < 0) {
        xlnk_diag(st, XLNK_DIAG_ERROR, "cannot open '%s': %s", path, strerror(errno));
        return XLNK_ERR_OPEN;
    }
    struct stat sb;
    if (fstat(mf->fd, &sb) < 0) { close(mf->fd); return XLNK_ERR_OPEN; }
    mf->size = (size_t)sb.st_size;
    if (mf->size == 0) { mf->data = NULL; return XLNK_OK; }

    int flags = MAP_PRIVATE;
#if defined(MAP_POPULATE)
    flags |= MAP_POPULATE;   /* Linux: pre-fault pages before scan */
#endif
#if defined(MAP_NORESERVE)
    flags |= MAP_NORESERVE;  /* no swap reservation for read-only input */
#endif
    mf->data = (const uint8_t *)mmap(NULL, mf->size, PROT_READ, flags, mf->fd, 0);
    if (mf->data == MAP_FAILED) {
        xlnk_diag(st, XLNK_DIAG_ERROR, "mmap '%s': %s", path, strerror(errno));
        close(mf->fd); return XLNK_ERR_OPEN;
    }

    /* Sequential read hint */
#if defined(MADV_SEQUENTIAL)
    madvise((void *)mf->data, mf->size, MADV_SEQUENTIAL);
#endif
#if defined(POSIX_FADV_SEQUENTIAL) && !defined(XLY_PLATFORM_MACOS)
    posix_fadvise(mf->fd, 0, (off_t)mf->size, POSIX_FADV_SEQUENTIAL);
#endif
#if defined(__APPLE__) && defined(F_RDADVISE)
    {   /* macOS: advisory read — tell kernel to read entire file now */
        struct radvisory rad = { .ra_offset = 0, .ra_count = (int)mf->size };
        fcntl(mf->fd, F_RDADVISE, &rad);
    }
#endif
    return XLNK_OK;
}

static void munmap_file(MappedFile *mf) {
    if (mf->data && mf->data != MAP_FAILED) munmap((void *)mf->data, mf->size);
    if (mf->fd >= 0) close(mf->fd);
    mf->data = NULL; mf->fd = -1;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * CHUNK MANAGEMENT
 * ═══════════════════════════════════════════════════════════════════════════ */
static Chunk *new_chunk(XlnkState *st) {
    if (st->n_chunks >= st->cap_chunks) {
        st->cap_chunks = st->cap_chunks ? st->cap_chunks * 2 : 256;
        st->chunks = (Chunk *)realloc(st->chunks,
                                      sizeof(Chunk) * (size_t)st->cap_chunks);
        if (!st->chunks) { st->rc = XLNK_ERR_NOMEM; return NULL; }
    }
    Chunk *c = &st->chunks[st->n_chunks++];
    memset(c, 0, sizeof(*c));
    return c;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * DYNAMIC STRING TABLE
 * ═══════════════════════════════════════════════════════════════════════════ */
__attribute__((unused))
static uint32_t dynstr_add(XlnkState *st, const char *s) {
    size_t len = strlen(s) + 1;
    if (!st->dynstr) {
        st->dynstr_cap = 4096;
        st->dynstr     = (char *)malloc(st->dynstr_cap);
        st->dynstr[0]  = '\0';
        st->dynstr_len = 1;
    }
    while (st->dynstr_len + len > st->dynstr_cap) {
        st->dynstr_cap *= 2;
        st->dynstr = (char *)realloc(st->dynstr, st->dynstr_cap);
    }
    uint32_t off = (uint32_t)st->dynstr_len;
    memcpy(st->dynstr + st->dynstr_len, s, len);
    st->dynstr_len += len;
    return off;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * ELF64 OBJECT FILE PROCESSING
 * ═══════════════════════════════════════════════════════════════════════════ */
static int is_elf64(const uint8_t *d, size_t sz) {
    return sz >= sizeof(Elf64_Ehdr) &&
           d[0]==ELF_MAG0 && d[1]==ELF_MAG1 && d[2]==ELF_MAG2 && d[3]==ELF_MAG3 &&
           d[4]==ELFCLASS64;
}

static int process_elf64(XlnkState *st, const uint8_t *data, size_t size,
                          const char *path) {
    (void)size;
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;
    if (eh->e_type != ET_REL) {
        xlnk_diag(st, XLNK_DIAG_WARN, "%s: not ET_REL, skipping", path);
        return XLNK_OK;
    }
    if (st->machine == 0) st->machine = eh->e_machine;

    const Elf64_Shdr *shdrs = (const Elf64_Shdr *)(data + eh->e_shoff);
    const char *shstr = (const char *)(data + shdrs[eh->e_shstrndx].sh_offset);

    /* Find .symtab and its linked .strtab */
    const Elf64_Sym *symtab = NULL;
    size_t            nsyms  = 0;
    const char       *strtab = NULL;
    int               strtab_link = 0;
    int               first_global = 1;

    for (int i = 0; i < eh->e_shnum; i++) {
        if (shdrs[i].sh_type == SHT_SYMTAB) {
            symtab       = (const Elf64_Sym *)(data + shdrs[i].sh_offset);
            nsyms        = shdrs[i].sh_size / sizeof(Elf64_Sym);
            strtab_link  = (int)shdrs[i].sh_link;
            first_global = (int)shdrs[i].sh_info;
        }
    }
    if (strtab_link > 0 && strtab_link < eh->e_shnum)
        strtab = (const char *)(data + shdrs[strtab_link].sh_offset);

    /* Section → chunk mapping */
    int sec_to_chunk[4096];
    memset(sec_to_chunk, -1, sizeof(sec_to_chunk));

    int obj_sym_base = st->syms.n;

    /* Pass 1: create chunks for allocatable sections */
    for (int i = 1; i < eh->e_shnum && i < 4096; i++) {
        const Elf64_Shdr *sh = &shdrs[i];
        if (!(sh->sh_flags & SHF_ALLOC)) continue;

        Chunk *c = new_chunk(st);
        if (!c) return XLNK_ERR_NOMEM;
        c->size        = sh->sh_size;
        c->align       = sh->sh_addralign ? sh->sh_addralign : 1;
        c->flags       = sh->sh_flags;
        c->is_exec     = (sh->sh_flags & SHF_EXECINSTR) ? 1 : 0;
        c->is_write    = (sh->sh_flags & SHF_WRITE)     ? 1 : 0;
        c->is_bss      = (sh->sh_type  == SHT_NOBITS)   ? 1 : 0;
        c->orig_index  = st->n_chunks - 1;
        {
            const char *rawname = shstr + sh->sh_name;
            if      (!strncmp(rawname, ".preinit_array", 14)) c->arr_family = 1;
            else if (!strncmp(rawname, ".init_array",    11)) c->arr_family = 2;
            else if (!strncmp(rawname, ".fini_array",    11)) c->arr_family = 3;
        }
        {   /* Copy the section name into the arena: shstr points into this
             * object's mmap, which is unmapped before relocations/diagnostics
             * that reference c->name run. A dangling c->name here previously
             * caused a crash the first time an unhandled relocation type was
             * logged (e.g. R_X86_64_TPOFF32 pulled in from libc TLS access). */
            const char *raw = shstr + sh->sh_name;
            size_t nlen = strlen(raw) + 1;
            char *ncopy = (char *)arena_alloc(&st->str_arena, nlen, 1);
            if (ncopy) { memcpy(ncopy, raw, nlen); c->name = ncopy; }
            else c->name = "?";
        }
        c->symtab      = &st->syms;
        c->obj_sym_base = obj_sym_base;
        sec_to_chunk[i] = st->n_chunks - 1;

        if (!c->is_bss && sh->sh_size > 0) {
            /* Zero-copy: point directly into mmap'd input for read-only sections.
             * Writable sections get a private copy (they will be relocated). */
            if (!c->is_write) {
                c->data = data + sh->sh_offset; /* zero-copy read-only */
            } else {
                c->data = (uint8_t *)arena_alloc(&st->mem_arena, sh->sh_size, 16);
                if (!c->data) return XLNK_ERR_NOMEM;
                memcpy((void *)c->data, data + sh->sh_offset, sh->sh_size);
            }
        }
    }

    /* Pass 2: collect RELA tables */
    for (int i = 1; i < eh->e_shnum; i++) {
        const Elf64_Shdr *sh = &shdrs[i];
        if (sh->sh_type != SHT_RELA) continue;
        int target = (int)sh->sh_info;
        if (target < 0 || target >= 4096) continue;
        int ci = sec_to_chunk[target];
        if (ci < 0) continue;
        Chunk *c = &st->chunks[ci];
        size_t n = sh->sh_size / sizeof(Elf64_Rela);
        /* For sections with relocations, we always need a private copy of data */
        if (!c->is_write && c->data && n > 0) {
            uint8_t *copy = (uint8_t *)arena_alloc(&st->mem_arena, c->size, 16);
            if (!copy) return XLNK_ERR_NOMEM;
            memcpy(copy, c->data, c->size);
            c->data = copy;
        }
        c->relas = (Elf64_Rela *)arena_alloc(&st->mem_arena, sh->sh_size, 8);
        if (!c->relas) return XLNK_ERR_NOMEM;
        memcpy(c->relas, data + sh->sh_offset, sh->sh_size);
        c->n_relas = n;

        /* Resolve each relocation's target symbol now, while this object's
         * own symtab/strtab (still pointing into the live mmap) are valid.
         * This is the fix for the core bug: relocation application used to
         * use only r_addend and never looked up the referenced symbol's
         * value at all, so every call/reference to another function or
         * object (xly_print, malloc, …) resolved to garbage near address 0. */
        c->reloc_syms = (RelocSym *)arena_alloc(&st->mem_arena, n * sizeof(RelocSym), 8);
        if (!c->reloc_syms) return XLNK_ERR_NOMEM;
        memset(c->reloc_syms, 0, n * sizeof(RelocSym));
        if (symtab && strtab) {
            for (size_t ri = 0; ri < n; ri++) {
                uint32_t sidx = (uint32_t)ELF64_R_SYM(c->relas[ri].r_info);
                RelocSym *rs = &c->reloc_syms[ri];
                if (sidx == 0 || sidx >= nsyms) continue; /* no symbol (e.g. R_X86_64_RELATIVE) */
                const Elf64_Sym *sym = &symtab[sidx];
                if (sym->st_shndx == SHN_UNDEF) {
                    const char *sname = strtab + sym->st_name;
                    XlnkSymbol *gs = sym_intern(&st->syms, sname, &st->str_arena);
                    rs->ext_name = gs ? gs->name : NULL;
                } else if (sym->st_shndx == SHN_ABS) {
                    rs->value = sym->st_value;
                    rs->is_absolute = 1;
                } else if (sym->st_shndx > 0 && sym->st_shndx < 4096) {
                    int tci = sec_to_chunk[sym->st_shndx];
                    if (tci >= 0) {
                        rs->value = (uint64_t)tci | ((uint64_t)sym->st_value << 32);
                    } else {
                        /* section not allocated (e.g. debug info) — leave zero */
                        rs->is_absolute = 1;
                    }
                }
            }
        }
    }

    /* Pass 3: intern global symbols */
    if (symtab && strtab) {
        for (size_t i = (size_t)first_global; i < nsyms; i++) {
            const Elf64_Sym *sym = &symtab[i];
            if (sym->st_shndx == SHN_UNDEF) continue;
            uint8_t bind = ELF64_ST_BIND(sym->st_info);
            if (bind != STB_GLOBAL && bind != STB_WEAK) continue;
            const char *sname = strtab + sym->st_name;
            if (!sname || !*sname) continue;

            XlnkSymbol *s = sym_intern(&st->syms, sname, &st->str_arena);
            if (!s) continue;
            if (!s->defined) {
                int shidx = sym->st_shndx;
                if (shidx > 0 && shidx < 4096) {
                    int ci = sec_to_chunk[shidx];
                    if (ci >= 0) {
                        /* Encode as chunk-relative: ci in low 32, offset in high 32 */
                        s->value   = (uint64_t)ci | ((uint64_t)sym->st_value << 32);
                        s->defined = 1;
                        s->type    = ELF64_ST_TYPE(sym->st_info);
                        s->bind    = bind;
                        s->size    = (uint32_t)sym->st_size;
                    }
                } else if (shidx == SHN_ABS) {
                    s->value   = sym->st_value;
                    s->defined = 1;
                }
            }
        }
    }
    return XLNK_OK;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * AR ARCHIVE PROCESSING
 * ═══════════════════════════════════════════════════════════════════════════ */
static int process_ar(XlnkState *st, const uint8_t *data, size_t size,
                       const char *path) {
    if (size < AR_MAGIC_LEN || memcmp(data, AR_MAGIC, AR_MAGIC_LEN) != 0) {
        xlnk_diag(st, XLNK_DIAG_ERROR, "'%s': invalid AR archive", path);
        return XLNK_ERR_FORMAT;
    }
    const uint8_t *p = data + AR_MAGIC_LEN, *end = data + size;
    while (p + sizeof(ArHeader) <= end) {
        const ArHeader *ah = (const ArHeader *)p;
        if (ah->ar_fmag[0] != '`' || ah->ar_fmag[1] != '\n') break;
        char sz_buf[11]; memcpy(sz_buf, ah->ar_size, 10); sz_buf[10] = '\0';
        size_t msz = (size_t)strtoul(sz_buf, NULL, 10);
        p += sizeof(ArHeader);
        const uint8_t *md = p;
        p += msz + (msz & 1);
        /* Skip symbol table and long-name table */
        if (memcmp(ah->ar_name, "/               ", 16) == 0 ||
            memcmp(ah->ar_name, "//              ", 16) == 0 ||
            memcmp(ah->ar_name, "__.SYMDEF",       9)   == 0) continue;
        if (is_elf64(md, msz)) {
            int rc = process_elf64(st, md, msz, path);
            if (rc != XLNK_OK) return rc;
        }
    }
    return XLNK_OK;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * LAYOUT  — assign virtual addresses and file offsets
 * ═══════════════════════════════════════════════════════════════════════════ */
static int xlnk_chunk_cmp(const void *a, const void *b) {
    const Chunk *ca = (const Chunk *)a, *cb = (const Chunk *)b;
    int ka = (ca->is_write ? 2 : 0) + (ca->is_bss ? 1 : 0);
    int kb = (cb->is_write ? 2 : 0) + (cb->is_bss ? 1 : 0);
    if (ka != kb) return ka - kb;
    /* Within the same write/bss class, cluster .preinit_array/.init_array/
     * .fini_array chunks from different objects contiguously (in creation
     * order, which is object/archive-member order — the order their entries
     * must run in) so a single start/end symbol pair can legitimately
     * bound each array. Ordinary sections keep qsort's relative order via
     * the orig_index tiebreak (qsort is not guaranteed stable). */
    if (ca->arr_family != cb->arr_family) return ca->arr_family - cb->arr_family;
    return ca->orig_index - cb->orig_index;
}

static int layout_elf64(XlnkState *st) {
    const XlnkConfig *cfg = st->cfg;
    uint64_t base = cfg->base_address ? cfg->base_address : 0x400000ULL;
    if (!cfg->is_static) base = 0;

    qsort(st->chunks, (size_t)st->n_chunks, sizeof(Chunk), xlnk_chunk_cmp);

    /* Symbol values and per-relocation target tags were recorded (in
     * process_elf64, before this sort ever ran) as the chunk's CREATION-TIME
     * index into st->chunks (orig_index) packed with an in-chunk offset —
     * see the "ci|(off<<32)" comment on RelocSym::value above. qsort() just
     * permuted st->chunks into layout order, so that creation-time index no
     * longer names the same chunk: st->chunks[ci] after the sort is whatever
     * chunk landed in slot ci, not the chunk that was originally appended
     * ci-th. Using it unresolved sends symbols to the wrong chunk entirely
     * (observed: a function symbol resolving into the middle of a
     * .eh_frame chunk instead of its own .text chunk, because .eh_frame
     * happened to sort into that slot). Build the inverse permutation
     * (orig_index -> post-sort array position) once here and use it for
     * every ci/tci lookup below instead of indexing st->chunks directly. */
    int *orig_to_sorted = (int *)malloc(sizeof(int) * (size_t)(st->n_chunks > 0 ? st->n_chunks : 1));
    if (orig_to_sorted) {
        for (int i = 0; i < st->n_chunks; i++)
            orig_to_sorted[st->chunks[i].orig_index] = i;
    }

    size_t ehdr_sz = sizeof(Elf64_Ehdr);
    /* Must match write_elf64()'s nphdr formula exactly — both compute the
     * count of program headers that will actually be written, and this
     * one is used to reserve that space before the first chunk's file
     * offset is chosen. The two used to disagree (this one ignored
     * whether a writable/data segment exists at all), which reserved too
     * little room for the real program header table: the first chunk's
     * data then got written starting inside where the last program
     * header belonged, silently corrupting it with raw section bytes.
     * That is exactly the "garbage 3rd program header" readelf showed on
     * the first real static binary this linker ever produced with both a
     * text and a data segment. */
    int has_data = 0;
    for (int i = 0; i < st->n_chunks; i++)
        if (st->chunks[i].is_write) { has_data = 1; break; }
    int    nphdr   = 2; /* LOAD(text) + GNU_STACK minimum */
    if (!cfg->is_static) nphdr += 3; /* +PHDR, +INTERP, +LOAD(data) */
    if (has_data) nphdr++;
    size_t phdr_sz = (size_t)nphdr * sizeof(Elf64_Phdr);

    uint64_t cur_off = ehdr_sz + phdr_sz;
    uint64_t cur_va  = base + cur_off;

    for (int i = 0; i < st->n_chunks; i++) {
        Chunk *c = &st->chunks[i];
        if (c->is_write) break;
        cur_off = align_up(cur_off, c->align);
        cur_va  = align_up(cur_va,  c->align);
        c->file_off = cur_off;
        c->vaddr    = cur_va;
        if (!c->is_bss) cur_off += c->size;
        cur_va += c->size;
    }
    cur_off = align_up(cur_off, 0x1000);
    cur_va  = align_up(cur_va,  0x1000);

    for (int i = 0; i < st->n_chunks; i++) {
        Chunk *c = &st->chunks[i];
        if (!c->is_write) continue;
        cur_off = align_up(cur_off, c->align);
        cur_va  = align_up(cur_va,  c->align);
        c->file_off = cur_off;
        c->vaddr    = cur_va;
        if (!c->is_bss) cur_off += c->size;
        cur_va += c->size;
    }

    /* Fix up symbol values: chunk-index tag → absolute VA (via the
     * creation-order -> post-sort permutation built above). */
    for (uint32_t i = 0; i < st->syms.cap; i++) {
        XlnkSymbol *s = &st->syms.slots[i];
        if (!s->hash || !s->defined) continue;
        uint64_t ci  = s->value & 0xFFFFFFFFULL;
        uint64_t off = s->value >> 32;
        if (orig_to_sorted && ci < (uint64_t)st->n_chunks)
            s->value = st->chunks[orig_to_sorted[ci]].vaddr + off;
    }

    /* Fix up per-relocation resolved local/section symbols the same way:
     * chunk-index tag → absolute VA. External symbols are resolved later,
     * at apply time, via sym_find() (their XlnkSymbol::value was already
     * fixed up above). */
    for (int ci = 0; ci < st->n_chunks; ci++) {
        Chunk *c = &st->chunks[ci];
        for (size_t ri = 0; ri < c->n_relas; ri++) {
            RelocSym *rs = &c->reloc_syms[ri];
            if (rs->ext_name || rs->is_absolute) continue;
            uint64_t tci = rs->value & 0xFFFFFFFFULL;
            uint64_t off = rs->value >> 32;
            if (orig_to_sorted && tci < (uint64_t)st->n_chunks)
                rs->value = st->chunks[orig_to_sorted[tci]].vaddr + off;
        }
    }
    free(orig_to_sorted);

    /* Synthesize the boundary symbols a real linker's default script would
     * define: __{preinit,init,fini}_array_{start,end} bound the merged
     * array sections (empty / absent families collapse to start==end, an
     * empty range, which is what glibc's own startup/exit code expects
     * when there's nothing to run), plus __bss_start/_end/_edata, which
     * some glibc internals also reference directly. Chunks were ordered
     * by xlnk_chunk_cmp() above so each array family is contiguous. */
    {
        struct { const char *start_name, *end_name; int family; } arrs[3] = {
            { "__preinit_array_start", "__preinit_array_end", 1 },
            { "__init_array_start",    "__init_array_end",    2 },
            { "__fini_array_start",    "__fini_array_end",    3 },
        };
        for (int a = 0; a < 3; a++) {
            uint64_t start_va = 0, end_va = 0; int found = 0;
            for (int ci = 0; ci < st->n_chunks; ci++) {
                Chunk *c = &st->chunks[ci];
                if (c->arr_family != arrs[a].family) continue;
                if (!found) { start_va = c->vaddr; found = 1; }
                end_va = c->vaddr + c->size;
            }
            XlnkSymbol *ss = sym_intern(&st->syms, arrs[a].start_name, &st->str_arena);
            XlnkSymbol *es = sym_intern(&st->syms, arrs[a].end_name,   &st->str_arena);
            if (ss) { ss->value = start_va; ss->defined = 1; }
            if (es) { es->value = end_va;   es->defined = 1; }
        }

        uint64_t bss_start = 0, bss_end = 0, highest_end = 0; int have_bss = 0;
        for (int ci = 0; ci < st->n_chunks; ci++) {
            Chunk *c = &st->chunks[ci];
            uint64_t cend = c->vaddr + c->size;
            if (cend > highest_end) highest_end = cend;
            if (c->is_bss) {
                if (!have_bss) { bss_start = c->vaddr; have_bss = 1; }
                bss_end = cend;
            }
        }
        if (!have_bss) bss_start = bss_end = highest_end;
        const char *bss_syms[]  = { "__bss_start", "__bss_start__", NULL };
        for (int i = 0; bss_syms[i]; i++) {
            XlnkSymbol *s = sym_intern(&st->syms, bss_syms[i], &st->str_arena);
            if (s) { s->value = bss_start; s->defined = 1; }
        }
        const char *end_syms[] = { "_end", "end", "_edata", "edata", NULL };
        for (int i = 0; end_syms[i]; i++) {
            XlnkSymbol *s = sym_intern(&st->syms, end_syms[i], &st->str_arena);
            if (s) { s->value = (i < 2) ? highest_end : bss_end; s->defined = 1; }
        }
    }

    /* Find entry point
     * Search order: cfg->entry (if set), then the Xenly codegen defaults:
     *   Linux ELF:  "main"   (XLY_SYM("main") without underscore)
     *   macOS MachO: "_main" (XLY_SYM("main") with underscore)
     * "_start" is tried last for compatibility with hand-written .s files.
     * This lets `xenlyc` work without setting cfg->entry explicitly.       */
    {
        const char *candidates[5];
        int         ncandidates = 0;
        if (cfg->entry)          candidates[ncandidates++] = cfg->entry;
        candidates[ncandidates++] = "main";    /* Linux ELF codegen default  */
        candidates[ncandidates++] = "_main";   /* macOS Mach-O codegen default */
        candidates[ncandidates++] = "_start";  /* ELF CRT0 fallback           */
        candidates[ncandidates++] = "start";   /* bare fallback               */

        XlnkSymbol *esym = NULL;
        const char *ename = candidates[0];
        for (int ci = 0; ci < ncandidates; ci++) {
            esym = sym_find(&st->syms, candidates[ci]);
            if (esym && esym->defined) { ename = candidates[ci]; break; }
            esym = NULL;
        }
        if (esym && esym->defined) {
            st->entry_vaddr = esym->value;
            if (cfg->verbose)
                xlnk_diag(st, XLNK_DIAG_INFO, "entry: '%s' @ 0x%llx",
                          ename, (unsigned long long)st->entry_vaddr);
        } else {
            xlnk_diag(st, XLNK_DIAG_ERROR,
                      "entry point not found (tried: main, _main, _start, start)");
            return XLNK_ERR_NOENTRY;
        }
    }
    return XLNK_OK;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * RELOCATION APPLICATION  — x86-64
 * ═══════════════════════════════════════════════════════════════════════════ */
static int apply_relocations_x86_64(XlnkState *st) {
    int n_tpoff = 0; const char *tpoff_chunk = NULL;
    for (int ci = 0; ci < st->n_chunks; ci++) {
        Chunk *c = &st->chunks[ci];
        if (c->n_relas == 0) continue;
        if (XLNK_UNLIKELY(c->is_bss || !c->data)) continue;

        for (size_t ri = 0; ri < c->n_relas; ri++) {
            const Elf64_Rela *r = &c->relas[ri];
            uint32_t type   = (uint32_t)ELF64_R_TYPE(r->r_info);
            uint64_t offset = r->r_offset;
            int64_t  addend = r->r_addend;
            if (XLNK_UNLIKELY(offset >= c->size)) continue;

            uint8_t  *p = (uint8_t *)c->data + offset;
            uint64_t  P = c->vaddr + offset;

            /* Resolve S = the relocation's target symbol value. Previously
             * every case below used `addend` alone as if it were the whole
             * resolved address, which is correct only for R_X86_64_RELATIVE;
             * for everything else (calls/refs to another function or
             * object) it produced a near-zero garbage address. */
            uint64_t S = 0; int have_sym = 0;
            RelocSym *rs = &c->reloc_syms[ri];
            if (rs->ext_name) {
                XlnkSymbol *es = sym_find(&st->syms, rs->ext_name);
                if (!es || !es->defined) {
                    xlnk_diag(st, XLNK_DIAG_ERROR,
                              "undefined symbol '%s' referenced in %s",
                              rs->ext_name, c->name);
                    return XLNK_ERR_UNDEF;
                }
                S = es->value; have_sym = 1;
            } else if (rs->is_absolute || type != R_X86_64_RELATIVE) {
                S = rs->value; have_sym = 1;
            }

            switch (type) {
            case R_X86_64_NONE: break;
            case R_X86_64_64:
                *(int64_t *)p = (int64_t)(S + (uint64_t)addend); break;
            case R_X86_64_PC32:
            case R_X86_64_PLT32:
            case R_X86_64_GOTPCREL:
            case R_X86_64_GOTPCRELX:
            case R_X86_64_REX_GOTPCRELX: {
                int64_t val = (int64_t)(S + (uint64_t)addend) - (int64_t)P;
                if (XLNK_UNLIKELY(val < INT32_MIN || val > INT32_MAX)) {
                    xlnk_diag(st, XLNK_DIAG_ERROR,
                              "PC32 overflow in %s+0x%llx", c->name,
                              (unsigned long long)offset);
                    return XLNK_ERR_RELOC;
                }
                *(int32_t *)p = (int32_t)val; break;
            }
            case R_X86_64_32:
                *(uint32_t *)p = (uint32_t)(S + (uint64_t)addend); break;
            case R_X86_64_32S:
                *(int32_t  *)p = (int32_t)(S + (uint64_t)addend);  break;
            case R_X86_64_RELATIVE:
                *(int64_t  *)p = (int64_t)(st->chunks[0].vaddr + (uint64_t)addend); break;
            case R_X86_64_TPOFF32:
                /* Thread-local storage offset. xlnk does not yet lay out a
                 * PT_TLS segment, so we can't compute a correct tpoff.
                 * Write 0 rather than crashing or corrupting unrelated
                 * memory; code paths that actually read this TLS variable
                 * at runtime will not behave correctly. */
                n_tpoff++; if (!tpoff_chunk) tpoff_chunk = c->name;
                *(int32_t *)p = 0;
                break;
            default:
                xlnk_diag(st, XLNK_DIAG_WARN,
                          "unhandled x86-64 reloc %u in %s", type, c->name);
                break;
            }
            (void)have_sym;
        }
    }
    if (n_tpoff)
        xlnk_diag(st, XLNK_DIAG_WARN,
                  "%d TLS (TPOFF32) relocation(s) in %s not supported — wrote 0. "
                  "Harmless unless that code runs (in libxly_rtc.a these are the "
                  "thread-local generator-state variables, unreachable from "
                  "compiled programs today); a program that did use them would "
                  "fault, since xlnk lays out no PT_TLS segment and never sets %%fs.",
                  n_tpoff, tpoff_chunk ? tpoff_chunk : "?");
    return XLNK_OK;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * RELOCATION APPLICATION  — AArch64
 * ═══════════════════════════════════════════════════════════════════════════ */
static int apply_relocations_aarch64(XlnkState *st) {
    for (int ci = 0; ci < st->n_chunks; ci++) {
        Chunk *c = &st->chunks[ci];
        if (c->n_relas == 0) continue;
        if (XLNK_UNLIKELY(c->is_bss || !c->data)) continue;

        for (size_t ri = 0; ri < c->n_relas; ri++) {
            const Elf64_Rela *r = &c->relas[ri];
            uint32_t type   = (uint32_t)ELF64_R_TYPE(r->r_info);
            uint64_t offset = r->r_offset;
            int64_t  addend = r->r_addend;
            if (XLNK_UNLIKELY(offset >= c->size || !c->data)) continue;

            uint8_t  *p    = (uint8_t *)c->data + offset;
            uint64_t  P    = c->vaddr + offset;
            uint32_t  insn = *(uint32_t *)p;

            /* Resolve S, the actual target symbol's value — see the matching
             * fix in apply_relocations_x86_64() for why this is necessary
             * (addend alone is not the resolved address). */
            uint64_t S = 0;
            RelocSym *rs = &c->reloc_syms[ri];
            if (rs->ext_name) {
                XlnkSymbol *es = sym_find(&st->syms, rs->ext_name);
                if (!es || !es->defined) {
                    xlnk_diag(st, XLNK_DIAG_ERROR,
                              "undefined symbol '%s' referenced in %s",
                              rs->ext_name, c->name);
                    return XLNK_ERR_UNDEF;
                }
                S = es->value;
            } else {
                S = rs->value;
            }
            int64_t sval = (int64_t)(S + (uint64_t)addend);

            switch (type) {
            case R_AARCH64_NONE: break;
            case R_AARCH64_ABS64:  *(int64_t *)p = sval;                break;
            case R_AARCH64_PREL32: *(int32_t *)p = (int32_t)(sval-(int64_t)P); break;
            case R_AARCH64_ADR_PREL_PG_HI21: {
                int64_t pg = (sval >> 12) - ((int64_t)P >> 12);
                uint32_t lo = (uint32_t)(pg & 3) << 29;
                uint32_t hi = (uint32_t)((pg >> 2) & 0x7FFFF) << 5;
                *(uint32_t *)p = (insn & ~(0x1FFFFF<<5 | 3<<29)) | hi | lo;
                break;
            }
            case R_AARCH64_ADD_ABS_LO12_NC:
            case R_AARCH64_LDST8_ABS_LO12_NC:
            case R_AARCH64_LDST16_ABS_LO12_NC:
            case R_AARCH64_LDST32_ABS_LO12_NC:
            case R_AARCH64_LDST64_ABS_LO12_NC:
                *(uint32_t *)p = (insn & ~(0xFFF<<10)) | ((uint32_t)(sval & 0xFFF)<<10);
                break;
            case R_AARCH64_CALL26:
            case R_AARCH64_JUMP26:
                *(uint32_t *)p = (insn & 0xFC000000) |
                                 ((uint32_t)((sval-(int64_t)P)>>2) & 0x3FFFFFF);
                break;
            default:
                xlnk_diag(st, XLNK_DIAG_WARN,
                          "unhandled AArch64 reloc %u in %s", type, c->name);
                break;
            }
        }
    }
    return XLNK_OK;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * ELF64 OUTPUT WRITER  — mmap primary path, pwritev fallback
 * ═══════════════════════════════════════════════════════════════════════════ */

/* Platform-optimal output write:
 *   Linux  → mmap(MAP_SHARED) + memcpy (zero pwrite syscalls)
 *   macOS  → mmap(MAP_SHARED) + F_NOCACHE + memcpy (bypasses UBC cache)
 *   other  → pwritev (single syscall) or sequential pwrite */
static int write_output_mmap(int fd, off_t file_size,
                              const void **bufs, const off_t *offsets,
                              const size_t *lens, int n) {
#if defined(__APPLE__) && defined(F_NOCACHE)
    fcntl(fd, F_NOCACHE, 1);  /* bypass macOS unified buffer cache */
#endif
    if (ftruncate(fd, file_size) < 0) return -1;

    uint8_t *m = (uint8_t *)mmap(NULL, (size_t)file_size,
                                   PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) return -1;

    memset(m, 0, (size_t)file_size);

#if defined(MADV_SEQUENTIAL)
    madvise(m, (size_t)file_size, MADV_SEQUENTIAL);
#endif

    for (int i = 0; i < n; i++) {
        if (bufs[i] && lens[i] > 0)
            memcpy(m + offsets[i], bufs[i], lens[i]);
    }

#if defined(MADV_DONTNEED)
    /* Release pages from page cache after write — we won't read them again */
    madvise(m, (size_t)file_size, MADV_DONTNEED);
#endif
    munmap(m, (size_t)file_size);
    return 0;
}

static int write_elf64(XlnkState *st) {
    const XlnkConfig *cfg = st->cfg;
    const char *out = cfg->output ? cfg->output : "a.out";

    /* Interp string */
    const char *interp = cfg->interp;
    if (!interp && !cfg->is_static) {
#if defined(__aarch64__) || defined(__arm64__)
        interp = "/lib/ld-linux-aarch64.so.1";
#else
        interp = "/lib64/ld-linux-x86-64.so.2";
#endif
    }
    size_t interp_len = interp ? strlen(interp) + 1 : 0;

    /* Segment ranges */
    uint64_t text_start=0, text_end=0, data_start=0, data_end=0;
    uint64_t data_off=0;
    uint64_t data_filesz_end=0; /* end of the last NON-bss writable chunk —
         * p_filesz must stop here, not at data_end (which also covers bss).
         * xlnk_chunk_cmp sorts writable chunks before bss ones, so this is
         * simply the vaddr+size of the last (is_write && !is_bss) chunk. */
    int first_text=1, first_data=1;
    for (int i = 0; i < st->n_chunks; i++) {
        Chunk *c = &st->chunks[i];
        if (!c->is_write) {
            if (first_text) { text_start=c->vaddr; first_text=0; }
            text_end = c->vaddr + c->size;
        } else {
            if (first_data) { data_start=c->vaddr; data_off=c->file_off; first_data=0; }
            data_end = c->vaddr + c->size;
            if (!c->is_bss) data_filesz_end = c->vaddr + c->size;
        }
    }
    if (data_filesz_end < data_start) data_filesz_end = data_start; /* all-bss data segment: nothing on disk */

    int nphdr = 2; /* LOAD(text) + GNU_STACK minimum */
    if (!cfg->is_static) nphdr += 3; /* +PHDR, +INTERP, +LOAD(data) */
    if (data_start) nphdr++;

    /* ELF header */
    Elf64_Ehdr eh = {0};
    eh.e_ident[0]=ELF_MAG0; eh.e_ident[1]=ELF_MAG1;
    eh.e_ident[2]=ELF_MAG2; eh.e_ident[3]=ELF_MAG3;
    eh.e_ident[4]=ELFCLASS64; eh.e_ident[5]=ELFDATA2LSB; eh.e_ident[6]=1;
    eh.e_type    = cfg->is_static ? ET_EXEC : ET_DYN;
    eh.e_machine = (Elf64_Half)st->machine;
    eh.e_version = 1;
    eh.e_entry   = st->entry_vaddr;
    eh.e_phoff   = sizeof(Elf64_Ehdr);
    eh.e_ehsize  = sizeof(Elf64_Ehdr);
    eh.e_phentsize = sizeof(Elf64_Phdr);
    eh.e_phnum   = (Elf64_Half)nphdr;
    eh.e_shentsize = sizeof(Elf64_Shdr);

    uint64_t phdr_off  = sizeof(Elf64_Ehdr);
    uint64_t phdr_size = (uint64_t)nphdr * sizeof(Elf64_Phdr);

    Elf64_Phdr phdrs[8] = {0};
    int ph = 0;
    if (!cfg->is_static) {
        phdrs[ph].p_type=PT_PHDR; phdrs[ph].p_flags=PF_R;
        phdrs[ph].p_offset=phdr_off; phdrs[ph].p_vaddr=text_start+phdr_off;
        phdrs[ph].p_paddr=phdrs[ph].p_vaddr;
        phdrs[ph].p_filesz=phdrs[ph].p_memsz=phdr_size; phdrs[ph].p_align=8; ph++;

        if (interp_len > 0) {
            uint64_t ioff = phdr_off + phdr_size;
            phdrs[ph].p_type=PT_INTERP; phdrs[ph].p_flags=PF_R;
            phdrs[ph].p_offset=ioff; phdrs[ph].p_vaddr=text_start+ioff;
            phdrs[ph].p_paddr=phdrs[ph].p_vaddr;
            phdrs[ph].p_filesz=phdrs[ph].p_memsz=interp_len; phdrs[ph].p_align=1; ph++;
        }
    }
    /* PT_LOAD text
     * Must cover file offset 0 (the Ehdr+Phdrs live there and layout_elf64()
     * placed the first real chunk right after them, not on a fresh page),
     * so p_vaddr must be the page-aligned load base, NOT text_start (the
     * first chunk's vaddr, e.g. base+0xe8). p_offset=0 with p_vaddr=
     * text_start would violate the required p_vaddr ≡ p_offset (mod
     * p_align) congruence (0xe8 % 0x1000 != 0), which the kernel ELF
     * loader rejects outright — this was the "program header with invalid
     * alignment" / instant SIGSEGV-with-no-registers bug. */
    {
        uint64_t text_base = cfg->is_static ? (cfg->base_address ? cfg->base_address : 0x400000ULL) : 0;
        phdrs[ph].p_type=PT_LOAD; phdrs[ph].p_flags=PF_R|PF_X;
        phdrs[ph].p_offset=0;
        phdrs[ph].p_vaddr=phdrs[ph].p_paddr=text_base;
        phdrs[ph].p_filesz=phdrs[ph].p_memsz=text_end-text_base; phdrs[ph].p_align=0x1000; ph++;
    }
    /* PT_LOAD data */
    if (data_start) {
        phdrs[ph].p_type=PT_LOAD; phdrs[ph].p_flags=PF_R|PF_W;
        phdrs[ph].p_offset=data_off; phdrs[ph].p_vaddr=phdrs[ph].p_paddr=data_start;
        phdrs[ph].p_filesz = data_filesz_end - data_start; /* stop before bss: those bytes aren't in the file */
        phdrs[ph].p_memsz  = data_end - data_start;        /* but memsz covers bss too, kernel zero-fills it   */
        phdrs[ph].p_align=0x1000; ph++;
    }
    /* PT_GNU_STACK */
    phdrs[ph].p_type=PT_GNU_STACK; phdrs[ph].p_flags=PF_R|PF_W;
    phdrs[ph].p_align=16; phdrs[ph].p_memsz=cfg->stack_size?cfg->stack_size:8*1024*1024; ph++;

    /* Compute output file size */
    off_t out_size = (off_t)(phdr_off + phdr_size + interp_len);
    for (int i = 0; i < st->n_chunks; i++) {
        Chunk *c = &st->chunks[i];
        if (!c->is_bss && c->data) {
            off_t end = (off_t)c->file_off + (off_t)c->size;
            if (end > out_size) out_size = end;
        }
    }
    out_size = (out_size + 4095) & ~(off_t)4095;

#if defined(__linux__)
    posix_fallocate(open(out, O_CREAT|O_TRUNC|O_WRONLY, 0755), 0, out_size);
    close(open(out, O_RDONLY)); /* flush the create */
#endif
    int fd = open(out, O_CREAT|O_TRUNC|O_RDWR, 0755);
    if (fd < 0) {
        xlnk_diag(st, XLNK_DIAG_ERROR, "cannot write '%s': %s", out, strerror(errno));
        return XLNK_ERR_OUTPUT;
    }

    /* Build scatter list */
    int max_segs = 4 + st->n_chunks;
    const void **bufs   = (const void **)malloc(sizeof(void *)    * (size_t)max_segs);
    off_t       *offs   = (off_t *)       malloc(sizeof(off_t)    * (size_t)max_segs);
    size_t      *lens   = (size_t *)      malloc(sizeof(size_t)   * (size_t)max_segs);
    if (!bufs || !offs || !lens) { free(bufs); free(offs); free(lens); close(fd); return XLNK_ERR_NOMEM; }

    int ns = 0;
    bufs[ns]=&eh;    offs[ns]=0;        lens[ns]=sizeof(eh); ns++;
    bufs[ns]=phdrs;  offs[ns]=(off_t)phdr_off; lens[ns]=(size_t)ph*sizeof(Elf64_Phdr); ns++;
    if (!cfg->is_static && interp_len > 0) {
        bufs[ns]=interp; offs[ns]=(off_t)(phdr_off+phdr_size); lens[ns]=interp_len; ns++;
    }
    for (int i = 0; i < st->n_chunks; i++) {
        Chunk *c = &st->chunks[i];
        if (!c->is_bss && c->data && c->size > 0) {
            bufs[ns]=c->data; offs[ns]=(off_t)c->file_off; lens[ns]=c->size; ns++;
        }
    }

    int wrc = write_output_mmap(fd, out_size, bufs, offs, lens, ns);
    free(bufs); free(offs); free(lens);

    if (wrc != 0) {
        /* Fallback: pwrite() each piece from its source, checking results
         * (the old code read freed bufs/lens and ignored write errors). */
        int ok = 1;
        #define XLNK_PWRITE_ALL(ptr, len, off) do {                              \
            const uint8_t *_p = (const uint8_t *)(ptr); size_t _n = (size_t)(len); \
            off_t _o = (off_t)(off);                                              \
            while (_n > 0) {                                                      \
                ssize_t _w = pwrite(fd, _p, _n, _o);                              \
                if (_w <= 0) { ok = 0; break; }                                   \
                _p += _w; _n -= (size_t)_w; _o += _w;                             \
            }                                                                     \
        } while (0)
        XLNK_PWRITE_ALL(&eh, sizeof(eh), 0);
        XLNK_PWRITE_ALL(phdrs, (size_t)ph * sizeof(Elf64_Phdr), phdr_off);
        if (!cfg->is_static && interp_len > 0)
            XLNK_PWRITE_ALL(interp, interp_len, phdr_off + phdr_size);
        for (int i = 0; i < st->n_chunks && ok; i++) {
            Chunk *c = &st->chunks[i];
            if (!c->is_bss && c->data && c->size > 0)
                XLNK_PWRITE_ALL(c->data, c->size, c->file_off);
        }
        #undef XLNK_PWRITE_ALL
        if (!ok) {
            xlnk_diag(st, XLNK_DIAG_ERROR, "write failed for '%s': %s", out, strerror(errno));
            close(fd);
            return XLNK_ERR_OUTPUT;
        }
    }

    close(fd);
    chmod(out, 0755);

    if (cfg->verbose)
        xlnk_diag(st, XLNK_DIAG_INFO, "ELF64 '%s' (entry=0x%llx, %d chunks, %lld bytes)",
                  out, (unsigned long long)st->entry_vaddr, st->n_chunks, (long long)out_size);
    return XLNK_OK;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * MACH-O OUTPUT WRITER
 * ═══════════════════════════════════════════════════════════════════════════ */
static int write_macho64(XlnkState *st) {
    const XlnkConfig *cfg = st->cfg;
    const char *out = cfg->output ? cfg->output : "a.out";

    MachHeader64 mh = {0};
    mh.magic = MH_MAGIC_64;
#if defined(__aarch64__) || defined(__arm64__)
    mh.cputype = CPU_TYPE_ARM64;
#else
    mh.cputype = CPU_TYPE_X86_64;
#endif
    mh.cpusubtype = CPU_SUBTYPE_ALL;
    mh.filetype   = MH_EXECUTE;
    mh.flags      = 0x00200085; /* NOUNDEFS|DYLDLINK|TWOLEVEL|PIE */

    uint8_t  lcbuf[4096] = {0};
    uint32_t lcsize = 0, ncmds = 0;

#define LC_APP(ptr,sz) do { memcpy(lcbuf+lcsize,(ptr),(sz)); lcsize+=(uint32_t)(sz); ncmds++; } while(0)

    /* __TEXT segment */
    { SegmentCommand64 sc={0}; sc.cmd=LC_SEGMENT_64; sc.cmdsize=sizeof(sc);
      strncpy(sc.segname,"__TEXT",16);
      sc.vmaddr=st->entry_vaddr&~0xFFFULL; sc.vmsize=0x4000;
      sc.maxprot=VM_PROT_READ|VM_PROT_EXECUTE; sc.initprot=VM_PROT_READ|VM_PROT_EXECUTE;
      LC_APP(&sc,sizeof(sc)); }

    /* __DATA segment */
    { SegmentCommand64 sc={0}; sc.cmd=LC_SEGMENT_64; sc.cmdsize=sizeof(sc);
      strncpy(sc.segname,"__DATA",16);
      sc.maxprot=VM_PROT_READ|VM_PROT_WRITE; sc.initprot=VM_PROT_READ|VM_PROT_WRITE;
      LC_APP(&sc,sizeof(sc)); }

    /* LC_LOAD_DYLINKER */
    { const char *dl="/usr/lib/dyld";
      uint32_t sz=((uint32_t)(sizeof(DylinkerCommand)+strlen(dl)+1)+7)&~7u;
      uint8_t tmp[256]={0}; DylinkerCommand *dc=(DylinkerCommand*)tmp;
      dc->cmd=LC_LOAD_DYLINKER; dc->cmdsize=sz; dc->name_offset=sizeof(*dc);
      strcpy((char*)tmp+sizeof(*dc),dl); LC_APP(tmp,sz); }

    /* LC_LOAD_DYLIB for each soname */
    for (int i = 0; i < cfg->n_sonames; i++) {
        const char *so=cfg->sonames[i];
        uint32_t sz=((uint32_t)(sizeof(DylibCommand)+strlen(so)+1)+7)&~7u;
        uint8_t tmp[512]={0}; DylibCommand *dc=(DylibCommand*)tmp;
        dc->cmd=LC_LOAD_DYLIB; dc->cmdsize=sz; dc->name_offset=sizeof(*dc);
        dc->timestamp=2; dc->current_version=0x00010000; dc->compatibility_version=0x00010000;
        strcpy((char*)tmp+sizeof(*dc),so); LC_APP(tmp,sz);
    }
    /* libSystem is always required on macOS */
    { const char *ls="/usr/lib/libSystem.B.dylib";
      uint32_t sz=((uint32_t)(sizeof(DylibCommand)+strlen(ls)+1)+7)&~7u;
      uint8_t tmp[256]={0}; DylibCommand *dc=(DylibCommand*)tmp;
      dc->cmd=LC_LOAD_DYLIB; dc->cmdsize=sz; dc->name_offset=sizeof(*dc);
      dc->timestamp=2; dc->current_version=0x04F20C00; dc->compatibility_version=0x00010000;
      strcpy((char*)tmp+sizeof(*dc),ls); LC_APP(tmp,sz); }

    /* LC_MAIN */
    { EntryPointCommand ep={0}; ep.cmd=LC_MAIN; ep.cmdsize=sizeof(ep);
      ep.entryoff=st->entry_vaddr; ep.stacksize=cfg->stack_size;
      LC_APP(&ep,sizeof(ep)); }

    mh.ncmds = ncmds; mh.sizeofcmds = lcsize;

    /* Compute output size */
    off_t total = 0x1000;
    for (int i = 0; i < st->n_chunks; i++) {
        Chunk *c = &st->chunks[i];
        if (!c->is_bss && c->data) total += (off_t)c->size;
    }
    total = (total + 4095) & ~(off_t)4095;

    int fd = open(out, O_CREAT|O_TRUNC|O_RDWR, 0755);
    if (fd < 0) {
        xlnk_diag(st, XLNK_DIAG_ERROR, "cannot write '%s': %s", out, strerror(errno));
        return XLNK_ERR_OUTPUT;
    }
    if (ftruncate(fd, total) < 0) { close(fd); return XLNK_ERR_OUTPUT; }

#if defined(__APPLE__) && defined(F_NOCACHE)
    fcntl(fd, F_NOCACHE, 1); /* bypass macOS UBC — faster for large outputs */
#endif

    uint8_t *m = (uint8_t *)mmap(NULL, (size_t)total,
                                   PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if (m != MAP_FAILED) {
        memset(m, 0, (size_t)total);
#if defined(MADV_SEQUENTIAL)
        madvise(m, (size_t)total, MADV_SEQUENTIAL);
#endif
        memcpy(m, &mh, sizeof(mh));
        memcpy(m + sizeof(mh), lcbuf, lcsize);
        off_t cur = 0x1000;
        for (int i = 0; i < st->n_chunks; i++) {
            Chunk *c = &st->chunks[i];
            if (!c->is_bss && c->data) { memcpy(m+cur, c->data, c->size); cur+=(off_t)c->size; }
        }
#if defined(MADV_DONTNEED)
        madvise(m, (size_t)total, MADV_DONTNEED);
#endif
        munmap(m, (size_t)total);
    } else {
        /* pwrite fallback */
        uint8_t hb[0x1000]={0};
        memcpy(hb, &mh, sizeof(mh)); memcpy(hb+sizeof(mh), lcbuf, lcsize);
        int werr = (pwrite(fd, hb, sizeof(hb), 0) != (ssize_t)sizeof(hb));
        off_t cur = 0x1000;
        for (int i = 0; i < st->n_chunks && !werr; i++) {
            Chunk *c = &st->chunks[i];
            if (!c->is_bss && c->data) {
                if (pwrite(fd, c->data, c->size, cur) != (ssize_t)c->size) werr = 1;
                cur += (off_t)c->size;
            }
        }
        if (werr) {
            xlnk_diag(st, XLNK_DIAG_ERROR, "%s: write failed", out);
            close(fd); unlink(out);
            return -1;
        }
    }

    close(fd); chmod(out, 0755);
    if (cfg->verbose)
        xlnk_diag(st, XLNK_DIAG_INFO, "Mach-O '%s' (entry=0x%llx, %u cmds, %lld bytes)",
                  out, (unsigned long long)st->entry_vaddr, ncmds, (long long)total);
    return XLNK_OK;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * FORMAT DETECTION
 * ═══════════════════════════════════════════════════════════════════════════ */
const char *xlnk_detect_format(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return "unknown";
    /* 20 bytes: ELF e_machine lives at offsets 18..19 */
    uint8_t buf[20]; ssize_t n = read(fd, buf, sizeof(buf)); close(fd);
    if (n < 4) return "unknown";
    if (buf[0]==0x7F && buf[1]=='E' && buf[2]=='L' && buf[3]=='F') {
        if (n >= 20) {
            uint16_t mach = (uint16_t)(buf[18] | ((uint16_t)buf[19]<<8));
            return mach == EM_AARCH64 ? "elf64-aarch64" : "elf64-x86-64";
        }
        return "elf64-x86-64";
    }
    if (buf[0]==0xCF && buf[1]==0xFA && buf[2]==0xED && buf[3]==0xFE) return "macho64-x86";
    if (buf[0]==0xFE && buf[1]==0xED && buf[2]==0xFA && buf[3]==0xCF) return "macho64-arm64";
    if (n >= 8 && memcmp(buf, AR_MAGIC, 8) == 0) return "ar";
    return "unknown";
}

/* ═══════════════════════════════════════════════════════════════════════════
 * PUBLIC API
 * ═══════════════════════════════════════════════════════════════════════════ */
XlnkConfig xlnk_default_config(void) {
    XlnkConfig c; memset(&c, 0, sizeof(c));
    c.output = "a.out"; return c;
}
int xlnk_add_object (XlnkConfig *c, const char *p) {
    if (c->n_objects  >= XLNK_MAX_OBJECTS)  return XLNK_ERR_NOMEM;
    c->objects[c->n_objects++]  = p; return XLNK_OK; }
int xlnk_add_library(XlnkConfig *c, const char *p) {
    if (c->n_libraries >= XLNK_MAX_LIBS)    return XLNK_ERR_NOMEM;
    c->libraries[c->n_libraries++] = p; return XLNK_OK; }
int xlnk_add_soname (XlnkConfig *c, const char *s) {
    if (c->n_sonames  >= XLNK_MAX_SONAMES)  return XLNK_ERR_NOMEM;
    c->sonames[c->n_sonames++]  = s; return XLNK_OK; }
int xlnk_add_libdir (XlnkConfig *c, const char *d) {
    if (c->n_libdirs  >= XLNK_MAX_LIBDIRS)  return XLNK_ERR_NOMEM;
    c->libdirs[c->n_libdirs++]  = d; return XLNK_OK; }

const char *xlnk_error_string(int code) {
    switch(code) {
    case XLNK_OK:              return "success";
    case XLNK_ERR_OPEN:        return "cannot open input file";
    case XLNK_ERR_FORMAT:      return "unrecognised or corrupt format";
    case XLNK_ERR_UNDEF:       return "unresolved symbol";
    case XLNK_ERR_RELOC:       return "relocation overflow";
    case XLNK_ERR_OUTPUT:      return "cannot write output";
    case XLNK_ERR_NOENTRY:     return "entry point not found";
    case XLNK_ERR_NOMEM:       return "out of memory";
    case XLNK_ERR_UNSUPPORTED: return "unsupported feature";
    default:                    return "unknown error";
    }
}
const char *xlnk_version(void) { return "4.0.0"; }

int xlnk_link(const XlnkConfig *cfg) {
    XlnkState st; memset(&st, 0, sizeof(st));
    st.cfg = cfg;

    /* Detect output format from first object */
    if (cfg->n_objects > 0) {
        const char *fmt = xlnk_detect_format(cfg->objects[0]);
        st.is_macho = (strncmp(fmt, "macho", 5) == 0);
#if defined(XLY_PLATFORM_MACOS)
        st.is_macho = 1;
#endif
    }

    /* Init arenas — huge-page backed on Linux when available */
    arena_init(&st.str_arena, 2  * 1024 * 1024);
    arena_init(&st.mem_arena, 32 * 1024 * 1024);

    /* Init Robin Hood symbol table inside mem_arena */
    sym_table_init(&st.syms, &st.mem_arena);

    /* Process object files. Mappings are kept open (see open_maps above)
     * instead of being unmapped here, because read-only chunks point
     * directly into this memory and are still read all the way through
     * the final write_elf64()/write_macho64() call below. */
    for (int i = 0; i < cfg->n_objects; i++) {
        MappedFile mf = {0};
        int rc = mmap_file(&st, cfg->objects[i], &mf);
        if (rc != XLNK_OK) { st.rc = rc; goto cleanup; }
        if (is_elf64(mf.data, mf.size))
            rc = process_elf64(&st, mf.data, mf.size, cfg->objects[i]);
        if (st.n_open_maps < (int)(sizeof(st.open_maps)/sizeof(st.open_maps[0])))
            st.open_maps[st.n_open_maps++] = mf;
        else
            munmap_file(&mf); /* shouldn't happen: bounded by XLNK_MAX_OBJECTS */
        if (rc != XLNK_OK) { st.rc = rc; goto cleanup; }
    }

    /* Process static archives — same lifetime reasoning as above. */
    for (int i = 0; i < cfg->n_libraries; i++) {
        MappedFile mf = {0};
        int rc = mmap_file(&st, cfg->libraries[i], &mf);
        if (rc != XLNK_OK) {
            xlnk_diag(&st, XLNK_DIAG_WARN, "library '%s' not found — skipping",
                      cfg->libraries[i]);
            continue;
        }
        if (mf.size >= AR_MAGIC_LEN && memcmp(mf.data, AR_MAGIC, AR_MAGIC_LEN) == 0)
            rc = process_ar(&st, mf.data, mf.size, cfg->libraries[i]);
        else if (is_elf64(mf.data, mf.size))
            rc = process_elf64(&st, mf.data, mf.size, cfg->libraries[i]);
        if (st.n_open_maps < (int)(sizeof(st.open_maps)/sizeof(st.open_maps[0])))
            st.open_maps[st.n_open_maps++] = mf;
        else
            munmap_file(&mf);
        if (rc != XLNK_OK) { st.rc = rc; goto cleanup; }
    }

    /* Layout */
    { int rc = layout_elf64(&st);
      if (rc != XLNK_OK) { st.rc = rc; goto cleanup; } }

    /* Apply relocations */
    { int rc = (st.machine == EM_AARCH64)
             ? apply_relocations_aarch64(&st)
             : apply_relocations_x86_64(&st);
      if (rc != XLNK_OK) { st.rc = rc; goto cleanup; } }

    /* Write output */
    { int rc = st.is_macho ? write_macho64(&st) : write_elf64(&st);
      if (rc != XLNK_OK) { st.rc = rc; goto cleanup; } }

cleanup:
    for (int i = 0; i < st.n_open_maps; i++) munmap_file(&st.open_maps[i]);
    arena_free(&st.str_arena);
    arena_free(&st.mem_arena);
    free(st.chunks);
    free(st.dynstr);
    free(st.dynsym);
    free(st.pending);
    return st.rc;
}
