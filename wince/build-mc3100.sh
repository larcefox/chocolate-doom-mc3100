#!/usr/bin/env bash
set -euo pipefail

root=$(cd -- "$(dirname -- "$0")/.." && pwd)
deps=$(cd -- "${1:?Pass the directory containing the SDL source releases and the WinCE CAB extraction}" && pwd)
out=${2:-"$root/build/mc3100"}
toolchain=${CEGCC_ROOT:-"$HOME/.local/opt/mingw32ce-0.59.1"}
compat=${CEGCC_COMPAT_LIBDIR:-"$HOME/.local/opt/cegcc-compat/usr/lib"}
export LD_LIBRARY_PATH="$compat${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
cc="$toolchain/bin/arm-mingw32ce-gcc"
dlltool="$toolchain/bin/arm-mingw32ce-dlltool"

mkdir -p "$out/obj"
out=$(cd -- "$out" && pwd)
trap 'rm -f "$out/obj"/*.def' EXIT
install -m 644 "$deps/cab/00000SDL.002" "$out/SDL.dll"
install -m 644 "$deps/cab/SDLmixer.005" "$out/SDL_mixer.dll"
install -m 644 "$deps/cab/libSDLne.001" "$out/libSDL_net-1-2-0.dll"

for dll in SDL SDL_mixer libSDL_net-1-2-0; do
    { printf 'EXPORTS\n'; llvm-objdump -p "$out/$dll.dll" |
        awk '/^Export Table:/{ exports=1 } exports && $2 ~ /^0x[0-9a-f]+$/ && $3 ~ /^[A-Za-z_]/ {print $3}'; } > "$out/obj/$dll.def"
    "$dlltool" -d "$out/obj/$dll.def" -D "$dll.dll" -l "$out/obj/$dll.a"
done

cat > "$out/obj/config.h" <<'CONFIG'
#define PACKAGE_NAME "Chocolate Doom"
#define PACKAGE_STRING "Chocolate Doom 1.3.0"
#define PACKAGE_TARNAME "chocolate-doom"
#define PACKAGE_VERSION "1.3.0"
#define VERSION "1.3.0"
CONFIG

cd -- "$root"
mapfile -t doom_sources < <(awk '
    /^((MAIN|FEATURE_[A-Z_]+)_SOURCE_FILES)[[:space:]]*=/ { sources=1; next }
    sources && NF == 0 { sources=0 }
    sources && $1 ~ /\.c$/ { print "src/" $1 }
' src/Makefile.am | sort -u)
mapfile -t library_sources < <(
    awk '$1 ~ /\.c$/ { print "textscreen/" $1 }' textscreen/Makefile.am
    awk '$1 ~ /\.c$/ { print "pcsound/" $1 }' pcsound/Makefile.am
)
common_flags=(
    -O2 -std=gnu99 -march=armv4t -marm -D_WIN32_WCE=0x0500
    -DUNICODE -D_UNICODE -DHAVE_LIBC -DMC3100_CONTROLS -I"$out/obj" -Isrc -Iwince
    -Ipcsound -Itextscreen -I"$deps/SDL-1.2.15/include"
    -I"$deps/SDL_mixer-1.2.12" -I"$deps/SDL_net-1.2.8"
)
sources=(
    "${doom_sources[@]}" "${library_sources[@]}"
    wince/env.c wince/errno.c wince/fileops.c wince/mc3100_controls.c
    "$deps/SDL-1.2.15/src/main/win32/SDL_win32_main.c"
)
objects=()
for source in "${sources[@]}"; do
    object="$out/obj/${source##*/}.o"
    "$cc" "${common_flags[@]}" -c "$source" -o "$object"
    objects+=("$object")
done
"$cc" -mwindows -march=armv4t -marm -Wl,--stack,1048576 \
    "${objects[@]}" "$out/obj/"{SDL_mixer,libSDL_net-1-2-0,SDL}.a \
    -lcoredll -o "$out/Doom.exe"
