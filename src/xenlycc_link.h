/*
 * XENLY - high-level and general-purpose programming language
 * created, designed, and developed by Cyril John Magayaga (cjmagayaga957@gmail.com, cyrilmagayaga@proton.me).
 */
/*
 * xenlycc_link.h  —  self-hosted assemble+link path for "xenlyc cc"
 *
 * This is the gcc/clang/ld-free half of the native compiler: it takes the
 * .s file xenlyc_main.c's codegen stage already produced and turns it into
 * an executable using only Xenly's own assembler (xasm, src/xenlycc_asm.c)
 * and linker (xlnk, src/xenly_linker.c) — no as/cc/gcc/clang/ld, no
 * external process at all. Supported today: Linux x86-64, static ELF.
 * Callers ask xenlycc_self_hosted_supported() first and fall back to the
 * system toolchain elsewhere.
 *
 * Kept separate from xenlyc_main.c (which still drives the gcc-based
 * default `xenlyc` path) so the self-hosting half of the compiler has its
 * own file, independent of the gcc fallback driver.
 */
#ifndef XENLYCC_LINK_H
#define XENLYCC_LINK_H

/* 1 if the self-hosted path can run here; else 0 and *why_not (if given)
 * points at a short static explanation. */
int xenlycc_self_hosted_supported(const char **why_not);

/* Assemble `asm_path` with xasm and link the result against `rt_path`
 * (libxly_rtc.a) using xlnk. `output` is the executable name (NULL ->
 * "a.out"). Only --static is supported today (see xenlycc_link.c for why
 * dynamic output is refused). Returns 0 on success, 1 on failure — same
 * convention as main()'s own exit codes. Writes its own [xenlyc cc]-
 * prefixed diagnostics to stderr. */
int xenlycc_self_hosted_link(const char *asm_path, const char *rt_path,
                              const char *output, int do_static,
                              int verbose, int color);

#endif /* XENLYCC_LINK_H */
