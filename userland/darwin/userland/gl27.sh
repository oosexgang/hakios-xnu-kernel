#!/bin/bash
# libdarwin-gl.dylib for iOS 26/27, arm64e, into $OBJ (userland/darwin/userland/env.sh): OpenGL ES behind the window server's
# EAGLContext (userland/userland/src/eagl.c), where darwin-gpud's GPU is the phone's own OpenGL ES (gsi/kernel/
# gsi_gles.h): the library under eagl.c is gl_gpud.c, which sends each call to gpud. The window server's libdarwin.dylib
# loads it where the accelerator says DarwinGLES (inject.c, opengl_es()).
# MESA_GL_XML: Khronos' gl.xml, for the table of eagl.c's (userland/userland/mkeagl.py); default: Mesa's, beside the
# repository.
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
O=$OBJ
mkdir -p "$O/gl"
GL_XML=${MESA_GL_XML:-$(ls "$IOS_REPO"/../mesa-*/src/mesa/glapi/glapi/registry/gl.xml 2>/dev/null | sort -V | tail -1)}
[ -f "$GL_XML" ] || { echo "gl27.sh: no gl.xml (MESA_GL_XML=FILE: Khronos' registry)" >&2; exit 1; }
# the functions gl_gpud.c has: what the table passes calls on to
grep -o '^gl[A-Z][A-Za-z0-9]*(' "$US/src/gl_gpud.c" | tr -d '(' | sort -u > "$O/gl/exported-gl.txt"
# (the one-line definitions: "void glName(...) { ... }")
grep -o '^void gl[A-Z][A-Za-z0-9]*(' "$US/src/gl_gpud.c" | sed 's/^void //; s/($//' >> "$O/gl/exported-gl.txt"
sort -u -o "$O/gl/exported-gl.txt" "$O/gl/exported-gl.txt"
(cd "$US" && ./mkeagl.py src/eagl_slots.txt "$GL_XML" "$O/gl/exported-gl.txt" src/eagl.c) > "$O/gl/eagl_gen.h"
$DYN -dynamiclib -install_name /darwin/lib/libdarwin-gl.dylib -I"$O/gl" -I"$US/src" -I"$IOS_REPO/gsi/kernel" \
	-framework CoreFoundation -framework IOKit -framework IOSurface -lobjc -o "$O/libdarwin-gl.dylib" \
	"$US/src/eagl.c" "$US/src/gl_gpud.c"
pac_strip "$O/libdarwin-gl.dylib"
"$LDID" -S "$O/libdarwin-gl.dylib"
echo "  libdarwin-gl.dylib: $(file -b "$O/libdarwin-gl.dylib" | cut -c1-60); $(wc -l < "$O/gl/exported-gl.txt") functions of OpenGL ES"
