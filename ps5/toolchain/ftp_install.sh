#!/usr/bin/env bash
# Fase 5: instala el título y sus datos en el SEGUNDO disco de la PS5 por FTP, nunca en el principal (/data): norma de the maintainer
# (2026-11-18) y CLAUDE.md. ShadowMountPlus escanea /mnt/ext1/homebrew/<TITLEID>/ y registra el título desde ahí.
#
#   ps5/toolchain/ftp_install.sh [ps5_ip[:puerto]]          (por defecto 192.168.1.100:2121)
#   PW_FTP_ONLY=title ps5/toolchain/ftp_install.sh         (solo eboot.bin/sce_sys/sce_module: lo que cambia en cada versión)
#
# Deja en la consola:
#   /mnt/ext1/homebrew/PPSA99180/{eboot.bin,sce_sys/,sce_module/}
#   /mnt/ext1/homebrew/PPSA99180/mkwps5/{exefs/,spirv/,profile/,logs/,portworld.ini,<.nup>}
# ShadowMountPlus convierte eboot.bin (SELF) en ELF al instalarlo: en la consola cambia de tamaño y mirror lo vuelve a subir.
# Los datos van dentro de la carpeta del título porque un título lanzado por ShadowMountPlus la ve como /app0 aunque no vea
# /mnt (RetroArch, en esa consola: «root=/app0»); ps5_boot busca /mnt/usb*/mkwps5, /mnt/ext*/mkwps5 y /app0/mkwps5.
# Sube solo lo que falte o cambie de tamaño (el .nup son 22 GB), con lftp. Solo ejecutarlo con el permiso expreso de the maintainer.
set -euo pipefail
host=${1:-192.168.1.100:2121}
[[ $host == *:* ]] || host=$host:2121
dest=/mnt/ext1/homebrew/PPSA99180
case $dest in /mnt/ext1/*) ;; *) echo "no: $dest no está en el segundo disco" >&2; exit 2 ;; esac
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
nup="$here/Mario Kart World + Update 1.8/Mario Kart World + Update 1.8.0.nup"
exefs=/Volumes/MKWBUILD/game180/exefs
spirv=/Volumes/MKWBUILD/port-build/spirv
title=/Volumes/MKWBUILD/port-build/ps5/title/PPSA99180
for f in "$nup" "$exefs/main.npdm" "$spirv" "$title/eboot.bin" "$title/sce_sys/icon0.png"; do
    [[ -e $f ]] || { echo "falta: $f" >&2; exit 2; }
done
ftp=ftp://$host
curl -s --max-time 10 "$ftp/mnt/ext1/" >/dev/null || { echo "no responde el FTP en $host o falta /mnt/ext1" >&2; exit 2; }

command -v lftp >/dev/null || { echo "falta lftp (brew install lftp)" >&2; exit 2; }
# lftp: una sesión, 8 transferencias en paralelo, compara por tamaño (no por fecha); spirv/ son 46.000 ficheros pequeños
lf() { lftp -e "set cmd:fail-exit yes; set net:max-retries 3; set net:timeout 20; set ftp:passive-mode yes; $1; quit" "$ftp"; }
mirror() {   # mirror DIR_LOCAL DIR_REMOTO [opciones de lftp mirror]
    local src=$1 dst=$2; shift 2
    echo "copiando $src -> $dst"
    lf "mirror -R --ignore-time --no-perms --parallel=8 --exclude-glob ._* --exclude-glob .DS_Store $* '$src' '$dst'"
}
put() { echo "subiendo $2"; lf "put '$1' -o '$2'"; }
# el .nup, con curl: lftp «put -c» falla con este servidor («file size increased during transfer», 2026-11-18). -C - reanuda
put_resume() { echo "subiendo $2 (reanudable)"; curl -sS -C - -T "$1" "$ftp$(python3 -c 'import sys, urllib.parse; print(urllib.parse.quote(sys.argv[1]))' "$2")"; }
mirror "$title" "$dest"
# sce_sys siempre: mirror compara por tamaño, y un param.json nuevo puede medir lo mismo (MKW Recomp -> Port World, 909 bytes)
for f in param.json icon0.png; do put "$title/sce_sys/$f" "$dest/sce_sys/$f"; done
# eboot.bin siempre también: mirror compara solo el tamaño (--ignore-time), y dos compilaciones pueden medir lo mismo
# (cambio de nombre del título, 10 letras ambos: 2026-11-19, la consola siguió con el ejecutable viejo)
put "$title/eboot.bin" "$dest/eboot.bin"
# los pesos de la red de PS5_MihawkGen (generación de fotogramas, gfx/vk/device/vk_mihawkgen.cpp), en la carpeta de datos:
# de work/refs/ps5-mihawkgen (GPL-3, c57232a), 1,7 MB; se suben si cambian de tamaño
net="$here/work/refs/ps5-mihawkgen/framegen/models/network.fgw"
if [[ -f $net ]]; then
    lf "mkdir -p '$dest/mkwps5/framegen'" 2>/dev/null || true
    put "$net" "$dest/mkwps5/framegen/network.fgw"
fi
[[ ${PW_FTP_ONLY:-} == title ]] && { echo "título instalado en $dest"; exit 0; }
data=$dest/mkwps5
mirror "$exefs" "$data/exefs"
mirror "$spirv" "$data/spirv" --exclude-glob '*.glsl'   # el GLSL es de consulta, no lo lee el juego
ini="$here/ps5/portworld.ini.ps5"   # la configuración probada (partida 39); no se sobrescribe un portworld.ini ya presente
lf "cls '$data/portworld.ini'" >/dev/null 2>&1 || put "$ini" "$data/portworld.ini"
# log_udp: a qué Mac manda el título una copia de cada línea del log (ps5_log.c; la recibe ps5/toolchain/udp_log.py)
mac=$(ipconfig getifaddr en0 || ipconfig getifaddr en1 || true)
if [[ -n $mac ]]; then
    udp=$(mktemp "$here/work/scratch/log_udp.XXXXXX"); echo "$mac:18194" > "$udp"
    lf "put '$udp' -o '$data/log_udp'"; rm -f "$udp"
fi
lf "mkdir -p '$data/profile' '$data/logs'" 2>/dev/null || true
put_resume "$nup" "$data/$(basename "$nup")"
echo "instalado: $dest (título) y $data (datos)"
