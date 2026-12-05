#!/bin/bash
# Cross-builds WWM VR (clang-cl + lld-link, MSVC STL + Windows SDK from toolchain64bit.zip via /home/claude/tc/build.sh).
#   dist/d3d11/d3d11.dll  loader as d3d11 proxy     dist/dxgi/dxgi.dll  loader as dxgi proxy
set -e
cd "$(dirname "$0")/.."
B=/home/claude/tc/build.sh
WARN="-Wno-unused-function -Wno-missing-field-initializers -Wno-unknown-pragmas -Wno-sign-compare -Wno-unused-variable \
 -Wno-unused-command-line-argument -Wno-unused-parameter -Wno-microsoft-cast"
CF="/O2 /Zi /W3 /EHsc -D_CRT_SECURE_NO_WARNINGS -DWIN32_LEAN_AND_MEAN -DNOMINMAX -DUNICODE -D_UNICODE $WARN"
for dll in d3d11 dxgi; do
  D=$(echo $dll | tr a-z A-Z)
  mkdir -p build/$dll dist/$dll
  $B x64 dist/$dll/$dll.dll $CF /LD -DPROXY_$D /Fobuild/$dll/ /Fdbuild/$dll/vc.pdb \
     src/loader/loader.cpp gen/${dll}_thunks.cpp src/common/log.cpp src/common/config.cpp \
     /link /DEF:gen/$dll.def /DEBUG /PDB:dist/$dll/$dll.pdb user32.lib kernel32.lib psapi.lib
  rm -f dist/$dll/$dll.lib dist/$dll/$dll.exp
done
ls -la dist/*
