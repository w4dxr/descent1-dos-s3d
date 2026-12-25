#!/usr/bin/env bash
export PATH="$PATH:/home/jh/openwatcom/binw"

USE_CW=1
EXTRA_ARGS=()
for arg in "$@"; do
    case "$arg" in
        --no-cw) USE_CW=0 ;;
        *) EXTRA_ARGS+=("$arg") ;;
    esac
done

set -e

source ~/openwatcom/owenv.sh
ROOT="$(pwd)"
CFLAGS="-zp1 -zq -wcd=123 -wcd=107 -wcd=131 -bt=dos -mf -3r -ox -dNETWORK -dRELEASE -dNDEBUG -i=$ROOT/includes -i=$ROOT/lib -i=."
AFLAGS="-q -omf -3 -I$ROOT/includes -I$ROOT/lib -I."

MAIN_NAMES=(
    inferno game gauges mglobal
    scores object laser physics bm
    menu gamesave switch effects texmerge polyobj
    gamemine fireball ai aipath hostage
    powerup fuelcen digi sb_digi hmp_midi s3d_rend render hash piggy args
    gameseg wall collide lighting
    robot morph vclip weapon fvi newdemo titles
    vfx gameseq controls automap text
    network newmenu netmisc victor
    gamefont joydefs hud playsave
    endlevel terrain kconfig modem
    multi cntrlcen credits config soscodec kmatrix
    paging mission iglasses songs bmread state multibot nocomlib slew dumpmine link_stubs
)

LIBS=(
    "$ROOT/lib/3d.lib"
    "$ROOT/lib/gr.lib"
    "$ROOT/lib/fix.lib"
    "$ROOT/lib/io.lib"
    "$ROOT/lib/iff.lib"
    "$ROOT/lib/vecmat.lib"
    "$ROOT/lib/cfile.lib"
    "$ROOT/lib/mem.lib"
    "$ROOT/lib/ui.lib"
    "$ROOT/lib/div0.lib"
    "$ROOT/lib/div0.lib"
    "$ROOT/lib/misc.lib"
    "$ROOT/lib/texmap.lib" "$ROOT/lib/s3dtkwrr.lib"
)

pushd "$ROOT/main" > /dev/null

OBJS=()
echo "=== Compiling main/ ==="
for name in "${MAIN_NAMES[@]}"; do
    obj="${name}.obj"
    if [[ -f "${name}.c" ]]; then
        if [[ ! -f "$obj" || "${name}.c" -nt "$obj" ]]; then
            echo "  CC  ${name}.c"
            wcc386 $CFLAGS -fo="$obj" "${name}.c"
        fi
    elif [[ -f "${name}.asm" ]]; then
        if [[ ! -f "$obj" || "${name}.asm" -nt "$obj" ]]; then
            echo "  ASM ${name}.asm"
            uasm $AFLAGS -Fo="$obj" "${name}.asm"
        fi
    else
        echo "ERROR: Missing source for main/$name"
        exit 1
    fi
    OBJS+=("$obj")
done

echo "=== Linking descentr.exe ==="
if [ "$USE_CW" -eq 1 ] && [ -x ./link_cw.sh ]; then
    ./link_cw.sh "$PWD/descentr.exe"
else
    wcl386 -l=causeway -fe=descentr.exe "${OBJS[@]}" "${LIBS[@]}"
fi

popd > /dev/null
ls -lh "$ROOT/descentr.exe"

# === AUTO_MOPY_FLOPPY ===
XFER_IMG="/home/jh/descent_xfer.img"
if [ -f "main/descentr.exe" ]; then
    cp -f main/descentr.exe ./descentr.exe
fi
if [ -f "descentr.exe" ] && [ -f "$XFER_IMG" ] && command -v mcopy >/dev/null 2>&1; then
    echo "=== Updating $XFER_IMG ==="
    if [ -f "test_s3d.bat" ]; then
        mcopy -o -i "$XFER_IMG" descentr.exe test_s3d.bat ::/
    else
        mcopy -o -i "$XFER_IMG" descentr.exe ::/
    fi
    mdir -i "$XFER_IMG" ::/
fi
