#!/usr/bin/env bash
# Fase 5: prepara en un disco USB (montado en el Mac) lo que el título lee en la consola (runtime/platform/ps5_sys.c,
# ps5_boot): la carpeta <USB>/mkwps5/ con exefs/, el .nup, spirv/ y un portworld.ini de primera prueba; y, al lado,
# <USB>/mkwps5-title/PPSA99180/ (eboot.bin, sce_sys, sce_module) para instalarlo. Nada se escribe en el disco del Mac
# ni en la consola. Copia solo lo que falte o haya cambiado (rsync).
#
#   ps5/toolchain/usb_prepare.sh /Volumes/<USB>
#
# En la consola el USB aparece como /mnt/usb<N>; el título busca /mnt/usb0..7/mkwps5. Formato del USB: exFAT.
set -euo pipefail
usb=${1:?uso: usb_prepare.sh /Volumes/<USB>}
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
case $usb in
    /Volumes/WORK | /Volumes/MKWBUILD | /Volumes/Macintosh* | /) echo "no: $usb no es el USB de la consola" >&2; exit 2 ;;
    /Volumes/?*) ;;
    *) echo "no: $usb no es un volumen montado en /Volumes" >&2; exit 2 ;;
esac
mount | grep -q " on $usb " || { echo "no: $usb no está montado" >&2; exit 2; }

nup="$here/Mario Kart World + Update 1.8/Mario Kart World + Update 1.8.0.nup"
exefs=/Volumes/MKWBUILD/game180/exefs
spirv=/Volumes/MKWBUILD/port-build/spirv
title=/Volumes/MKWBUILD/port-build/ps5/title/PPSA99180
for f in "$nup" "$exefs/main.npdm" "$spirv" "$title/eboot.bin"; do
    [[ -e $f ]] || { echo "falta: $f" >&2; exit 2; }
done
need=$(( ( $(stat -f %z "$nup") >> 30 ) + 2 ))
free=$(df -g "$usb" | awk 'NR == 2 { print $4 }')
(( free >= need )) || { echo "no cabe: hacen falta ~$need GB y quedan $free GB en $usb" >&2; exit 2; }

data=$usb/mkwps5
mkdir -p "$data/profile" "$data/logs" "$usb/mkwps5-title"
rsync -a "$exefs/" "$data/exefs/"
rsync -a --exclude '*.glsl' "$spirv/" "$data/spirv/"   # el GLSL es de consulta, no lo lee el juego
rsync -a "$nup" "$data/"
rsync -a --delete "$title/" "$usb/mkwps5-title/PPSA99180/"
if [[ ! -f $data/portworld.ini ]]; then
    cat > "$data/portworld.ini" <<'EOF'
; Port World en PS5: primera prueba (docs/FASE5_PRUEBA.md). Rutas relativas a esta carpeta.
romfs = Mario Kart World + Update 1.8.0.nup
; la memoria del juego copiada a la GPU, no importada: la importación sobre la memoria de la consola está sin probar
memory = mirror
; 1920x1080 a 59,94 Hz (2560x1440 o 3840x2160 si la tele los ofrece)
ps5_display = 1920x1080
EOF
fi
echo "USB listo: $data ($(du -sh "$data" | cut -f1)) y $usb/mkwps5-title/PPSA99180"
