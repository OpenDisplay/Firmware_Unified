#!/usr/bin/env bash
# Exercise the force-included TC32 compatibility header without linking.
set -euo pipefail
cc=$1
header="$(dirname "${BASH_SOURCE[0]}")/../libc/include/od_tlsr_compat.h"
compile_assertions() {
    "$cc" -std=gnu99 -include "$header" -x c -fsyntax-only - <<END
_Static_assert(sizeof(char) == 1, "size");
_Static_assert($1, "file scope");
void check(int n) { _Static_assert($2, "block scope"); }
END
}
expect_rejected() {
    if compile_assertions "$@" 2>/dev/null; then
        echo "compiler accepted invalid _Static_assert ($*)" >&2
        exit 1
    fi
}
compile_assertions 1 1
expect_rejected 0 1
expect_rejected 1 0
expect_rejected 1 n
