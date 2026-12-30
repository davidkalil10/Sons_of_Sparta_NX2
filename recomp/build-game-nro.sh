#!/usr/bin/env bash
# Builds a standalone AOT game.nro from your own decrypted CUSA57767/eboot.bin.
#   DEVKITPRO=/opt/devkitpro bash recomp/build-game-nro.sh /path/to/CUSA57767/eboot.bin [OUT.nro] [FUNCTIONS.txt]
# Copy the resulting game.nro to sdmc:/switch/sons-of-sparta-nx2/game.nro on your Switch 2.
# Everything under build/recomp-sos is derived from your game: keep it to yourself.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(dirname "$here")
[[ $# -ge 1 && $# -le 3 ]] || { sed -n '2,5p' "$0" | sed 's/^# \{0,1\}//'; exit 1; }
EBOOT=$1
OUT=${2:-$root/build/recomp-sos/game.nro}
FUNC_LIST=${3:-}

: "${DEVKITPRO:=/opt/devkitpro}"
if [[ -x "$DEVKITPRO/devkitA64/bin/aarch64-none-elf-gcc" ]]; then
    BIN=$DEVKITPRO/devkitA64/bin/aarch64-none-elf-
elif command -v aarch64-none-elf-gcc >/dev/null 2>&1; then
    BIN=aarch64-none-elf-
elif command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    BIN=aarch64-linux-gnu-
else
    echo "Missing aarch64-none-elf-gcc (devkitA64) or aarch64-linux-gnu-gcc" >&2
    exit 1
fi
GCC=${BIN}gcc
LD=${BIN}ld
NM=${BIN}nm
if [[ -x "$DEVKITPRO/tools/bin/elf2nro" ]]; then
    ELF2NRO=$DEVKITPRO/tools/bin/elf2nro
elif command -v elf2nro >/dev/null 2>&1; then
    ELF2NRO=$(command -v elf2nro)
else
    echo "Missing elf2nro (install switch-tools or build switchbrew/switch-tools)" >&2
    exit 1
fi

W=${WORK_DIR:-$root/build/recomp-sos}
T=$here/bloodborne-recomp/tools/recomp
P=$here/passes
Z=$root/third_party/zydis
BBCPU=$root/runner/bbcpu/src
CC=${CC:-cc}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 6)}
syslibs=()
[[ $(uname -s) == Darwin ]] || syslibs=(-lm -lpthread -ldl -latomic)

mkdir -p "$W/host/zydis" "$W/host/bbcpu" "$W/game" "$W/gen" "$W/obj"

if [[ ! -x "$W/host/bbrecomp" || ! -x "$W/host/scan" ]]; then
    echo "1/5 Building host bbrecomp + scan"
    inc=(-I"$Z/include" -I"$Z/dependencies/zycore/include" -I"$Z/src" -I"$BBCPU" -D_GNU_SOURCE -DBB_HAVE_BBCPU=1 -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD)
    H=$W/host
    for f in "$Z"/src/*.c; do
        "$CC" -O2 -w -std=gnu11 "${inc[@]}" -c "$f" -o "$H/zydis/zydis-$(basename "${f%.c}").o"
    done
    for f in "$Z"/dependencies/zycore/src/*.c "$Z"/dependencies/zycore/src/API/*.c; do
        "$CC" -O2 -w -std=gnu11 "${inc[@]}" -c "$f" -o "$H/zydis/zycore-$(basename "${f%.c}").o"
    done
    ar rcs "$H/libzydis.a" "$H"/zydis/*.o
    for f in "$BBCPU"/cpu/*.c "$BBCPU"/cpu/hostcall.S; do
        [[ $(basename "$f") != store_stubs.c ]] || continue
        "$CC" -O2 -w -std=gnu11 "${inc[@]}" -c "$f" -o "$H/bbcpu/$(basename "$f").o"
    done
    ar rcs "$H/libbbcpu.a" "$H"/bbcpu/*.o
    printf 'void bbcpu_fatal_leave(void) {}\n' > "$H/stubs.c"
    "$CC" -O1 -w -std=gnu11 "${inc[@]}" "$T/bbrecomp.c" "$H/stubs.c" "$H/libbbcpu.a" "$H/libzydis.a" \
        ${syslibs[@]+"${syslibs[@]}"} -o "$H/bbrecomp"
    "$CC" -O2 -w "${inc[@]}" "$T/scan.c" "$H/libzydis.a" ${syslibs[@]+"${syslibs[@]}"} -o "$H/scan"
else
    echo "1/5 Host bbrecomp + scan already built"
fi

echo "2/5 Scanning eboot.bin"
G=$W/game
python3 -I "$T/ps4elf.py" "$EBOOT" "$G/eboot.elf"
python3 -I "$T/pointers.py" "$EBOOT" "$G/pointers.txt"
"$W/host/scan" "$G/eboot.elf" "$G" "$G/pointers.txt" > "$G/scan.log"
python3 -I "$T/imports.py" "$EBOOT" "$G" > "$G/imports.log"

if [[ -z $FUNC_LIST ]]; then
    FUNC_LIST=$G/all-functions.txt
    awk '$1 ~ /^0x/ { print $1 }' "$G/functions.tsv" > "$FUNC_LIST"
fi
echo "    $(wc -l < "$FUNC_LIST") functions queued for AOT recompilation"

echo "3/5 Recompiling functions to C + running generic ARM64/NEON passes"
GEN=$W/gen
rm -f "$GEN"/recomp*.c
BB_JIT=0 "$W/host/bbrecomp" "$G/eboot.elf" "$G/functions.tsv" "$GEN/recomp.c" "@$FUNC_LIST" > "$W/bbrecomp.log"
python3 -I "$P/vector-types.py" "$GEN"
python3 -I "$P/vector-halves.py" "$GEN"
python3 -I "$P/vector-pack.py" "$GEN"
python3 -I "$P/stack-frames.py" "$GEN"
python3 -I "$P/indirect-calls.py" "$GEN"
python3 -I "$P/import-calls.py" "$GEN"
python3 -I "$P/abi-scratch.py" "$GEN"

echo "4/5 Cross-compiling C to ARM64 PIC objects ($JOBS parallel jobs)"
OBJ=$W/obj
rm -f "$OBJ"/*.o
# Note: -fPIC and NO -DBB_RECOMP_STORE_STUBS so all runtime calls/globals resolve cleanly via GOT/PLT.
# Also -fno-plt is omitted so external calls use standard .plt / R_AARCH64_JUMP_SLOT.
FLAGS="-mcpu=cortex-a78c+crypto -fPIC -O2 -g0 -std=gnu11 -ffp-contract=off -fno-strict-aliasing
 -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -fno-stack-protector -fomit-frame-pointer -fno-asynchronous-unwind-tables
 -fvisibility=hidden -w -D__SWITCH__ -D__SWITCH2__ -DZYAN_NO_LIBC=1 -DBB_RECOMP_INLINE_FLAGS -DBB_RECOMP_INLINE_LOADS
 -DBB_RECOMP_VECTOR_TYPES -DBB_RECOMP_STACK_FAST -DBB_RECOMP_VECTOR_RELAXED
 -DBB_RECOMP_VECTOR_HALVES -DBB_RECOMP_HIDDEN -DZYDIS_STATIC_BUILD"

compile_one() {
    local obj=$OBJ/$(basename "${1%.c}").o
    # shellcheck disable=SC2086
    "$GCC" $FLAGS -I"$Z/include" -I"$Z/dependencies/zycore/include" -I"$BBCPU" -c "$1" -o "$obj" || { echo "failed: $1" >&2; return 1; }
}
export -f compile_one
export GCC FLAGS OBJ Z BBCPU
ls "$GEN"/recomp*.c | xargs -P "$JOBS" -I{} bash -c 'compile_one "$1"' _ {}
"$GCC" -fPIC -c "$here/game_nro/start.s" -o "$OBJ/start.o"

echo "5/5 Linking standalone game.nro"
"$LD" -shared -Bsymbolic -T "$here/game_nro/game.ld" -z now -z text --build-id=sha1 --hash-style=sysv \
    -u bb_recomp_init -o "$W/game.elf" "$OBJ/start.o" "$OBJ"/recomp*.o
echo "    Undefined dynamic symbols required from sons-of-sparta-nx2.nro:"
"$NM" -u -D "$W/game.elf" | awk '{print "      " $NF}' | sort -u
mkdir -p "$(dirname "$OUT")"
"$ELF2NRO" "$W/game.elf" "$OUT"
ls -lh "$OUT"
