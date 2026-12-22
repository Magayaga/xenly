/*
 * XENLY - high-level and general-purpose programming language
 * created, designed, and developed by Cyril John Magayaga (cjmagayaga957@gmail.com, cyrilmagayaga@proton.me).
 */
/*
 * xenlycc_asm.h — Xenly's own x86-64 assembler (xasm)
 *
 * Turns the AT&T-syntax .s file codegen.c emits directly into an ELF64
 * ET_REL object file, without ever invoking the system `as`. This is the
 * last external-process dependency `xenlyc cc` had (xlnk already replaces
 * ld/gcc/clang for linking); with this, the whole "compile a .xe file to a
 * native binary" pipeline is in-house, down to individual instruction
 * bytes — a real assembler, not a wrapper around one.
 *
 * Scope: this is NOT a general-purpose x86-64 assembler. It only
 * implements the exact mnemonics, operand forms, and register set that
 * codegen.c's x86-64 backend actually emits (surveyed directly from the
 * generated assembly across every example in the tree: see the comment
 * block at the top of xenlycc_asm.c for the full inventory). Feeding it
 * hand-written or gcc-emitted assembly is not a supported use case.
 */
#ifndef XENLYCC_ASM_H
#define XENLYCC_ASM_H

/* Assemble the AT&T x86-64 .s file at asm_path into an ELF64 ET_REL object
 * at obj_path. Returns 0 on success, non-zero (with a diagnostic already
 * printed to stderr) on failure. */
int xenlycc_assemble(const char *asm_path, const char *obj_path, int verbose);

#endif
