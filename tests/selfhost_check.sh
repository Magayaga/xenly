#!/bin/sh
# Verifies `xenlyc cc` (self-hosted path on Linux x86-64; automatic fallback
# to the system toolchain on macOS / other hosts) produces programs whose
# output is byte-identical to a plain `xenlyc` build.
#
#   usage: tests/selfhost_check.sh [path/to/xenlyc]
#
# Only deterministic examples are listed (no clock/random output).
set -u
XENLYC="${1:-./xenlyc}"
TMP="$(mktemp -d 2>/dev/null || mktemp -d -t xenlycchk)"
trap 'rm -rf "$TMP"' EXIT
EXAMPLES="hello ascii_demo oop_basics oop_inheritance oop_showcase oop_polymorphism oop_edge_cases sys_demo functional math_enhanced_demo test_enum declarative decl_demo decl_work decl_final fp_immutability type_system"

OS="$(uname -s)"; ARCH="$(uname -m)"
echo "host: $OS $ARCH"

# Platform behaviour: Linux x86-64 must take the self-hosted path, anything
# else must announce the fallback (and still produce a working binary).
"$XENLYC" cc examples/hello.xe -o "$TMP/hello_cc" >"$TMP/cc.log" 2>&1 || { cat "$TMP/cc.log"; echo "FAIL: xenlyc cc failed"; exit 1; }
if [ "$OS" = "Linux" ] && { [ "$ARCH" = "x86_64" ] || [ "$ARCH" = "amd64" ]; }; then
    grep -q "self-hosted, static" "$TMP/cc.log" || { cat "$TMP/cc.log"; echo "FAIL: expected the self-hosted path on Linux x86-64"; exit 1; }
    echo "ok: self-hosted path (xasm + xlnk)"
else
    grep -q "falling back to the system toolchain" "$TMP/cc.log" || { cat "$TMP/cc.log"; echo "FAIL: expected the fallback notice on $OS $ARCH"; exit 1; }
    echo "ok: fell back to the system toolchain"
fi

fail=0
for n in $EXAMPLES; do
    "$XENLYC" "examples/$n.xe" -o "$TMP/ref_$n" >/dev/null 2>&1 || { echo "FAIL $n: plain xenlyc build"; fail=1; continue; }
    "$XENLYC" cc "examples/$n.xe" -o "$TMP/cc_$n" >/dev/null 2>&1 || { echo "FAIL $n: xenlyc cc build"; fail=1; continue; }
    "$TMP/ref_$n" </dev/null >"$TMP/ref_$n.out" 2>&1
    "$TMP/cc_$n"  </dev/null >"$TMP/cc_$n.out"  2>&1
    if cmp -s "$TMP/ref_$n.out" "$TMP/cc_$n.out"; then echo "ok: $n"
    else echo "FAIL $n: output differs"; diff "$TMP/ref_$n.out" "$TMP/cc_$n.out" | head -5; fail=1; fi
done
# OOP: the interpreter is the reference. Compiled classes must behave the same.
if [ -x ./xenly ]; then
    for n in oop_basics oop_inheritance oop_showcase oop_polymorphism oop_edge_cases; do
        ./xenly "examples/$n.xe" </dev/null >"$TMP/int_$n.out" 2>&1
        if cmp -s "$TMP/int_$n.out" "$TMP/cc_$n.out"; then echo "ok: $n (compiled == interpreter)"
        else echo "FAIL $n: compiled output differs from the interpreter"; diff "$TMP/int_$n.out" "$TMP/cc_$n.out" | head -5; fail=1; fi
    done
fi
[ "$fail" -eq 0 ] && echo "all self-host checks passed" || { echo "self-host checks FAILED"; exit 1; }
