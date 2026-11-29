#!/usr/bin/env bash
# Builds the Dai compiler on Linux/macOS. Mirrors build.bat.
set -euo pipefail
cd "$(dirname "$0")"

LLVM_CONFIG="${LLVM_CONFIG:-llvm-config}"
CXX="${CXX:-c++}"

if ! command -v "$LLVM_CONFIG" >/dev/null 2>&1; then
    echo "dai: '$LLVM_CONFIG' not found; set LLVM_CONFIG or install LLVM" >&2
    exit 1
fi

LLVM_CFLAGS="$("$LLVM_CONFIG" --cflags)"
LLVM_LIBS="$("$LLVM_CONFIG" --libs --system-libs --link-shared 2>/dev/null || "$LLVM_CONFIG" --libs --system-libs)"

PLATFORM_LIBS="-lm -lpthread"
STACK_LDFLAGS=""
case "$(uname -s)" in
    Linux*) PLATFORM_LIBS="$PLATFORM_LIBS -ldl"
            # Deep compile-time evaluation needs more than the default 8 MB.
            STACK_LDFLAGS="-Wl,-z,stack-size=33554432" ;;
    Darwin*) STACK_LDFLAGS="-Wl,-stack_size,0x2000000" ;;
esac

mkdir -p build

# shellcheck disable=SC2086
$CXX -std=c++17 -O2 -Wall -Wextra -Isrc $LLVM_CFLAGS src/*.cpp -o build/dai $LLVM_LIBS $PLATFORM_LIBS $STACK_LDFLAGS

# The runtime object is linked into the user executables that "dai" builds by default.
$CXX -std=c++17 -O2 -DDAI_RUNTIME_OBJECT -Isrc -c src/runtime.cpp -o build/runtime.o

echo "built build/dai"
