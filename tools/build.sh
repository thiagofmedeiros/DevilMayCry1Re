#!/usr/bin/env bash
# Compiles what changed (everything the first time) in out/, as many files at once as cores and memory allow.
# usage: tools/build.sh [target]
cd "$(dirname "$0")/.."
CM="$(command -v cmake || true)"
if [ -z "$CM" ] || ! "$CM" --version >/dev/null 2>&1; then
  VSWHERE="$(cygpath -u "${PROGRAMFILES:-C:/Program Files} (x86)")/Microsoft Visual Studio/Installer/vswhere.exe"
  VS="$(cygpath -u "$("$VSWHERE" -latest -property installationPath | tr -d '\r')")"
  CM="$VS/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
fi
CORES=$(nproc)
FREE_MB=$(( $(awk '/MemFree|MemAvailable/ {print $2}' /proc/meminfo | sort -n | tail -1) / 1024 ))
JOBS=$(( FREE_MB / 900 )); [ $JOBS -lt 2 ] && JOBS=2; [ $JOBS -gt $CORES ] && JOBS=$CORES
echo "$JOBS compilers at once ($CORES threads, $FREE_MB MB free)"
S=$(date +%s)
"$CM" --build out --config Release ${1:+--target "$1"} -- -m:4 -nologo -v:minimal -p:CL_MPCount=$JOBS > out/build.log 2>&1; R=$?
echo "build $R in $(( $(date +%s)-S )) s"; grep -E ": (fatal )?error " out/build.log | sort -u | head -8
exit $R
