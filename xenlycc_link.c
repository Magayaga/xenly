/*
 * XENLY - high-level and general-purpose programming language
 * created, designed, and developed by Cyril John Magayaga (cjmagayaga957@gmail.com, cyrilmagayaga@proton.me).
 */
/*
 * xenlycc_link.c  —  self-hosted assemble+link path for "xenlyc cc"
 *
 * See xenlycc_link.h for the role this file plays. Current status
 * (tracked honestly rather than claimed as finished):
 *
 *   - Relocation resolution in xlnk is correct (fixed in xenly_linker.c:
 *     it used to use only the raw instruction addend and never looked up
 *     the referenced symbol's address at all).
 *   - __{preinit,init,fini}_array_{start,end}, __bss_start, _end, _edata
 *     are synthesized by xlnk's layout pass, matching what a real
 *     linker's default script provides.
 *   - Real static glibc still can't be linked through xlnk: glibc's
 *     static-PIE startup resolves CPU-variant IFUNCs (memcpy, strlen,
 *     etc.) via a __rela_iplt_start/__rela_iplt_end-bounded table that a
 *     real linker synthesizes from each object's STT_GNU_IFUNC symbols,
 *     and xlnk doesn't synthesize that table.
 *   - So instead of real glibc, this links against libxly_shim.a
 *     (src/xly_shim.c) — a small freestanding runtime built directly on
 *     Linux syscalls that never uses IFUNCs, TLS, or init/fini arrays in
 *     the first place, sidestepping the whole class of problem rather
 *     than solving it for real glibc.
 *
 * Only --static is supported: xlnk's dynamic (ET_DYN) writer doesn't yet
 * emit a real .dynamic/.dynsym/DT_NEEDED, so a "dynamic" binary from xlnk
 * wouldn't actually load under a real dynamic linker.
 */
#include "xenlycc_link.h"
#include "xenly_linker.h"
#include "xenlycc_asm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>

static double now_ms_xcc(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

/* path.ext -> path.newext (same rule xenlyc_main.c's codegen stage uses) */
static char *xcc_swap_ext(const char *path, const char *ext) {
    const char *dot = strrchr(path, '.');
    const char *slash = strrchr(path, '/');
    size_t base_len = (dot && (!slash || dot > slash))
                       ? (size_t)(dot - path) : strlen(path);
    size_t ext_len = strlen(ext);
    char *out = (char *)malloc(base_len + ext_len + 1);
    if (!out) return NULL;
    memcpy(out, path, base_len);
    memcpy(out + base_len, ext, ext_len);
    out[base_len + ext_len] = '\0';
    return out;
}

int xenlycc_self_hosted_supported(const char **why_not) {
    /* Test hook: XENLYC_CC_PRETEND_UNSUPPORTED=macos|arch exercises the
     * fallback on Linux exactly as a real macOS / non-x86-64 build would. */
    const char *pretend = getenv("XENLYC_CC_PRETEND_UNSUPPORTED");
    if (pretend && *pretend) {
        if (why_not)
            *why_not = (strcmp(pretend, "macos") == 0)
                ? "macOS needs a Mach-O assembler/linker backend (xasm and xlnk currently emit/link x86-64 ELF only)"
                : "this CPU architecture is not x86-64 (xasm only encodes x86-64)";
        return 0;
    }
#if defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
    if (why_not) *why_not = NULL;
    return 1;
#else
    if (why_not) {
#  if defined(__APPLE__) && defined(__MACH__)
        *why_not = "macOS needs a Mach-O assembler/linker backend (xasm and xlnk currently emit/link x86-64 ELF only)";
#  elif defined(__linux__)
        *why_not = "this CPU architecture is not x86-64 (xasm only encodes x86-64)";
#  else
        *why_not = "this operating system is not supported by xasm/xlnk yet (Linux x86-64 only)";
#  endif
    }
    return 0;
#endif
}

int xenlycc_self_hosted_link(const char *asm_path, const char *rt_path,
                              const char *output, int do_static,
                              int verbose, int color) {
    (void)color;
    const char *out_name = output ? output : "a.out";
    char *obj_path = xcc_swap_ext(asm_path, ".o");
    if (!obj_path) {
        fprintf(stderr, "[xenlyc cc] error: out of memory\n");
        return 1;
    }

    /* Assemble .s -> .o with Xenly's own assembler (src/xenlycc_asm.c) —
     * no `as`, no external process at all in this stage. This was the last
     * external-process dependency `xenlyc cc` had; xlnk below already
     * replaces ld/gcc/clang entirely. */
    double t_asm0 = now_ms_xcc();
    if (verbose) fprintf(stderr, "[xenlyc cc] assemble (xasm, built-in): %s -> %s\n", asm_path, obj_path);
    if (xenlycc_assemble(asm_path, obj_path, verbose) != 0) {
        fprintf(stderr, "[xenlyc cc] assemble failed\n");
        free(obj_path);
        return 1;
    }
    double t_asm1 = now_ms_xcc();
    if (getenv("XENLYC_CC_TIME")) {
        struct stat ost;
        fprintf(stderr, "[xenlyc cc] xasm: %.2f ms\n", t_asm1 - t_asm0);
        if (stat(obj_path, &ost) == 0)
            fprintf(stderr, "[xenlyc cc] xasm object: %lld bytes\n", (long long)ost.st_size);
    }

    if (!do_static) {
        /* xlnk's dynamic (ET_DYN) output path does not yet emit a real
         * .dynamic/.dynsym/DT_NEEDED, so a dynamically-linked executable
         * from xlnk would not actually load. Fail clearly instead of
         * producing a binary that looks right and isn't. */
        fprintf(stderr,
            "[xenlyc cc] error: dynamic linking via the built-in linker (xlnk) "
            "is not implemented yet.\n"
            "[xenlyc cc]  fix: pass --static, or use plain `xenlyc` (gcc-based) "
            "for a dynamic binary.\n");
        unlink(obj_path);
        free(obj_path);
        return 1;
    }

    XlnkConfig cfg = xlnk_default_config();
    cfg.output    = out_name;
    cfg.is_static = 1;
    cfg.verbose   = verbose;
    xlnk_add_object(&cfg, obj_path);
    xlnk_add_library(&cfg, rt_path);

    /* Link against our own minimal freestanding runtime shim (src/xly_shim.c)
     * instead of real static glibc. Real glibc pulls in IFUNC resolution
     * (.rela.iplt/__rela_iplt_start) and other static-startup machinery
     * xlnk does not synthesize; the shim never uses any of that, so static
     * linking through xlnk actually completes. Looked for next to
     * libxly_rtc.a (same directory as rt_path), since both ship together. */
    {
        char shim_path[1024];
        const char *slash = strrchr(rt_path, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - rt_path);
            if (dlen >= sizeof(shim_path) - 32) dlen = sizeof(shim_path) - 32;
            memcpy(shim_path, rt_path, dlen);
            snprintf(shim_path + dlen, sizeof(shim_path) - dlen, "/libxly_shim.a");
        } else {
            snprintf(shim_path, sizeof(shim_path), "libxly_shim.a");
        }
        if (access(shim_path, R_OK) == 0) {
            if (verbose) fprintf(stderr, "[xenlyc cc] shim runtime: %s\n", shim_path);
            xlnk_add_library(&cfg, shim_path);
        } else {
            fprintf(stderr,
                "[xenlyc cc] error: cannot find libxly_shim.a (searched: %s)\n"
                "[xenlyc cc]  fix: run `make libxly_shim.a` and copy it next to libxly_rtc.a\n",
                shim_path);
            unlink(obj_path);
            free(obj_path);
            return 1;
        }
    }

    double t_link0 = now_ms_xcc();
    int rc = xlnk_link(&cfg);
    double t_link1 = now_ms_xcc();
    if (getenv("XENLYC_CC_TIME")) fprintf(stderr, "[xenlyc cc] xlnk: %.2f ms\n", t_link1 - t_link0);
    unlink(obj_path);
    free(obj_path);

    if (rc != XLNK_OK) {
        fprintf(stderr, "[xenlyc cc] link failed: %s\n", xlnk_error_string(rc));
        return 1;
    }
    chmod(out_name, 0755);
    fprintf(stderr, "[xenlyc cc] OK  ->  %s  (self-hosted, static, xlnk v%s)\n",
            out_name, xlnk_version());
    return 0;
}
