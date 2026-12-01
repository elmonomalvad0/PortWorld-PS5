#!/usr/bin/env bash
# Fase 4: enlaza el título de MKW para la PS5 con los objetos de port/tools/build/build.py --target ps5.
#
#   ps5/toolchain/run.sh bash /work/ps5/toolchain/link_title.sh     (desde el Mac)
#
# La receta (GPL-3): el CRT de PS5_Vulkan, su receta de RADV
# (tools/radv-link.sh: la capa de plataforma, los envoltorios de memoria e hilos, los nombres de libc ligados a ps5_*), los
# stubs de AGC, las bibliotecas del SDK con --as-needed, y una segunda pasada que liga a 0 las referencias débiles que nadie
# define (lld 18 las deja en la tabla dinámica y la herramienta de PS5_Vulkan las toma por importaciones).
# Las tablas de funciones del anfitrión del runtime (secciones mkw_ovr, mkw_obs, mkw_fns de HOST_OVERRIDE, HOST_OBSERVER y
# HOST_FUNCTION, core/base/host.h) solo se alcanzan por __start_/__stop_: con --gc-sections y el valor por defecto de lld el
# enlace las tiraba enteras sin avisar (comprobado con llvm-objdump -h: 0 secciones mkw_* en mkw.elf). -z nostart-stop-gc y
# mkw-sections.ld (KEEP, dentro del segmento de datos tras .data) las conservan donde el conversor de PS5_Vulkan las acepta.
# Mientras falten la capa de plataforma y las piezas de SDL (docs/FASE4_DISENO.md, pasos 2 y 3), el enlace falla: el guion
# deja la lista de símbolos sin definir, agrupada, en $out/undefined.txt, que es la lista de trabajo de esos pasos.
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
TC=${TC:-/tc}
sdk=$TC/deps/ps5-payload-sdk vulkan=$TC/projects/PS5_Vulkan deps=$TC/mkw/deps
obj=${OBJ:-/work/port/build/obj-ps5} out=${OUT:-/work/port/build/ps5}
archive=${RADV_ARCHIVE:-$vulkan/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a}
export PS5_PAYLOAD_SDK=$sdk PS5_CLANG=${PS5_CLANG:-$(command -v clang-18 || command -v clang)}
for f in "$obj/objects.txt" "$archive" "$sdk/bin/prospero-lld" "$vulkan/tools/radv-link.sh" "$vulkan/build/host/ps5-native-tool" \
        "$deps/lib/libzstd.a" "$deps/lib/libopus.a" "$deps/lib/libvpx.a"; do
    [[ -e $f ]] || { echo "falta: $f" >&2; exit 2; }
done
mkdir -p "$out/obj" "$out/stubs"
cc() { sh "$vulkan/tooling/prospero-clang18" "$@"; }
native=$vulkan/tooling/native
cc -std=c++20 -O2 -fno-exceptions -fno-rtti -c "$native/app_crt.cpp" -o "$out/obj/app_crt.o"
stub() {   # RADV llama a AGC, del que el SDK no trae stubs: estos nombran sus importaciones
    cc -std=c11 -O2 -fPIC -c "$vulkan/$2" -o "$out/obj/$1_stub.o"
    "$sdk/bin/prospero-lld" --shared -soname "$1.prx" -o "$out/stubs/$1.so" "$out/obj/$1_stub.o"
}
stub libSceAgc vendor/ps5/sdk/stubs/agc_canary_link_stub.c
stub libSceAgcDriver vendor/ps5/sdk/stubs/agc_driver_canary_link_stub.c
# shellcheck source=/dev/null
source "$vulkan/tools/radv-link.sh"
radv_link_recipe "$vulkan" "$sdk" "$archive" || exit 2

link() {
    "$sdk/bin/prospero-lld" "${radv_linker_script[@]}" -T /work/ps5/toolchain/mkw-sections.ld --eh-frame-hdr "${radv_link_flags[@]}" --wrap=ps5p_allocate_direct --wrap=radv_ps5_memory_alloc --wrap=radv_ps5_memory_free --wrap=ps5_heap_malloc --wrap=ps5_heap_calloc --wrap=ps5_heap_realloc --wrap=ps5_heap_memalign --wrap=ps5_heap_free "$@" \
        --version-script "$native/app-symbols.map" --exclude-libs=ALL --gc-sections -z nostart-stop-gc --error-limit=0 \
        -e _start -Map="$out/mkw.map" -o "$out/mkw.elf" \
        "$out/obj/app_crt.o" @"$obj/objects.txt" \
        "$deps/lib/libvpx.a" "$deps/lib/libopus.a" "$deps/lib/libzstd.a" \
        "$out/stubs/libSceAgc.so" "$out/stubs/libSceAgcDriver.so" \
        "${radv_link_inputs[@]}" \
        --as-needed "$sdk"/target/lib/*.so
}
start=$SECONDS
if ! link > "$out/link.log" 2>&1; then
    # «undefined symbol: X» y debajo «>>> referenced by fichero.o:(función)»: símbolo, cuántas referencias, primer objeto
    awk '/undefined symbol: /{ if (s) print s "\t" n "\t" f; s=$NF; n=0; f="" }
         /referenced by/ && s { n++; if (f == "") { f=$4; sub(/.*\/obj-ps5\//, "", f) } }
         END { if (s) print s "\t" n "\t" f }' "$out/link.log" | sort > "$out/undefined.txt"
    echo "enlace: $(wc -l < "$out/undefined.txt") símbolos sin definir (lista: $out/undefined.txt; log: $out/link.log)"
    grep -v "undefined symbol\|>>>" "$out/link.log" | grep -m5 "error:" || true
    exit 1
fi
# Las referencias débiles que nada exporta, a 0, y otra pasada
for library in "$sdk"/target/lib/*.so "$out/stubs/libSceAgc.so" "$out/stubs/libSceAgcDriver.so"; do
    case ${library##*/} in libkernel_sys.so | libScePosixForWebKit.so) continue ;; esac
    "$sdk/bin/llvm-nm" -D --defined-only "$library" 2> /dev/null | awk '{ print $NF }'
done | sort -u > "$out/exported.txt"
"$sdk/bin/llvm-nm" -D --undefined-only "$out/mkw.elf" | awk '$1 == "w" || $1 == "v" { sub(/@.*/, "", $2); print $2 }' |
    sort -u | comm -23 - "$out/exported.txt" | sed 's/.*/--defsym=&=0/' > "$out/weak.rsp"
[[ ! -s $out/weak.rsp ]] || link @"$out/weak.rsp" > "$out/link.log" 2>&1
null_imports=$(comm -23 <("$sdk/bin/llvm-nm" -D --undefined-only "$out/mkw.elf" | awk '$1 == "U" { sub(/@.*/, "", $2); print $2 }' |
    sort -u) "$out/exported.txt")
[[ -z $null_imports ]] || { echo "importaciones que ningún módulo de un título exporta: ${null_imports//$'\n'/ }" >&2; exit 1; }
# Las tablas de funciones del anfitrión, en el ejecutable y no vacías (el runtime las declara débiles: perdidas, el título
# arrancaría sin ninguna sustitución y sin error)
for section in mkw_ovr mkw_obs mkw_fns; do
    llvm-objdump-18 -h "$out/mkw.elf" 2> /dev/null | awk -v s="$section" '$2 == s && $3 !~ /^0+$/ { f = 1 } END { exit !f }' ||
        { echo "falta la sección $section (o está vacía) en $out/mkw.elf: mkw-sections.ld no se aplicó" >&2; exit 1; }
done
echo "enlazado: $(( $(stat -c %s "$out/mkw.elf") >> 20 )) MB en $(( SECONDS - start )) s, $(wc -l < "$out/weak.rsp") débiles a 0"
"$vulkan/build/host/ps5-native-tool" link --in "$out/mkw.elf" --out "$out/eboot.elf" --stub-dir "$sdk/target/lib" \
    --stub "$out/stubs/libSceAgc.so" --stub "$out/stubs/libSceAgcDriver.so" --module-sdk 0x02000009 \
    --companion-sdk 0x08050001 --file-name eboot.elf
"$vulkan/build/host/ps5-native-tool" self --sign --in "$out/eboot.elf" --out "$out/eboot.bin" --magic 0x1D3D154F
"$vulkan/build/host/ps5-native-tool" self --inspect --file "$out/eboot.bin" > /dev/null
# La carpeta del título: eboot.bin, sce_sys/param.json (ps5/sce_sys) y la libc de
# PS5_Vulkan en sce_module/, comprobada con su suma. Los datos del juego no van aquí: van al USB (runtime/platform/ps5_sys.c
# ps5_boot, docs/FASE5_PRUEBA.md).
param=/work/ps5/sce_sys/param.json
title_id=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["titleId"])' "$param")
app=$out/title/$title_id
rm -rf "$app" && mkdir -p "$app/sce_sys" "$app/sce_module"
cp "$out/eboot.bin" "$app/eboot.bin"
cp "$param" "$app/sce_sys/param.json"
cp /work/ps5/sce_sys/icon0.png "$app/sce_sys/icon0.png"   # 512x512 propio (rótulo), como llevan los títulos que monta ShadowMountPlus
(cd "$vulkan/runtime" && sha256sum --check --strict --quiet libc.prx.sha256)
cp "$vulkan/runtime/libc.prx" "$app/sce_module/libc.prx"
echo "título: $app ($(du -sm "$app" | cut -f1) MB: eboot.bin, sce_sys/param.json, sce_module/libc.prx)"
