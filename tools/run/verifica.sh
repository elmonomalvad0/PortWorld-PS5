#!/bin/bash
# Escalera de verificación rápida (docs/HOJA_DE_RUTA_MEMORIA.md, apartado 5 bis). Cada peldaño corre solo si el anterior
# pasa; el veredicto de cada uno lo da tools/run/ledger.py y queda en work/reports/verifica.tsv.
#
#   tools/run/verifica.sh pNNN [V1 V2 V3 V4 V5 D ...]   (sin lista: V1 V3 V5; CONTINUAR=1 sigue tras un FALLA)
#
# Necesita work/referencias/pNNN-mesa7523/{eboot.bin,portworld.ini.base}: el ini base es el de la prueba normal de esa
# versión (autopiloto, sin vibración, flk = 1); cada peldaño le añade sus líneas. No reinstala ninguna referencia al
# acabar (23/11). Peldaños: V1 arranque y 1 min de carrera; V2 fallos provocados en los cinco puntos con alivio
# (fase 0h); V3 carrera con 1.024 MiB de lastre; V4 la copa entera (4 circuitos, 4 escenas) con 512 MiB de lastre,
# comparada por carreras (fase 0i); V5 10 min con proyección a 180. V0: pruebas del Mac (make test).
# Peldaño D (fase 0d, aparte): el coste del detector de parpadeo, como V1 con flight = 1.
set -uo pipefail
cd "$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)"
ver=${1:?uso: verifica.sh pNNN [peldaños]}; shift
steps=("$@"); [ ${#steps[@]} -eq 0 ] && steps=(V1 V3 V5)
R=work/referencias/$ver-mesa7523
D=/mnt/ext1/homebrew/PPSA99180/mkwps5; U=ftp://${PS5:-192.168.1.100}:2121
[ -f "$R/eboot.bin" ] && [ -f "$R/portworld.ini.base" ] || { echo "falta $R/eboot.bin o $R/portworld.ini.base" >&2; exit 2; }
pgrep -f udp_log.py >/dev/null || { echo "falta el receptor: python3 ps5/toolchain/udp_log.py work/scratch/ps5_udp.log &" >&2; exit 2; }
mkdir -p work/reports
tsv=work/reports/verifica.tsv
[ -f "$tsv" ] || printf 'fecha\tversion\tpeldaño\tveredicto\tlibre_min\tlibre_180\ttirones_33_50_100\tfps_media_min\tfps_1pc_min\tmotivos\n' > "$tsv"
sha=$(shasum -a 256 "$R/eboot.bin" | cut -c1-16)
until nc -z -G 3 "${PS5:-192.168.1.100}" 2121 2>/dev/null; do sleep 10; done
curl -sS --max-time 180 -T "$R/eboot.bin" "$U/mnt/ext1/homebrew/PPSA99180/eboot.bin" || { echo "no se pudo subir el eboot" >&2; exit 2; }
# los nodos de secuencia: sin ellos el log no marca las carreras (race: in a race at the start of ...) y V4 no se puede leer
[ -f /Volumes/MKWBUILD/port-build/seq_nodes-180.tsv ] && curl -sS --max-time 30 -T /Volumes/MKWBUILD/port-build/seq_nodes-180.tsv "$U$D/seq_nodes-180.tsv"
echo "$ver ($sha) instalada $(date +%T)"

paso() {   # paso <peldaño> <segundos> <args de ledger> -- <líneas de ini>
    local v=$1 secs=$2; shift 2
    local largs=()
    while [ $# -gt 0 ] && [ "$1" != -- ]; do largs+=("$1"); shift; done
    [ $# -gt 0 ] && shift
    local name=$ver-$v ini=work/scratch/portworld.ini.$ver-$v
    # las líneas del peldaño van antes de la primera sección ([display]) para seguir siendo claves generales
    # (24/11: el awk de macOS no admite saltos de línea en -v y dejó el ini vacío; se hace con Python)
    python3 - "$R/portworld.ini.base" "$ini" "$@" <<'PY'
import sys
base, out, add = sys.argv[1], sys.argv[2], sys.argv[3:]
lines, done, res = open(base).read().splitlines(), False, []
for l in lines:
    if not done and l.startswith("["):
        res += add; done = True
    res.append(l)
if not done:
    res += add
open(out, "w").write("\n".join(res) + "\n")
PY
    # seguro: un ini vacío o sin juego no se sube (la prueba no valdría)
    if ! grep -q '^romfs' "$ini" || [ "$(wc -l < "$ini")" -lt 20 ]; then echo "   ini $ini mal formado: no se sube" >&2; return 2; fi
    for l in "$@"; do case "$l" in \;*) ;; *) grep -qxF "$l" "$ini" || { echo "   falta '$l' en el ini" >&2; return 2; } ;; esac; done
    curl -s --max-time 20 -Q "DELE $D/portworld.ini" "$U/" -o /dev/null
    curl -sS --max-time 20 -T "$ini" "$U$D/portworld.ini" || return 2
    echo "== $v: $secs s; ini + [$*]"
    # todos los peldaños se cortan al primer fallo, como manda la hoja (apartado 5): una prueba que falla ya es FALLA,
    # y la tendencia solo importa cuando nada falla (24/11, revertido el corte desactivado en V4/V5)
    # (fable.md P4 27/11) STRICT solo sin lastre (V1, V5); con lastre (V3, V4) degradación controlada: sin corte
    local strict=1; case " ${largs[*]} " in *" --degradacion "*) strict=0 ;; esac
    STRICT=$strict ps5/agent/run_test.sh "$name" "$secs" 30 > "work/scratch/runs/$name.out" 2>&1
    local log=work/scratch/runs/$name/udp.log
    echo "   binario: $(grep -a -m1 'Port World' "$log" | sed 's/.*(Port World //; s/).*//') (eboot $sha)"
    # el motivo del corte STRICT (summary.txt) va el primero en el veredicto: en el borde de la ventana de carrera ledger.py
    # podía no verlo (V5 de p226: F4 a los 90 s y solo un motivo falso)
    local corte; corte=$(grep -o 'STRICT: .*' "work/scratch/runs/$name/summary.txt" 2>/dev/null | head -1)
    [ -n "$corte" ] && largs+=(--corte "$corte")
    # (25/11, V5 de p237) una partida que no acaba por tiempo (congelado, cierre, consola sin respuesta) es FALLA aunque
    # el libro no tenga motivo: run_test.sh lo dice en la primera línea de summary.txt
    local fin; fin=$(head -1 "work/scratch/runs/$name/summary.txt" 2>/dev/null | sed -E 's/^prueba [^,]*, [0-9-]+ [0-9:]+: //')
    case "$fin" in "tiempo máximo"*|STRICT:*|"") ;; *) [ -z "$corte" ] && largs+=(--corte "fin anómalo: $fin") ;; esac
    local j; j=$(python3 tools/run/ledger.py "$log" --json "${largs[@]}"); local rc=$?
    python3 - "$j" "$ver" "$v" >> "$tsv" <<'PY'
import json, sys, time
d = json.loads(sys.argv[1])
t = d.get("tirones", ["", "", ""])
print("\t".join(str(x) for x in [time.strftime("%F %T"), sys.argv[2], sys.argv[3], d["veredicto"], d.get("libre_min", ""),
      round(d["libre_proyectado"]) if "libre_proyectado" in d else "", "/".join(map(str, t)), d.get("fps_media_min", ""),
      d.get("fps_1pc_min", ""), "; ".join(d["motivos"])]))
PY
    python3 tools/run/ledger.py "$log" "${largs[@]}" | sed -n '/^PASA/,$p;/^FALLA/,$p'
    grep -m1 '^fin' "work/scratch/runs/$name.out"
    return $rc
}

for v in "${steps[@]}"; do
    case $v in
    V1) paso V1 180 --carrera 90 --desde 1.5 -- "; verifica V1" ;;
    V2) paso V2 150 --carrera 60 --desde 1 --solo-errores -- "fail_alloc = cmd_buf:200,qorder:3,tex_pin:300,staging:50,image:400" ;;
    D) paso D 180 --carrera 90 --desde 1.5 -- "flight = 1" "flight_flicker = 25" "flight_flicker_dumps = 10" ;;
    V3) paso V3 360 --carrera 90 --desde 2 --libre-min 476 --degradacion -- "ps5_ballast_mib = 1024" "ps5_ballast_free_s = 240" ;;   # 1.500 - 1.024 de lastre
    # V4 (decisión de the maintainer, 24/11): Gran Premio, dos copas x 2 vueltas = 8 circuitos x 2, unos 64 min, 512 MiB de lastre;
    # la vuelta 2 igual a la 1 (±50 MiB) carrera a carrera
    V4) curl -sS --max-time 30 -T work/scratch/soak_gp_8x2.txt "$U$D/soak_gp_8x2.txt" || return 2
        paso V4 3960 --carrera 90 --desde 3 --libre-min 988 --en-carrera 60 --vuelta-max 50 --vueltas 8 --degradacion -- \
            "ps5_ballast_mib = 512" "ps5_ballast_free_s = 3700" "input_script = $D/soak_gp_8x2.txt" ;;   # libre: 1.500 - 512 de lastre
    V5) paso V5 600 --carrera 90 --desde 3 --proyecta 180 -- "; verifica V5" ;;
    V0) echo "== V0: pruebas del Mac (make test: repo_guard + tests/test_*.py)"
        if make test > "work/scratch/runs/$ver-V0.out" 2>&1; then r=PASA; m=""; else r=FALLA; m="make test (work/scratch/runs/$ver-V0.out)"; fi
        printf '%s\t%s\tV0\t%s\t\t\t\t\t\t%s\n' "$(date '+%F %T')" "$ver" "$r" "$m" >> "$tsv"
        echo "$r"; [ "$r" = PASA ] ;;
    *) echo "peldaño desconocido: $v" >&2; exit 2 ;;
    esac || { [ "${CONTINUAR:-0}" = 1 ] && { echo "$ver: FALLA en $v; CONTINUAR=1, se sigue"; fallo=1; continue; }
              echo "$ver: FALLA en $v; no se sigue (work/reports/verifica.tsv)"; exit 1; }
done
[ "${fallo:-0}" = 1 ] && { echo "$ver: FALLA (ver work/reports/verifica.tsv)"; exit 1; }
echo "$ver: PASA ${steps[*]}"
