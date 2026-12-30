#!/bin/sh
# Needs mingw-w64 (x86_64-w64-mingw32-gcc). "build.sh dev" adds the test harness.
cd "$(dirname "$0")" && mkdir -p out && x86_64-w64-mingw32-gcc -O2 -s -shared -static -Wall -Wno-unused-parameter ${1:+-DDEV} \
  -o out/d3d12${1:+-$1}.dll ts3_msaa.c d3d12.def -ldxguid && ls -l out
