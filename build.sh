#!/bin/sh
# Builds everything inside the tonebox-dev container (same toolchain as Tonebox). Optional argument: one target.
cd "$(dirname "$0")"
docker run --rm -u "$(id -u):$(id -g)" -v "$PWD":/src -w /src tonebox-dev sh -c \
  'cmake -S . -B build -G Ninja >/dev/null && cmake --build build ${1:+--target $1} 2>&1 | grep -E "error|FAILED|warning" | head -40; cmake --build build ${1:+--target $1} >/dev/null 2>&1 && echo "build ok"' sh "$1"
