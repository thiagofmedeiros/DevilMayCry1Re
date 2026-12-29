#!/usr/bin/env bash
# Full pipeline: extract ISO -> analyze -> recompile -> build dmc1_recomp.exe
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"; cd "$ROOT"
ISO="$1"
if [ ! -f extracted/SLUS_202.16 ] && [ -z "$ISO" ]; then echo "usage: tools/build_all.sh <path to SLUS-20216 .iso>"; exit 1; fi
# CMake: from PATH, else the copy bundled with Visual Studio (found with vswhere)
CM="$(command -v cmake || true)"
if [ -z "$CM" ] || ! "$CM" --version >/dev/null 2>&1; then
  VSWHERE="$(cygpath -u "${PROGRAMFILES:-C:/Program Files} (x86)")/Microsoft Visual Studio/Installer/vswhere.exe"
  VS="$(cygpath -u "$("$VSWHERE" -latest -property installationPath | tr -d '')")"
  CM="$VS/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
fi
[ -f extracted/SLUS_202.16 ] || python tools/iso_extract.py "$ISO" extracted
B=third_party/PS2Recomp/out/build
[ -x $B/ps2xRecomp/Release/ps2_recomp.exe ] || { "$CM" -S third_party/PS2Recomp -B $B -G "Visual Studio 17 2022" -A x64; "$CM" --build $B --config Release --target ps2_recomp ps2_analyzer --parallel; }
[ -f recomp/analyzed.toml ] || { $B/ps2xAnalyzer/Release/ps2_analyzer.exe extracted/SLUS_202.16 recomp/analyzed.toml; sed -i 's#^output = .*#output = "recomp/gen/"#' recomp/analyzed.toml; }
if [ ! -f recomp/gen/register_functions.cpp ]; then
  $B/ps2xRecomp/Release/ps2_recomp.exe recomp/analyzed.toml
  # VU0 MAC flags for the three functions that read them; the translator does not produce them
  (cd recomp/gen && sed -i 's/\r$//' capVu0Compare_0x19fd60.cpp atari_check_4*.cpp && patch -p1 --binary < ../gen_local.patch)
  python tools/check_generated.py | tail -1  # must be 0 differences
fi
ARGS=""; for s in $B/_deps/*-src; do n=$(basename $s -src); ARGS="$ARGS -DFETCHCONTENT_SOURCE_DIR_${n^^}=$(cd $s; pwd -W)"; done
"$CM" -S . -B out -G "Visual Studio 17 2022" -A x64 $ARGS
tools/build.sh dmc1_recomp
echo "Built: build/Release/dmc1_recomp.exe  -> run: python launcher/launcher.py"
