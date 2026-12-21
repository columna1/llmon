#!/usr/bin/env bash
# Package the Windows build into a folder and zip that runs on a PC without MSYS2:
#   OUT/run.cmd, launcher.py and the other Python files, README.md
#   OUT/build/llmon.exe and every DLL it needs (found by walking PE imports)
#
# Usage: tools/package-windows.sh [DLL_DIR...]
#   DLL_DIRs are searched for the DLLs (default: $MSYSTEM_PREFIX/bin in an MSYS2 shell).
#   Cross-compiling: pass the sysroot's ucrt64/bin and the toolchain's runtime DLL folder.
# Environment: OBJDUMP (default objdump; llvm-objdump works), OUT (default dist/llmon-windows).
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."

OBJDUMP=${OBJDUMP:-objdump}
OUT=${OUT:-dist/llmon-windows}
dirs=("$@")
if ((${#dirs[@]} == 0)); then
    [[ -n ${MSYSTEM_PREFIX:-} ]] || { echo "Give the folders to take DLLs from (or run in an MSYS2 shell)." >&2; exit 1; }
    dirs=("$MSYSTEM_PREFIX/bin")
fi
[[ -f build/llmon.exe ]] || { echo "build/llmon.exe is missing: build it first." >&2; exit 1; }

rm -rf -- "$OUT"
mkdir -p -- "$OUT/build"
cp build/llmon.exe "$OUT/build/"
cp run.cmd launcher.py ms2130_settings.py ms2130_edid.py kvm_agent.py README.md "$OUT/"

find_dll() { # case-insensitive lookup in the search folders
    local d f
    for d in "${dirs[@]}"; do
        f=$(find "$d" -maxdepth 1 -iname "$1" -print -quit 2>/dev/null)
        [[ -n $f ]] && { echo "$f"; return 0; }
    done
    return 0 # not found: a Windows system DLL
}

declare -A seen=()
todo=("$OUT/build/llmon.exe")
while ((${#todo[@]})); do
    file=${todo[0]}
    todo=("${todo[@]:1}")
    imports=$("$OBJDUMP" -p "$file" | awk '/DLL Name:/ {print $3}')
    # sdl2-compat (MSYS2's SDL2 package) loads SDL3.dll at run time; it is not an import.
    [[ ${file,,} == */sdl2.dll ]] && imports+=$'\nSDL3.dll'
    for dll in $imports; do
        key=${dll,,}
        [[ -n ${seen[$key]:-} ]] && continue
        seen[$key]=1
        path=$(find_dll "$dll")
        [[ -z $path ]] && continue # a Windows system DLL
        cp "$path" "$OUT/build/"
        todo+=("$path")
    done
done

zip=$OUT.zip
rm -f -- "$zip"
(cd -- "$(dirname -- "$OUT")" && python3 -m zipfile -c "$(basename -- "$zip")" "$(basename -- "$OUT")")
echo "$OUT: llmon.exe and $(($(ls "$OUT/build" | wc -l) - 1)) DLLs; zipped to $zip"
