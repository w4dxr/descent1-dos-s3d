#!/usr/bin/env bash
set -e

source ~/openwatcom/owenv.sh
ROOT="$(pwd)"
STUB="${1:-$ROOT/descentr.cw.exe}"
CWSTUB="/home/jh/openwatcom/binw/cwstub.exe"

MAIN_NAMES=(
    inferno game gauges mglobal
    scores object laser physics bm
    menu gamesave switch effects texmerge polyobj
    gamemine fireball ai aipath hostage
    powerup fuelcen digi sb_digi render hash piggy args
    gameseg wall collide lighting
    robot morph vclip weapon fvi newdemo titles
    vfx gameseq controls automap text
    network newmenu netmisc victor
    gamefont joydefs hud playsave
    endlevel terrain kconfig modem
    multi cntrlcen credits config soscodec kmatrix
    paging mission iglasses songs bmread state multibot nocomlib slew dumpmine link_stubs
)

LNK_FILE="/tmp/descentr_cw.lnk"
{
    echo "system dos4g"
    echo "option stub=$CWSTUB"
    echo "option stack=50k"
    echo "name $STUB"
    for name in "${MAIN_NAMES[@]}"; do
        echo "file $ROOT/main/${name}.obj"
    done
    echo "library $ROOT/lib/3d.lib,$ROOT/lib/gr.lib,$ROOT/lib/fix.lib,$ROOT/lib/io.lib,$ROOT/lib/iff.lib,$ROOT/lib/vecmat.lib,$ROOT/lib/cfile.lib,$ROOT/lib/mem.lib,$ROOT/lib/ui.lib,$ROOT/lib/div0.lib,$ROOT/lib/misc.lib,$ROOT/lib/texmap.lib"
} > "$LNK_FILE"

wlink @"$LNK_FILE"
ls -lh "$STUB" "$ROOT/descentr.exe" "$ROOT/descentr.dos4g.bak"
