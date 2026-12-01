#!/usr/bin/env bash
# Fase 3: la cadena de herramientas PS5, en el contenedor mkwps5-toolchain (ps5/container/Dockerfile.toolchain).
#
#   ps5/toolchain/run.sh            (desde el Mac: arranca el contenedor y ejecuta este script)
#
# Construye, cada pieza a una revisión ya probada en consola (GPL-3):
#   PS5_Vulkan       la receta de enlace, la herramienta que hace el ejecutable de la consola, libc.prx y su título de ejemplo
#   PS5_Mesa         RADV para la consola (tools/build-radv.sh release)
#   PS5_PayloadSDK   el SDK con el que se compila el título (prospero-clang/lld, sysroot)
#   Vulkan-Headers, SPIRV-Headers, VMA
# Todo queda en $TC (por defecto /tc, la imagen APFS /Volumes/MKWBUILD/ps5tc). Una segunda pasada solo hace lo que falte.
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

VULKAN_REV=7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc
MESA_REV=0f86253f674c425052948eb3cb116c81e646a734
SDK_REV=55a2de04e3364f0a6c8d6c337dc95436cf091ef0
VK_HEADERS=v1.4.345 SPIRV_HEADERS=vulkan-sdk-1.4.341.0 VMA=v3.3.0

TC=${TC:-/tc}
projects=$TC/projects logs=$TC/logs deps=$TC/deps
mkdir -p "$projects" "$logs" "$deps/downloads"

die() { printf '\nsetup: %s\n' "$*" >&2; exit 1; }
step() { printf '\n==> %s\n' "$*"; }
run() {   # nombre orden...: callado mientras trabaja; el final de su log si falla
    local log="$logs/$1.log" start=$SECONDS
    shift
    "$@" > "$log" 2>&1 || { tail -n 40 "$log" >&2; die "falló ese paso; log entero: $log"; }
    printf '    hecho en %s s\n' "$(( SECONDS - start ))"
}
project() {   # nombre revisión [opciones de clone]
    local name=$1 revision=$2 path="$projects/$1"
    shift 2
    [[ -d $path/.git ]] || git clone -q "$@" "https://github.com/mihawk-99/$name.git" "$path"
    git -C "$path" cat-file -e "$revision^{commit}" 2> /dev/null || git -C "$path" fetch -q origin
    git -C "$path" cat-file -e "$revision^{commit}" 2> /dev/null || die "$path no tiene $revision"
    [[ " $* " == *" --no-checkout "* ]] || git -C "$path" checkout -q --detach "$revision"
    printf '    %s: %s\n' "$name" "${revision:0:11}"
}

step "este equipo"
printf '    %s, clang %s, %s núcleos, %s\n' "$(uname -m)" "$(clang --version | sed -n 's/.*version \([0-9.]*\).*/\1/p' | head -1)" \
    "$(nproc)" "$(awk '/MemTotal/ { printf "%.0f GB", $2 / 1048576 }' /proc/meminfo)"

step "proyectos"
project PS5_Vulkan "$VULKAN_REV"
project PS5_Mesa "$MESA_REV" --no-checkout
project PS5_PayloadSDK "$SDK_REV" --no-checkout
export PS5_PAYLOAD_SDK_FORK="$projects/PS5_PayloadSDK" PS5_MESA_FORK="$projects/PS5_Mesa"
vulkan="$projects/PS5_Vulkan"

step "PS5_Vulkan: su payload SDK"
(cd "$vulkan" && run vulkan-sdk bash tools/setup-native-dependencies.sh)

step "PS5_Vulkan: ps5-native-tool y libc.prx (make; su título de ejemplo es del controlador ps5vk y necesita el PS5 OpenGL SDK: no se usa)"
(cd "$vulkan" && make > "$logs/vulkan-make.log" 2>&1) || true
[[ -x $vulkan/build/host/ps5-native-tool && -f $vulkan/runtime/libc.prx ]] ||
    { tail -n 30 "$logs/vulkan-make.log" >&2; die "make de PS5_Vulkan no los construyó; log: $logs/vulkan-make.log"; }

step "RADV para la consola, PS5 Mesa ${MESA_REV:0:11} (el paso largo)"
(cd "$vulkan" && PS5_MESA_REVISION=$MESA_REV run radv bash tools/build-radv.sh release)
archive="$vulkan/.deps/native/radv-release/lib/libvulkan_radeon.ps5.a"
[[ -f $archive ]] || die "no hay archivo de RADV en $archive"
printf '    %s (%s)\n' "$archive" "$(du -h "$archive" | cut -f1)"

step "el payload SDK del título, ${SDK_REV:0:11}"
sdk="$deps/ps5-payload-sdk"
if [[ $(cat "$sdk/.ps5-sdk-revision" 2> /dev/null) != "$SDK_REV" ]]; then
    tree=$(mktemp -d)
    git -C "$projects/PS5_PayloadSDK" archive "$SDK_REV" | tar -x -C "$tree"
    run sdk bash "$tree/platform/tools/setup-sdk.sh" "$sdk" "$SDK_REV" "$deps/downloads"
    rm -rf -- "$tree"
fi
[[ -x $sdk/bin/prospero-lld ]] || die "el payload SDK en $sdk está incompleto"

step "cabeceras de Vulkan, SPIR-V y VMA"
headers() {   # repositorio etiqueta nombre
    local to="$deps/cpm/$3/$2"
    [[ -d $to/include ]] && return
    curl -fsSL --retry 5 --retry-all-errors --proto '=https' -o "$deps/downloads/$3-$2.tar.gz" \
        "https://github.com/$1/archive/refs/tags/$2.tar.gz"
    mkdir -p "$to"
    tar -xzf "$deps/downloads/$3-$2.tar.gz" -C "$to" --strip-components=1
}
headers KhronosGroup/Vulkan-Headers "$VK_HEADERS" vulkanheaders
headers KhronosGroup/SPIRV-Headers "$SPIRV_HEADERS" spirv-headers
headers GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator "$VMA" vulkanmemoryallocator

step "título de prueba de RADV (PPSA99014): prueba de la cadena completa"
# El script de PS5_Vulkan deja en la tabla dinámica las ~5.700 referencias débiles de RADV que nadie define, y su herramienta
# las toma por importaciones («no public SDK stub exports required symbol radv_EnumeratePhysicalDevices»). Se construye
# con una copia que las liga a 0 y vuelve a enlazar. Necesita las builtins x86-64 de
# compiler-rt (Dockerfile.toolchain) y las cabeceras de Mesa (su árbol exportado en .deps/work/radv-src).
python3 /work/ps5/toolchain/radv_title_weak.py "$vulkan/tools/build-radv-title.sh" "$vulkan/tools/.mkw-radv-title.sh"
(cd "$vulkan" && PS5_MESA_FORK="$vulkan/.deps/work/radv-src" RADV_ARCHIVE="$archive" \
    run radv-title bash tools/.mkw-radv-title.sh)
[[ -f $vulkan/dist/PPSA99014/eboot.bin ]] || die "no se generó dist/PPSA99014/eboot.bin"
printf '    %s\n' "$(grep -E 'débiles|eboot.bin' "$logs/radv-title.log" | tr '\n' ' ')"

step "listo"
printf 'PS5_PAYLOAD_SDK=%s\nPS5_VULKAN=%s\nRADV=%s\n' "$sdk" "$vulkan" "$archive" | tee "$TC/env.txt"
