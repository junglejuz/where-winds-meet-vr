#!/usr/bin/env bash
# Stages a build for the test PC: the DLLs AND the exact source they were built from.
# Rule (sharedtools\source_code.txt on the test PC): a build without its src\ folder is not finished. The container
# this is built in is temporary; D:\vrconversions\WhereWindsMeet\builds\<build id>\ is the durable copy.
#
#   scripts/stage_testbuild.sh <build id> [--no-bundle]
#       <build id>: the name the build is tested under (0.10.43, t281 ...)
#
# Refuses when the working tree is not clean (the zip is made from the commit, so it would not match the DLL).
# Builds from the commit, then writes
#   /mnt/user-data/outputs/stage_<build id>_<commit>/            (a new path per build and commit)
#       dxgi.dll, openxr_loader.dll
#       src/wwmvr_src_<build id>_<commit>.zip                    git archive of HEAD
#       src/wwmvr_history_<build id>_<commit>.bundle             git bundle --all (skip with --no-bundle; the last
#                                                                build of a session must have one)
# Then commit all files to D:\vrconversions\WhereWindsMeet\builds\<build id>\ (src files into its src\), list that
# src\ folder on the PC and compare the sizes printed here. Restore: git clone <bundle> wwmvr.
set -euo pipefail
HERE="$(cd "$(dirname "$0")/.." && pwd)"; cd "$HERE"
id="${1:?usage: stage_testbuild.sh <build id> [--no-bundle]}"; bundle=1; [ "${2:-}" = "--no-bundle" ] && bundle=0
if [ -n "$(git status --porcelain)" ]; then echo "REFUSED: the working tree is not clean - commit first:"; git status --short; exit 1; fi
c=$(git rev-parse --short HEAD)
bash scripts/build_mod.sh >/dev/null
o=/mnt/user-data/outputs/stage_${id}_${c}
mkdir -p "$o/src"
cp dist/mod/dxgi.dll dist/mod/openxr_loader.dll "$o/"
git archive --format=zip -o "$o/src/wwmvr_src_${id}_${c}.zip" HEAD
[ $bundle = 1 ] && git bundle create "$o/src/wwmvr_history_${id}_${c}.bundle" --all 2>/dev/null
echo "build $id, commit $c ($(git log -1 --format=%s | cut -c1-70))"
( cd "$o" && find . -type f -printf '%10s  %p\n' | sort -k2 )
echo "-> D:\\vrconversions\\WhereWindsMeet\\builds\\$id\\  (then list its src\\ and compare these sizes)"
