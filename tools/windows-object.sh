#!/usr/bin/env bash
# Blood's compiler runs on Unix. Only the resulting COFF object goes to Windows.
set -euo pipefail
cd "$(dirname "$0")/.."
export PATH="${LLVM_BIN:-/usr/lib/llvm-23/bin}:$HOME/.blood/bin:$PATH"
mkdir -p build
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
blood build --target x86_64-pc-windows-msvc --emit ir -o "$work/ir"
llvm-link "$work"/ir/*.ll -o "$work/app.bc"
opt -internalize-public-api-list=main -passes='internalize,globaldce,default<O1>' "$work/app.bc" -o "$work/app.opt.bc"
llc -O1 -filetype=obj "$work/app.opt.bc" -o build/blood.obj
