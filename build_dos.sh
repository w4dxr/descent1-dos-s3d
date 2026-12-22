#!/usr/bin/env bash
set -e

source ~/openwatcom/owenv.sh
ROOT="$(pwd)"
CFLAGS="-zp1 -wcd=123 -zq -bt=dos -mf -3r -ox -dNETWORK -dRELEASE -dNDEBUG -i=$ROOT/includes -i=$ROOT/lib -i=."
AFLAGS="-q -omf -3 -I$ROOT/includes -I$ROOT/lib -I."

build_lib() {
    local dir="$1"
    local lib="$2"
    shift 2
    echo "=== Building $lib ($dir) ==="
    pushd "$ROOT/$dir" > /dev/null
    local objs=()
    for name in "$@"; do
        if [[ -f "${name}.c" ]]; then
            wcc386 $CFLAGS -fo="${name}.obj" "${name}.c"
        elif [[ -f "${name}.asm" ]]; then
            uasm $AFLAGS -Fo="${name}.obj" "${name}.asm"
        else
            echo "ERROR: Missing source for $dir/$name"
            exit 1
        fi
        objs+=("+${name}.obj")
    done
    rm -f "$ROOT/lib/$lib"
    wlib -q -b -c "$ROOT/lib/$lib" "${objs[@]}"
    popd > /dev/null
}

build_lib misc   misc.lib   parsarg error
build_lib fix    fix.lib    fix
build_lib cfile  cfile.lib  cfile
build_lib 2d     gr.lib     linear vesa vbe2 modex canvas bitmap gr font bitblt scanline pixel poly disc rect box gpixel palette line lbitblt scale scalea circle ibitblt rle pcx
build_lib bios   io.lib     key joy mouse timer mono joyc dpmi ipx
build_lib iff    iff.lib    iff
build_lib div    div0.lib   div0
build_lib mem    mem.lib    mem
build_lib vecmat vecmat.lib vecmat
build_lib 3d     3d.lib     globvars setup matrix points draw clipper horizon instance rod interp
build_lib texmap texmap.lib ntmap tmapflat tmap_per tmap_lin tmap_ll tmap_flt tmapfade tmap_fl1 scanline
build_lib ui     ui.lib     ui mouse window uidraw button gadget listbox message popup scroll radio checkbox inputbox userbox menu harderr file keytrap icon keypress menubar keypad

echo "=== All 12 core libraries built cleanly! ==="
ls -lh "$ROOT/lib/"*.lib
