#!/usr/bin/env bash
# Packs a program into one file that unpacks itself in memory.
# usage: pack.sh macos PROGRAM OUT CUTS               CUTS as printed by hot.sh
#        pack.sh linux-x86_64|linux-arm64 PROGRAM OUT  with clang in CC and ld.lld in LD_LLD, if they are not on the path
set -euo pipefail
here="$(dirname "$0")"
kind="$1" in="$2" out="$3"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
if [ "$kind" = macos ]; then tight=0; else tight=1; fi # as macos.c and linux.c have it
"${CC:-cc}" -std=gnu11 -O2 -Wall -Wextra "-DTIGHT=$tight" -o "$work/pack" "$here/pack.c" -lm
case "$kind" in
macos)
    "$work/pack" macos "$in" "$work/payload" "${4:-}"
    printf '\0' > "$work/place"
    cc -target arm64-apple-macosx15.0 -O2 -Wall -Wextra -fno-vectorize -fno-slp-vectorize -fno-unroll-loops -fno-unwind-tables \
        -fno-asynchronous-unwind-tables -fno-stack-protector -fno-builtin \
        -Wl,-dead_strip -Wl,-x -Wl,-no_function_starts -Wl,-no_exported_symbols -Wl,-no_source_version -Wl,-no_adhoc_codesign \
        -Wl,-no_fixup_chains -Wl,-bind_at_load "-Wl,-sectcreate,__TEXT,__payload,$work/place" ${LAUNCHER_FLAGS:-} "$here/macos.c" -o "$work/launcher"
    strip "$work/launcher" 2>/dev/null
    "$work/pack" macos-finish "$work/launcher" "$work/payload"
    ;;
linux-*)
    if [ "$kind" = linux-x86_64 ]; then target=x86_64 emulation=elf_x86_64; else target=aarch64 emulation=aarch64linux; fi
    flags=(-target "$target-unknown-linux-gnu" -O2 -Wall -Wextra -ffreestanding -fno-builtin -fno-stack-protector -fno-vectorize
        -fno-slp-vectorize -fno-unroll-loops -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-pic -fno-pie -c)
    [ "$target" = aarch64 ] && flags+=(-mno-outline-atomics) # those would come from a library
    "$work/pack" linux "$in" "$work/payload"
    printf '.section .payload,"a"\n.globl payload\n.p2align 4\npayload:\n.incbin "%s"\n' "$work/payload" > "$work/payload.S"
    cat > "$work/link.ld" <<'END'
ENTRY(_start)
PHDRS { all PT_LOAD FILEHDR PHDRS FLAGS(5); }
SECTIONS {
  . = 0x400000 + SIZEOF_HEADERS;
  .text : { *(.text*) *(.rodata*) *(.payload) } :all
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.llvm_addrsig) *(.gnu*) }
}
END
    "${CC:-clang}" "${flags[@]}" "$here/linux.c" -o "$work/linux.o"
    "${CC:-clang}" "${flags[@]}" "$work/payload.S" -o "$work/payload.o"
    "${LD_LLD:-ld.lld}" -m "$emulation" -static -nostdlib -T "$work/link.ld" -o "$work/launcher" "$work/linux.o" "$work/payload.o"
    "$work/pack" linux-finish "$work/launcher"
    ;;
*)
    echo "pack.sh: unknown target $kind" >&2
    exit 2
    ;;
esac
chmod 0755 "$work/launcher"
mv "$work/launcher" "$out"
