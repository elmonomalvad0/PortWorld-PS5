#!/bin/bash
# Enlaza el título con otra biblioteca RADV (p. ej. la de P27) y SIEMPRE deja después la biblioteca por defecto
# (la de las referencias, sha256 e86c5dcd…), aunque el enlace falle. Dentro del contenedor del toolchain:
#   ps5/toolchain/run.sh bash /work/ps5/toolchain/link_with_radv.sh libvulkan_radeon.ps5.a.p27b
set -u
L=/out/ps5tc/projects/PS5_Vulkan/.deps/native/radv-release/lib
alt=${1:?nombre de la biblioteca alternativa en $L}
[ -f "$L/$alt" ] || { echo "no existe $L/$alt" >&2; exit 2; }
restore() { cp "$L/libvulkan_radeon.ps5.a.orig-p27" "$L/libvulkan_radeon.ps5.a"; echo "biblioteca por defecto restaurada: $(sha256sum "$L/libvulkan_radeon.ps5.a" | cut -c1-16)"; }
trap restore EXIT
cp "$L/$alt" "$L/libvulkan_radeon.ps5.a"
bash /work/ps5/toolchain/link_title.sh 2>&1 | tail -3
