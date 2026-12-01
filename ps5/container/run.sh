#!/bin/bash
# Ejecuta una orden dentro del entorno de construcción con el proyecto montado en /work.
# Uso: ps5/container/run.sh <orden...>      (sin orden: una shell)
# Primera vez: docker build -t mkwps5-build ps5/container
#
# Salidas en un volumen APFS: el disco externo es exFAT (FSKit) y, visto desde la VM por virtiofs, falla al crear y
# reescribir archivos (curl -o, un cat justo después de crear). Las carpetas que escribe el port (port/build,
# port/scratchpad) se montan desde /Volumes/MKWBUILD, una imagen APFS dispersa guardada en el propio disco externo
# (/Volumes/WORK/MKWBUILD.sparsebundle). Montarla: hdiutil attach /Volumes/WORK/MKWBUILD.sparsebundle -nobrowse
# Colima debe arrancar con: colima start --cpu 6 --memory 12 --mount /Volumes/WORK:w --mount /Volumes/MKWBUILD:w
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT=/Volumes/MKWBUILD
[ -d "$OUT" ] || { echo "falta $OUT: hdiutil attach /Volumes/WORK/MKWBUILD.sparsebundle -nobrowse" >&2; exit 1; }
mkdir -p "$OUT/port-build" "$OUT/port-scratchpad" "$ROOT/port/build" "$ROOT/port/scratchpad"
docker volume inspect mkwps5-uv >/dev/null 2>&1 || docker volume create mkwps5-uv >/dev/null
# El sysroot x86-64 (Steam Runtime «sniper») trae enlaces simbólicos con destino absoluto (/lib/...): virtiofs de macOS no deja
# crearlos ni seguirlos. Vive en un volumen de Docker (sistema de archivos Linux de la VM); son herramientas, no datos del juego.
docker volume inspect mkwps5-sysroot >/dev/null 2>&1 || docker volume create mkwps5-sysroot >/dev/null
exec docker run --rm -i $( [ -t 0 ] && echo -t ) \
    -v "$ROOT:/work" -v "$OUT/port-build:/work/port/build" -v "$OUT/port-scratchpad:/work/port/scratchpad" \
    -v "$OUT:/out" -v mkwps5-uv:/opt/uv -v mkwps5-sysroot:/work/port/build/sysroot \
    -w /work/port mkwps5-build "${@:-bash}"
