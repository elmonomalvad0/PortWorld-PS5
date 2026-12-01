#!/usr/bin/env bash
# Arranca el contenedor de la cadena PS5 y ejecuta ps5/toolchain/setup.sh (o la orden que se pase).
# Requisitos: Colima en marcha y la imagen APFS montada en /Volumes/MKWBUILD (ver ps5/container/run.sh).
#   docker build -t mkwps5-toolchain -f ps5/container/Dockerfile.toolchain ps5/container
#   ps5/toolchain/run.sh                 # toda la cadena
#   ps5/toolchain/run.sh bash            # un shell dentro
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
[[ -d /Volumes/MKWBUILD ]] || { echo "falta /Volumes/MKWBUILD (hdiutil attach /Volumes/WORK/MKWBUILD.sparsebundle)" >&2; exit 1; }
mkdir -p /Volumes/MKWBUILD/ps5tc
# (el árbol de Mesa tiene enlaces simbólicos que virtiofs rechaza: su copia de trabajo va en un volumen Docker)
# port/build es el de la fase 1 (C generado de la 1.8.0, objetos) en el disco de trabajo; /out, ese disco (game180/exefs)
tty=(); [[ -t 0 ]] && tty=(-it)
(( $# )) || set -- bash /work/ps5/toolchain/setup.sh
exec docker run --rm ${tty[@]+"${tty[@]}"} -v "$here:/work" -v /Volumes/MKWBUILD/ps5tc:/tc -v mkwps5-ccache:/root/.cache -v mkwps5-tcwork:/tc/projects/PS5_Vulkan/.deps/work \
    -v /Volumes/MKWBUILD/port-build:/work/port/build -v /Volumes/MKWBUILD:/out \
    mkwps5-toolchain "$@"
