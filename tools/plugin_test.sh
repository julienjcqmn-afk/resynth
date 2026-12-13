#!/bin/sh
# Runs the plug-in smoke test in the tonebox-dev container with a virtual screen.
#   tools/plugin_test.sh /abs/path/sample.wav [/abs/out/dir/window.png]
cd "$(dirname "$0")/.."
S=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
OUT=${2:+$(cd "$(dirname "$2")" && pwd)}
docker run --rm -u "$(id -u):$(id -g)" -e HOME=/tmp -v "$PWD":/src -v "$(dirname "$S")":/in:ro ${OUT:+-v "$OUT":/out} -w /tmp tonebox-dev sh -c \
  "Xvfb :99 -screen 0 1280x900x24 >/dev/null 2>&1 & sleep 1; DISPLAY=:99 /src/build/resynth_plugin_test_artefacts/Release/resynth_plugin_test \"/in/$(basename "$S")\" ${2:+/out/$(basename "$2")}"
