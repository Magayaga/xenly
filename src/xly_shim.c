/*
 * XENLY - high-level and general-purpose programming language
 * created, designed, and developed by Cyril John Magayaga (cjmagayaga957@gmail.com, cyrilmagayaga@proton.me).
 */
/*
 * xly_shim.c — minimal freestanding runtime for the self-hosted compiler
 *              path ("xenlyc cc --static")
 *
 * Why this file exists: `xenlyc cc` links via the built-in `xlnk` linker
 * instead of gcc, and xlnk cannot (yet) link against real static glibc —
 * doing so needs a synthesized .rela.iplt (IFUNC resolution table), full
 * TLS segment support, and more. Rather than reimplementing all of glibc's
 * static-startup machinery inside xlnk, this file provides the ~40 libc
 * symbols libxly_rtc.a actually calls (nm libxly_rtc.a | grep ' U '),
 * implemented directly on top of Linux x86-64 syscalls. Nothing here
 * touches TLS, IFUNCs, or .init_array/.fini_array, so none of the wall xlnk
 * kept hitting against real glibc applies to it.
 *
 * Deliberately NOT included: <stdio.h>/<stdlib.h>/<string.h>/<math.h>/etc.
 * Those are glibc headers; including them risks accidentally depending on
 * glibc internals this file exists to avoid. Everything below is written
 * from raw syscalls up.
 *
 * Scope/known limitations (documented rather than silently wrong):
 *   - Linux x86-64 only (matches xenlyc's current native-only target).
 *   - malloc/free: simple first-fit free list over mmap'd arenas — not
 *     tuned, but correct for ordinary program lifetimes.
 *   - ctype tables are ASCII/"C"-locale only (no locale support — but
 *     note a statically-linked glibc binary that never calls setlocale()
 *     behaves identically: this matches, not merely approximates, glibc's
 *     own default).
 *   - strtod / the snprintf subset below are *not* a complete <stdio.h>: just
 *     the %s/%c/%d/%u/%ld/%lld/%g/%x/%% conversions libxly_rtc.a actually
 *     uses (see format-string audit in the self-hosting write-up). %g uses
 *     a straightforward digit-extraction dtoa, not a shortest-round-trip
 *     algorithm — output matches glibc for ordinary values but is not
 *     guaranteed bit-identical in the last digit for all inputs.
 *   - Math functions (sin/cos/exp/log/...) are standard range-reduction +
 *     series implementations, accurate to ~1e-12 for typical inputs —
 *     good enough for a scripting-language runtime, not a bit-exact libm.
 */

/* This shim is built from Linux x86-64 syscalls. On any other host (macOS,
 * arm64, ...) `xenlyc cc` uses the system toolchain and never links it, so
 * compile to an empty translation unit instead of failing the build. */
#if defined(__linux__) && defined(__x86_64__)

typedef unsigned long      size_t_;
typedef long                ssize_t_;
typedef unsigned long long  u64;
typedef long long           i64;

/* ═══════════════════════════════════════════════════════════════════════
 * RAW SYSCALLS  (x86-64 Linux)
 * ═══════════════════════════════════════════════════════════════════════ */
#define SYS_read        0
#define SYS_write       1
#define SYS_mmap        9
#define SYS_munmap      11
#define SYS_exit        60
#define SYS_exit_group  231
#define SYS_clock_gettime 228

static inline long xly_syscall6(long nr, long a1, long a2, long a3,
                                 long a4, long a5, long a6) {
    long ret;
    register long r10 __asm__("r10") = a4;
    register long r8  __asm__("r8")  = a5;
    register long r9  __asm__("r9")  = a6;
    __asm__ volatile (
        "syscall"
        : "=a"(ret)
        : "a"(nr), "D"(a1), "S"(a2), "d"(a3), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory"
    );
    return ret;
}
#define SYSCALL0(nr) xly_syscall6(nr,0,0,0,0,0,0)
#define SYSCALL1(nr,a) xly_syscall6(nr,(long)(a),0,0,0,0,0)
#define SYSCALL2(nr,a,b) xly_syscall6(nr,(long)(a),(long)(b),0,0,0,0)
#define SYSCALL3(nr,a,b,c) xly_syscall6(nr,(long)(a),(long)(b),(long)(c),0,0,0)
#define SYSCALL6(nr,a,b,c,d,e,f) xly_syscall6(nr,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))

/* The one externally-visible raw-syscall entry point xly_rt.c calls
 * directly (extern long syscall(long nr, ...);). Must stay variadic with
 * this exact signature. */
long syscall(long nr, ...);

/* errno — a plain (non-TLS) global. Fine for a single-threaded process;
 * xenly's own runtime doesn't spawn posix threads through this shim. */
static int xly_errno_storage = 0;
int *__errno_location(void) { return &xly_errno_storage; }
#define ERRNO (*__errno_location())

static long sysret(long r) {
    if (r < 0 && r > -4096) { ERRNO = (int)(-r); return -1; }
    return r;
}

/* Plain read(2)/write(2) — xly_rt.c calls these directly (e.g. its
 * xly_eprintln helper writes to fd 2), not only through xly_syscall(). */
ssize_t_ write(int fd, const void *buf, size_t_ n) {
    return (ssize_t_)sysret(SYSCALL3(SYS_write, fd, buf, n));
}
ssize_t_ read(int fd, void *buf, size_t_ n) {
    return (ssize_t_)sysret(SYSCALL3(SYS_read, fd, buf, n));
}

/* ═══════════════════════════════════════════════════════════════════════
 * MEMORY: malloc / calloc / realloc / free  (mmap-backed first-fit)
 * ═══════════════════════════════════════════════════════════════════════ */
typedef struct block {
    size_t_ size;        /* payload size, not including this header */
    struct block *next;  /* free-list link (only meaningful when free) */
    int free;
    int _pad;
} block_t;

/* Per-mmap growth size. Xenly has no GC/refcounting for boxed values —
 * codegen.c never emits a free() call for a reassigned variable, so any
 * allocation-heavy loop leaks proportionally to its iteration count (this
 * is a language-design fact, not an allocator bug: the same leak happens,
 * at the same rate, under the gcc-built binary's real glibc malloc).
 * What differs is how many raw mmap(2) calls that leak costs: at 1 MiB
 * per chunk, millions of tiny leaked allocations meant thousands of mmap
 * syscalls, and in a sandboxed/virtualized environment where each syscall
 * carries real fixed overhead (trap/emulation cost, not the work itself),
 * that was most of the gap to the glibc-malloc build's wall-clock time —
 * glibc amortizes via sbrk-based arena growth in much bigger steps. 16 MiB
 * cuts the mmap call count (and thus that fixed per-call overhead) by
 * ~16x for the same leaked volume, at the cost of a bit more reserved
 * (not necessarily committed/touched) address space per growth step. */
#define ARENA_CHUNK (16u << 20) /* 16 MiB per mmap growth */
static block_t *xly_free_list = 0;

static void *xly_mmap_region(size_t_ len) {
    long r = SYSCALL6(SYS_mmap, 0, len, 0x3 /*PROT_READ|WRITE*/,
                       0x22 /*MAP_PRIVATE|MAP_ANONYMOUS*/, -1, 0);
    if (r < 0 && r > -4096) return (void *)0;
    return (void *)r;
}

static size_t_ align_up(size_t_ n, size_t_ a) { return (n + a - 1) & ~(a - 1); }

void *malloc(size_t_ n) {
    if (n == 0) n = 1;
    size_t_ need = align_up(n, 16);

    /* first-fit scan — xly_free_list holds ONLY blocks that are currently
     * free (see free(), below). It used to also carry every block ever
     * allocated (pushed here, in-use, and never removed), so this scan
     * was O(total allocations ever made) on every single malloc() call —
     * for an allocation-heavy workload like deep recursion (e.g. a
     * fib(25) benchmark doing ~250k allocations for boxed numbers) that's
     * O(n^2) overall, which in practice never finishes. Only truly-free
     * blocks go on the list now, so the scan cost tracks the free count,
     * not the all-time allocation count.
     *
     * A found block larger than needed is split: the tail becomes its own
     * free block instead of being handed out (and thus wasted) whole.
     * Without this, a freshly-mmap'd ARENA_CHUNK (>=1MiB, see below) would
     * satisfy exactly one small allocation and then never be reusable for
     * anything smaller than the first request that carved it — for many
     * same-size allocations that's fine, but for varying sizes it meant a
     * fresh 1MiB mmap per unique size, which for an allocation-heavy
     * workload exhausts address space / gets OOM-killed well before it's
     * actually out of free memory. */
    block_t *prev = 0, *b = xly_free_list;
    while (b) {
        if (b->size >= need) {
            if (prev) prev->next = b->next; else xly_free_list = b->next;
            size_t_ remaining = b->size - need;
            if (remaining >= sizeof(block_t) + 16) {
                block_t *tail = (block_t *)((unsigned char *)(b + 1) + need);
                tail->size = remaining - sizeof(block_t);
                tail->free = 1;
                tail->next = xly_free_list;
                xly_free_list = tail;
                b->size = need;
            }
            b->free = 0;
            return (void *)(b + 1);
        }
        prev = b; b = b->next;
    }

    size_t_ chunk = need + sizeof(block_t);
    if (chunk < ARENA_CHUNK) chunk = ARENA_CHUNK;
    chunk = align_up(chunk, 4096);
    block_t *nb = (block_t *)xly_mmap_region(chunk);
    if (!nb) return (void *)0;
    size_t_ avail = chunk - sizeof(block_t);
    size_t_ remaining = avail - need;
    if (remaining >= sizeof(block_t) + 16) {
        block_t *tail = (block_t *)((unsigned char *)(nb + 1) + need);
        tail->size = remaining - sizeof(block_t);
        tail->free = 1;
        tail->next = xly_free_list;
        xly_free_list = tail;
        nb->size = need;
    } else {
        nb->size = avail;
    }
    nb->free = 0;
    nb->next = 0; /* not on the free list until freed */
    return (void *)(nb + 1);
}

void free(void *p) {
    if (!p) return;
    block_t *b = ((block_t *)p) - 1;
    if (b->free) return; /* double-free guard: never double-link onto the list */
    b->free = 1;
    b->next = xly_free_list;
    xly_free_list = b;
}

void *calloc(size_t_ nmemb, size_t_ size) {
    size_t_ total = nmemb * size; /* overflow-naive: matches typical script workloads */
    void *p = malloc(total);
    if (p) {
        /* Word-at-a-time zero fill, not a byte loop — see the big comment
         * on memset() below for why this matters: every Xenly value
         * allocation goes through here, so this is the single hottest
         * path in the whole runtime for allocation-heavy programs. */
        u64 *w = (u64 *)p;
        size_t_ nw = total >> 3;
        for (size_t_ i = 0; i < nw; i++) w[i] = 0;
        unsigned char *c = (unsigned char *)p;
        for (size_t_ i = nw << 3; i < total; i++) c[i] = 0;
    }
    return p;
}

void *realloc(void *p, size_t_ newsize) {
    if (!p) return malloc(newsize);
    block_t *b = ((block_t *)p) - 1;
    if (b->size >= newsize) return p;
    void *np = malloc(newsize);
    if (!np) return (void *)0;
    unsigned char *s = (unsigned char *)p, *d = (unsigned char *)np;
    for (size_t_ i = 0; i < b->size; i++) d[i] = s[i];
    free(p);
    return np;
}

/* ═══════════════════════════════════════════════════════════════════════
 * STRING / MEMORY PRIMITIVES
 * ═══════════════════════════════════════════════════════════════════════ */
/* memcpy/memmove/memset below move 8 bytes at a time instead of 1.
 * Originally these were plain byte loops, which is correct but very slow
 * for the actual hot path through them: every single Xenly number/value
 * allocation goes through calloc() -> malloc() + memset(), and arithmetic
 * (xly_add/xly_sub/...) allocates a fresh boxed XlyVal per operation. A
 * tight loop doing millions of arithmetic ops means millions of calloc
 * calls, each paying for a byte-at-a-time zero-fill of a ~24-32 byte
 * struct — dozens of extra instructions apiece, multiplied by millions,
 * was most of why a self-hosted (`xenlyc cc`) binary measured ~1.5x
 * slower wall-clock than the same program built via gcc+real glibc malloc
 * on allocation-heavy benchmarks, even though both run the identical
 * generated code. Word-at-a-time stores close most of that gap. (A real
 * SIMD memcpy/memset would go further still, but unaligned pointers are
 * common enough here — e.g. packed string data — that done naively that
 * tends to trade a correctness bug for a speedup; 8-byte chunking is the
 * safe, big first win.) */
void *memcpy(void *d, const void *s, size_t_ n) {
    unsigned char *dd = (unsigned char *)d; const unsigned char *ss = (const unsigned char *)s;
    size_t_ nw = n >> 3;
    u64 *dw = (u64 *)dd; const u64 *sw = (const u64 *)ss;
    for (size_t_ i = 0; i < nw; i++) dw[i] = sw[i];
    for (size_t_ i = nw << 3; i < n; i++) dd[i] = ss[i];
    return d;
}
void *memmove(void *d, const void *s, size_t_ n) {
    unsigned char *dd = (unsigned char *)d; const unsigned char *ss = (const unsigned char *)s;
    if (dd == ss || n == 0) return d;
    if (dd < ss) {
        size_t_ nw = n >> 3;
        u64 *dw = (u64 *)dd; const u64 *sw = (const u64 *)ss;
        for (size_t_ i = 0; i < nw; i++) dw[i] = sw[i];
        for (size_t_ i = nw << 3; i < n; i++) dd[i] = ss[i];
    } else {
        for (size_t_ i = n; i-- > 0; ) dd[i] = ss[i];
    }
    return d;
}
void *memset(void *d, int c, size_t_ n) {
    unsigned char *dd = (unsigned char *)d;
    unsigned char cb = (unsigned char)c;
    u64 cw = 0x0101010101010101ULL * (u64)cb;
    size_t_ nw = n >> 3;
    u64 *dwp = (u64 *)dd;
    for (size_t_ i = 0; i < nw; i++) dwp[i] = cw;
    for (size_t_ i = nw << 3; i < n; i++) dd[i] = cb;
    return d;
}
size_t_ strlen(const char *s) { size_t_ n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t_ n) {
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (n == 0) return 0;
    return (unsigned char)*a - (unsigned char)*b;
}
char *strdup(const char *s) {
    size_t_ n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}
char *strstr(const char *hay, const char *needle) {
    if (!*needle) return (char *)hay;
    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n && *h == *n) { h++; n++; }
        if (!*n) return (char *)hay;
    }
    return (char *)0;
}

void *__memcpy_chk(void *d, const void *s, size_t_ n, size_t_ destlen) {
    if (n > destlen) { const char m[] = "*** xenlyc cc runtime: __memcpy_chk overflow ***\n";
        SYSCALL3(SYS_write, 2, m, sizeof(m) - 1); SYSCALL1(SYS_exit_group, 127); }
    return memcpy(d, s, n);
}

/* ═══════════════════════════════════════════════════════════════════════
 * STDIO (fd-based, unbuffered — no real FILE struct needed)
 * ═══════════════════════════════════════════════════════════════════════ */
typedef struct xly_file { int fd; } xly_file_t;
static xly_file_t xly_stdin_f  = { 0 };
static xly_file_t xly_stdout_f = { 1 };
void *stdin  = &xly_stdin_f;
void *stdout = &xly_stdout_f;

static int file_fd(void *f) { return ((xly_file_t *)f)->fd; }

int fputs(const char *s, void *f) {
    size_t_ n = strlen(s);
    long r = SYSCALL3(SYS_write, file_fd(f), s, n);
    return (r < 0) ? -1 : 0;
}
int fputc(int c, void *f) {
    unsigned char ch = (unsigned char)c;
    long r = SYSCALL3(SYS_write, file_fd(f), &ch, 1);
    return (r < 0) ? -1 : c;
}
int putc(int c, void *f) { return fputc(c, f); }
int fflush(void *f) { (void)f; return 0; /* unbuffered: nothing to flush */ }

char *fgets(char *buf, int size, void *f) {
    if (size <= 0) return (char *)0;
    int i = 0;
    while (i < size - 1) {
        char c;
        long r = SYSCALL3(SYS_read, file_fd(f), &c, 1);
        if (r <= 0) break;
        buf[i++] = c;
        if (c == '\n') break;
    }
    if (i == 0) return (char *)0;
    buf[i] = '\0';
    return buf;
}

/* ═══════════════════════════════════════════════════════════════════════
 * A MINIMAL snprintf/vsnprintf  — only the conversions libxly_rtc.a uses:
 * %s %c %d %i %u %x %ld %li %lu %lld %lli %llu %g %%
 * ═══════════════════════════════════════════════════════════════════════ */
#include <stdarg.h>

static int u2a(char *out, u64 v, int base, int upper) {
    char tmp[32]; int n = 0;
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (v == 0) tmp[n++] = '0';
    while (v) { tmp[n++] = digs[v % (unsigned)base]; v /= (unsigned)base; }
    for (int i = 0; i < n; i++) out[i] = tmp[n - 1 - i];
    return n;
}
static int i2a(char *out, i64 v, int base) {
    if (v < 0) { out[0] = '-'; return 1 + u2a(out + 1, (u64)(-v), base, 0); }
    return u2a(out, (u64)v, base, 0);
}

/* C's plain %g: default precision 6 significant digits; scientific notation
 * when exp < -4 or exp >= precision. (xly_rt.c uses plain "%g" only.) */
#define XLY_G_PREC 6
/* double -> %g-style decimal text. */
static int dtoa_g(char *out, double v) {
    int outn = 0;
    if (v != v) { out[0]='n';out[1]='a';out[2]='n'; return 3; } /* NaN */
    if (v < 0) { out[outn++] = '-'; v = -v; }
    if (v == 0.0) { out[outn++] = '0'; return outn; }
    if (v > 1.7976931348623157e308) { out[outn++]='i';out[outn++]='n';out[outn++]='f'; return outn; } /* +inf: would loop forever below */

    /* range-reduce to [1,10) in x87 long double (64-bit mantissa, no libc),
     * stepping by 10^16 so rounding error from repeated /10 doesn't reach
     * the printed digits. */
    long double lv = (long double)v;
    int exp = 0;
    while (lv >= 1e16L)  { lv /= 1e16L;  exp += 16; }
    while (lv >= 10.0L)  { lv /= 10.0L;  exp++; }
    while (lv < 1e-15L)  { lv *= 1e16L;  exp -= 16; }
    while (lv < 1.0L)    { lv *= 10.0L;  exp--; }

    /* extract 16 digits, round to XLY_G_PREC significant digits with carry,
     * then trim trailing zeros */
    char digs[18]; int nd = 0;
    long double frac = lv;
    for (int i = 0; i < 16; i++) {
        int d = (int)frac;
        if (d > 9) d = 9;
        if (d < 0) d = 0;
        digs[nd++] = (char)('0' + d);
        frac = (frac - (long double)d) * 10.0L;
    }
    if (digs[XLY_G_PREC] >= '5') {
        int k = XLY_G_PREC - 1;
        while (k >= 0) {
            if (digs[k] == '9') { digs[k] = '0'; k--; }
            else { digs[k]++; break; }
        }
        if (k < 0) { /* 9.99.. rounded up to 10.0 */
            digs[0] = '1';
            for (int i = 1; i < XLY_G_PREC; i++) digs[i] = '0';
            exp++;
        }
    }
    nd = XLY_G_PREC;
    while (nd > 1 && digs[nd - 1] == '0') nd--;

    /* %g rule: use scientific notation if exp < -4 or exp >= precision(6) */
    if (exp < -4 || exp >= XLY_G_PREC) {
        out[outn++] = digs[0];
        if (nd > 1) {
            out[outn++] = '.';
            for (int i = 1; i < nd; i++) out[outn++] = digs[i];
        }
        out[outn++] = 'e';
        out[outn++] = (exp < 0) ? '-' : '+';
        int ae = exp < 0 ? -exp : exp;
        char ebuf[32]; int en = u2a(ebuf, (u64)ae, 10, 0);
        if (en < 2) out[outn++] = '0';
        for (int i = 0; i < en; i++) out[outn++] = ebuf[i];
    } else if (exp >= 0) {
        for (int i = 0; i <= exp; i++) out[outn++] = (i < nd) ? digs[i] : '0';
        if (nd > exp + 1) {
            out[outn++] = '.';
            for (int i = exp + 1; i < nd; i++) out[outn++] = digs[i];
        }
    } else {
        out[outn++] = '0'; out[outn++] = '.';
        for (int i = 0; i < -exp - 1; i++) out[outn++] = '0';
        for (int i = 0; i < nd; i++) out[outn++] = digs[i];
    }
    return outn;
}

static int xly_vsnprintf(char *buf, size_t_ maxlen, const char *fmt, va_list ap) {
    size_t_ pos = 0;
    #define PUT(ch) do { if (pos + 1 < maxlen) buf[pos] = (char)(ch); pos++; } while (0)
    #define PUTS(s,n) do { for (size_t_ _i = 0; _i < (size_t_)(n); _i++) PUT((s)[_i]); } while (0)

    while (*fmt) {
        if (*fmt != '%') { PUT(*fmt++); continue; }
        fmt++;
        int is_long = 0, is_longlong = 0;
        while (*fmt == 'l') { is_longlong = is_long; is_long = 1; fmt++; }
        char tmp[64];
        switch (*fmt) {
            case 's': { const char *s = va_arg(ap, const char *); if (!s) s = "(null)";
                        PUTS(s, strlen(s)); break; }
            case 'c': { char c = (char)va_arg(ap, int); PUT(c); break; }
            case 'd': case 'i': {
                i64 v = is_longlong ? va_arg(ap, long long) : is_long ? va_arg(ap, long) : va_arg(ap, int);
                int n = i2a(tmp, v, 10); PUTS(tmp, n); break; }
            case 'u': {
                u64 v = is_longlong ? va_arg(ap, unsigned long long) : is_long ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int);
                int n = u2a(tmp, v, 10, 0); PUTS(tmp, n); break; }
            case 'x': case 'X': {
                u64 v = is_longlong ? va_arg(ap, unsigned long long) : is_long ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int);
                int n = u2a(tmp, v, 16, *fmt == 'X'); PUTS(tmp, n); break; }
            case 'g': case 'f': case 'e': {
                double v = va_arg(ap, double); int n = dtoa_g(tmp, v); PUTS(tmp, n); break; }
            case '%': PUT('%'); break;
            default: PUT('%'); if (*fmt) PUT(*fmt); break;
        }
        if (*fmt) fmt++;
    }
    if (maxlen > 0) buf[pos < maxlen ? pos : maxlen - 1] = '\0';
    #undef PUT
    #undef PUTS
    return (int)pos;
}
int snprintf(char *buf, size_t_ maxlen, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int r = xly_vsnprintf(buf, maxlen, fmt, ap);
    va_end(ap);
    return r;
}
int __snprintf_chk(char *buf, size_t_ maxlen, int flag, size_t_ slen, const char *fmt, ...) {
    (void)flag; if (slen < maxlen) maxlen = slen;
    va_list ap; va_start(ap, fmt);
    int r = xly_vsnprintf(buf, maxlen, fmt, ap);
    va_end(ap);
    return r;
}

/* ═══════════════════════════════════════════════════════════════════════
 * strtod — accumulate mantissa as integer, scale by 10^exponent
 * ═══════════════════════════════════════════════════════════════════════ */
double strtod(const char *s, char **endptr) {
    const char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == '\f' || *p == '\v') p++;
    int neg = 0;
    if (*p == '+' || *p == '-') { neg = (*p == '-'); p++; }
    double mant = 0.0; int any = 0;
    while (*p >= '0' && *p <= '9') { mant = mant * 10.0 + (*p - '0'); p++; any = 1; }
    int frac_digits = 0;
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9') { mant = mant * 10.0 + (*p - '0'); frac_digits++; p++; any = 1; }
    }
    int exp = 0;
    if (any && (*p == 'e' || *p == 'E')) {
        const char *save = p; p++;
        int eneg = 0;
        if (*p == '+' || *p == '-') { eneg = (*p == '-'); p++; }
        if (*p >= '0' && *p <= '9') {
            int ev = 0;
            while (*p >= '0' && *p <= '9') { ev = ev * 10 + (*p - '0'); p++; }
            exp = eneg ? -ev : ev;
        } else { p = save; }
    }
    exp -= frac_digits;
    double scale = 1.0; double base = 10.0; int e = exp < 0 ? -exp : exp;
    while (e) {
        if (e & 1) scale *= base;
        base *= base; e >>= 1;
    }
    double result = exp < 0 ? mant / scale : mant * scale;
    if (endptr) *endptr = (char *)(any ? p : s);
    return neg ? -result : result;
}

/* ═══════════════════════════════════════════════════════════════════════
 * ctype — ASCII / "C"-locale tables (matches real glibc's own default,
 * since a statically-linked binary that never calls setlocale() behaves
 * identically). __ctype_b_loc's bit value for _ISspace (0x2000) and the
 * toupper/tolower remap-table convention were verified empirically
 * against this system's real glibc rather than guessed from memory.
 * ═══════════════════════════════════════════════════════════════════════ */
static unsigned short xly_ctype_b[384];
static int             xly_ctype_upper[384];
static int             xly_ctype_lower[384];
static unsigned short *xly_ctype_b_ptr  = xly_ctype_b + 128;
static int            *xly_ctype_up_ptr = xly_ctype_upper + 128;
static int            *xly_ctype_lo_ptr = xly_ctype_lower + 128;
static int xly_ctype_inited = 0;

static void xly_ctype_init(void) {
    if (xly_ctype_inited) return;
    xly_ctype_inited = 1;
    for (int c = -128; c < 256; c++) {
        xly_ctype_up_ptr[c] = c;
        xly_ctype_lo_ptr[c] = c;
        xly_ctype_b_ptr[c]  = 0;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r')
            xly_ctype_b_ptr[c] |= 0x2000; /* _ISspace */
        if (c >= 'A' && c <= 'Z') xly_ctype_lo_ptr[c] = c + 32;
        if (c >= 'a' && c <= 'z') xly_ctype_up_ptr[c] = c - 32;
    }
}
const unsigned short **__ctype_b_loc(void) { xly_ctype_init(); return (const unsigned short **)&xly_ctype_b_ptr; }
const int **__ctype_toupper_loc(void)      { xly_ctype_init(); return (const int **)&xly_ctype_up_ptr; }
const int **__ctype_tolower_loc(void)      { xly_ctype_init(); return (const int **)&xly_ctype_lo_ptr; }

/* ═══════════════════════════════════════════════════════════════════════
 * strerror — small table for the errno values this runtime can produce
 * ═══════════════════════════════════════════════════════════════════════ */
char *strerror(int e) {
    switch (e) {
        case 1:  return (char *)"Operation not permitted";
        case 2:  return (char *)"No such file or directory";
        case 4:  return (char *)"Interrupted system call";
        case 9:  return (char *)"Bad file descriptor";
        case 12: return (char *)"Cannot allocate memory";
        case 13: return (char *)"Permission denied";
        case 22: return (char *)"Invalid argument";
        case 32: return (char *)"Broken pipe";
        default: return (char *)"Unknown error";
    }
}

/* ═══════════════════════════════════════════════════════════════════════
 * process control / misc
 * ═══════════════════════════════════════════════════════════════════════ */
void exit(int code) { SYSCALL1(SYS_exit_group, code); __builtin_unreachable(); }
void __stack_chk_fail(void) {
    const char m[] = "*** stack smashing detected ***\n";
    SYSCALL3(SYS_write, 2, m, sizeof(m) - 1);
    SYSCALL1(SYS_exit_group, 127);
    __builtin_unreachable();
}

long syscall(long nr, ...) {
    va_list ap; va_start(ap, nr);
    long a1 = va_arg(ap, long), a2 = va_arg(ap, long), a3 = va_arg(ap, long);
    long a4 = va_arg(ap, long), a5 = va_arg(ap, long), a6 = va_arg(ap, long);
    va_end(ap);
    return sysret(xly_syscall6(nr, a1, a2, a3, a4, a5, a6));
}

long time(long *tloc) {
    static long ts[2];
    long r = SYSCALL2(SYS_clock_gettime, 0 /*CLOCK_REALTIME*/, ts);
    long secs = (r == 0) ? ts[0] : 0;
    if (tloc) *tloc = secs;
    return secs;
}

/* glibc-compatible rand()/srand(): TYPE_3 additive feedback generator
 * (r[i] = r[i-3] + r[i-31], output r>>1), seeded as glibc's srandom_r does,
 * so sequences match a gcc+glibc build. */
static int xly_rr[34]; static int xly_rr_i; static int xly_rr_ready;
void srand(unsigned int seed) {
    int word = (int)seed; if (word == 0) word = 1;
    xly_rr[0] = word;
    for (int i = 1; i < 31; i++) {
        int hi = word / 127773, lo = word % 127773;
        word = 16807 * lo - 2836 * hi;
        if (word < 0) word += 2147483647;
        xly_rr[i] = word;
    }
    for (int i = 31; i < 34; i++) xly_rr[i] = xly_rr[i - 31];
    xly_rr_i = 34;
    xly_rr_ready = 1;
    for (int k = 0; k < 310; k++) {
        xly_rr[xly_rr_i % 34] = (int)((unsigned)xly_rr[(xly_rr_i - 31) % 34] + (unsigned)xly_rr[(xly_rr_i - 3) % 34]);
        xly_rr_i++;
    }
}
int rand(void) {
    if (!xly_rr_ready) srand(1);
    unsigned v = (unsigned)xly_rr[(xly_rr_i - 31) % 34] + (unsigned)xly_rr[(xly_rr_i - 3) % 34];
    xly_rr[xly_rr_i % 34] = (int)v;
    xly_rr_i++;
    if (xly_rr_i >= 34 * 1000000) xly_rr_i = 34 + (xly_rr_i % 34);
    return (int)(v >> 1);
}

/* ═══════════════════════════════════════════════════════════════════════
 * MATH  — range-reduction + series. See file header for accuracy notes.
 * ═══════════════════════════════════════════════════════════════════════ */
double sqrt(double x) {
    double r;
    __asm__ ("sqrtsd %1, %0" : "=x"(r) : "x"(x));
    return r;
}
double fabs_(double x) { return x < 0 ? -x : x; }
/* Any double with |x| >= 2^52 is already an integer (and the long long cast
 * below is undefined past 2^63), so return it unchanged; NaN/inf also pass
 * through. Zero keeps its sign. */
static int xly_is_integral_or_special(double x) {
    return x != x || x == 0.0 || x >= 4503599627370496.0 || x <= -4503599627370496.0;
}
double trunc(double x) {
    if (xly_is_integral_or_special(x)) return x;
    long long i = (long long)x; /* truncates toward zero, matches trunc() */
    double r = (double)i;
    return (r == 0.0 && x < 0) ? -0.0 : r;
}
/* floor/ceil: libxly_rtc_sh.a references both. They were only absent from
 * this shim because gcc happened to inline them in an older build; a rebuild
 * with a different compiler turned them into real calls and every
 * `xenlyc cc` link failed with "undefined symbol 'floor'". */
double floor(double x) {
    if (xly_is_integral_or_special(x)) return x;
    double r = (double)(long long)x;
    if (r > x) r -= 1.0;
    return (r == 0.0 && x < 0) ? -0.0 : r;
}
double ceil(double x) {
    if (xly_is_integral_or_special(x)) return x;
    double r = (double)(long long)x;
    if (r < x) r += 1.0;
    return (r == 0.0 && x < 0) ? -0.0 : r;
}
double round(double x) {
    double t = trunc(x);
    double diff = x - t;
    if (diff >= 0.5) t += 1.0;
    else if (diff <= -0.5) t -= 1.0;
    return t;
}
double fmod(double x, double y) {
    if (y == 0.0) return 0.0 / 0.0;
    double q = trunc(x / y);
    return x - q * y;
}
double cbrt(double x) {
    if (x == 0.0) return 0.0;
    int neg = x < 0; if (neg) x = -x;
    double g = sqrt(sqrt(x)); /* rough seed */
    for (int i = 0; i < 40; i++) g = (2.0 * g + x / (g * g)) / 3.0; /* Newton */
    return neg ? -g : g;
}
double hypot(double x, double y) {
    x = fabs_(x); y = fabs_(y);
    double m = x > y ? x : y, n = x > y ? y : x;
    if (m == 0.0) return 0.0;
    double r = n / m;
    return m * sqrt(1.0 + r * r);
}

static const double XLY_LN2  = 0.6931471805599453094;
static const double XLY_LN10 = 2.302585092994045684;

/* exp(x) via range reduction x = n*ln2 + r, |r|<=ln2/2, Taylor on e^r */
double exp(double x) {
    if (x == 0.0) return 1.0;
    int n = (int)(x / XLY_LN2 + (x >= 0 ? 0.5 : -0.5));
    double r = x - n * XLY_LN2;
    double term = 1.0, sum = 1.0;
    for (int k = 1; k <= 20; k++) { term *= r / k; sum += term; }
    /* scale by 2^n via bit manipulation */
    union { double d; u64 u; } u; u.d = sum;
    i64 exp_bits = ((u.u >> 52) & 0x7ff) + n;
    if (exp_bits <= 0) return 0.0;
    if (exp_bits >= 0x7ff) return sum * 0.0 == 0.0 ? 1.0/0.0 : sum; /* overflow -> inf */
    u.u = (u.u & ~((u64)0x7ff << 52)) | ((u64)exp_bits << 52);
    return u.d;
}
/* log(x): x = m*2^e with m folded into [sqrt(1/2), sqrt(2)), then
 * ln(m) = 2*atanh(s), s=(m-1)/(m+1), |s| <= 0.172: full double precision in
 * ~14 terms, and log(1) is exactly 0. */
double log(double x) {
    if (x <= 0.0) return x == 0.0 ? -1.0/0.0 : 0.0/0.0;
    union { double d; u64 u; } u; u.d = x;
    int e = (int)((u.u >> 52) & 0x7ff) - 1022;
    u.u = (u.u & ~((u64)0x7ff << 52)) | ((u64)1022 << 52); /* mantissa in [0.5,1) */
    double m = u.d;
    if (m < 0.70710678118654752440) { m *= 2.0; e -= 1; }
    double s = (m - 1.0) / (m + 1.0);
    double s2 = s * s, term = s, sum = s;
    for (int k = 3; k <= 41; k += 2) { term *= s2; sum += term / k; }
    return 2.0 * sum + e * XLY_LN2;
}
double log2(double x)  { return log(x) / XLY_LN2; }
double log10(double x) { return log(x) / XLY_LN10; }
double pow(double x, double y) {
    if (x == 0.0) return y > 0 ? 0.0 : 1.0/0.0;
    if (y == trunc(y) && fabs_(y) < 1e9) {
        /* exact(ish) integer exponent via fast exponentiation */
        long long n = (long long)y; int neg = n < 0; if (neg) n = -n;
        double base = x, result = 1.0;
        while (n) { if (n & 1) result *= base; base *= base; n >>= 1; }
        return neg ? 1.0 / result : result;
    }
    return exp(y * log(x));
}

/* sin/cos via quadrant reduction to [-pi/4,pi/4] + Taylor */
static const double XLY_PI    = 3.14159265358979323846;
static const double XLY_TWOPI = 6.28318530717958647692;
static const double XLY_HALFPI= 1.57079632679489661923;

static void reduce_quadrant(double x, double *r, int *quadrant) {
    double y = fmod(x, XLY_TWOPI);
    if (y < 0) y += XLY_TWOPI;
    int q = (int)(y / XLY_HALFPI);
    double rem = y - q * XLY_HALFPI;
    if (rem > XLY_HALFPI / 2.0) { rem -= XLY_HALFPI; q += 1; }
    *r = rem; *quadrant = q & 3;
}
static double sin_taylor(double r) {
    double term = r, sum = r, r2 = r * r;
    for (int k = 1; k <= 10; k++) { term *= -r2 / ((2*k)*(2*k+1)); sum += term; }
    return sum;
}
static double cos_taylor(double r) {
    double term = 1.0, sum = 1.0, r2 = r * r;
    for (int k = 1; k <= 10; k++) { term *= -r2 / ((2*k-1)*(2*k)); sum += term; }
    return sum;
}
double sin(double x) {
    double r; int q; reduce_quadrant(x, &r, &q);
    switch (q & 3) {
        case 0: return sin_taylor(r);
        case 1: return cos_taylor(r);
        case 2: return -sin_taylor(r);
        default: return -cos_taylor(r);
    }
}
double cos(double x) {
    double r; int q; reduce_quadrant(x, &r, &q);
    switch (q & 3) {
        case 0: return cos_taylor(r);
        case 1: return -sin_taylor(r);
        case 2: return -cos_taylor(r);
        default: return sin_taylor(r);
    }
}
double tan(double x) {
    double c = cos(x);
    if (c == 0.0) return 1.0/0.0;
    return sin(x) / c;
}
/* atan: fold |x| into [0,1], then two half-angle reductions
 * atan(x) = 2*atan(x / (1 + sqrt(1 + x^2))) bring x <= 0.199 so 25 Taylor
 * terms reach full double precision. */
double atan(double x) {
    int neg = x < 0; if (neg) x = -x;
    int recip = x > 1.0;
    if (recip) x = 1.0 / x;
    x = x / (1.0 + sqrt(1.0 + x * x));
    x = x / (1.0 + sqrt(1.0 + x * x));
    double x2 = x * x, term = x, sum = x;
    for (int k = 1; k <= 25; k++) {
        term *= -x2;
        sum += term / (2 * k + 1);
    }
    sum *= 4.0;
    double r = recip ? XLY_HALFPI - sum : sum;
    return neg ? -r : r;
}
double atan2(double y, double x) {
    if (x > 0) return atan(y / x);
    if (x < 0) return y >= 0 ? atan(y / x) + XLY_PI : atan(y / x) - XLY_PI;
    /* x == 0 */
    if (y > 0) return XLY_HALFPI;
    if (y < 0) return -XLY_HALFPI;
    return 0.0;
}
double asin(double x) {
    if (x <= -1.0) return -XLY_HALFPI;
    if (x >= 1.0) return XLY_HALFPI;
    return atan(x / sqrt(1.0 - x * x));
}
double acos(double x) { return XLY_HALFPI - asin(x); }

#else
typedef int xly_shim_unsupported_host;
#endif /* __linux__ && __x86_64__ */
