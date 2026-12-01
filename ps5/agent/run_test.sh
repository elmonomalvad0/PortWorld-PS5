#!/usr/bin/env bash
# One console run with no hand on the console: launch Port World through the agent, watch the UDP log's heartbeat
# ([ps5] alive …, frames N), stop when the frames have not moved for STALL seconds, when the title ended itself, or after
# MAX seconds; close it if it is still there; keep the logs.
#   ps5/agent/run_test.sh <name> [MAX=300] [STALL=30]
# Needs ps5/toolchain/udp_log.py listening (work/scratch/ps5_udp.log) and the agent loaded (console.sh load).
# Out: work/scratch/runs/<name>/{udp.log,mkw.log,summary.txt}
set -uo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
name=${1:?uso: run_test.sh <nombre> [MAX] [STALL]}; max=${2:-300}; stall=${3:-30}
L=$here/work/scratch/ps5_udp.log; out=$here/work/scratch/runs/$name; mkdir -p "$out"
con=$here/ps5/agent/console.sh
pgrep -f udp_log.py >/dev/null || { echo "falta el receptor udp_log.py" >&2; exit 2; }
"$con" load >/dev/null
st=$("$con" status); [[ $st == "ok idle"* ]] || { echo "la consola no está libre: $st; cierro"; "$con" kill; sleep 3; }
: > "$L"
# (25/11) the console kernel's log (klogsrv v0.9, port 3232) next to ours, in $out/klog.log: loaded through elfldr
# (port 9021) when it is not running yet (it stays until the console restarts); without it the run goes on as before
ps5ip=${PS5:-192.168.1.100}; klogpid=""
# (26/11) the Mac's address may change with the network: before each run the title's log_udp (where it sends
# its log) is set to the address of the interface that reaches the console, when it differs
ifc=$(route -n get "$ps5ip" 2>/dev/null | awk '/interface:/{print $2}'); macip=$(ipconfig getifaddr "${ifc:-en0}" 2>/dev/null)
dud=/mnt/ext1/homebrew/PPSA99180/mkwps5/log_udp; fu=ftp://$ps5ip:2121
if [ -n "$macip" ] && [ "$(curl -s --max-time 10 "$fu$dud")" != "$macip:18194" ]; then
    t=$(mktemp "$here/work/scratch/log_udp.XXXXXX"); echo "$macip:18194" > "$t"
    curl -s --max-time 20 -Q "DELE $dud" "$fu/" -o /dev/null; curl -sS --max-time 20 -T "$t" "$fu$dud"; rm -f "$t"
    echo "log_udp: ahora $macip:18194"
fi
kelf=$here/work/scratch/payloads/klogsrv-v0.9/klogsrv-ps5.elf
if ! nc -z -G 3 "$ps5ip" 3232 2>/dev/null && [ -f "$kelf" ] && nc -z -G 3 "$ps5ip" 9021 2>/dev/null; then
    nc -w 5 "$ps5ip" 9021 < "$kelf" >/dev/null 2>&1; sleep 2
fi
if nc -z -G 3 "$ps5ip" 3232 2>/dev/null; then
    nc "$ps5ip" 3232 > "$out/klog.log" 2>/dev/null & klogpid=$!
    echo "klog: capturando en $out/klog.log"
else
    echo "klog: klogsrv no responde en el puerto 3232; sigo sin él"
fi
# the pictures of earlier runs out of the way (each run numbers its own from f00060 and downloads them at its end): the
# still-picture rule below compared leftovers with higher numbers (run 54)
data=ftp://${PS5:-192.168.1.100}:2121/mnt/ext1/homebrew/PPSA99180/mkwps5
lftp -e "set cmd:fail-exit no; set net:timeout 15; set net:max-retries 2; rm -r /mnt/ext1/homebrew/PPSA99180/mkwps5/shots; mkdir -p /mnt/ext1/homebrew/PPSA99180/mkwps5/shots; quit" ftp://${PS5:-192.168.1.100}:2121 >/dev/null 2>&1 || true
# ShadowMountPlus tarda ~5 s en dejar libre el montaje del título anterior: lanzar antes da CE-105773-3 en pantalla
# («launch mount unavailable: status=16 (Device busy)») hasta que reintenta (25/11)
sleep 6
echo "lanzando ($(date +%T)): $("$con" launch)"
gave=(); t0=$(date +%s); last_frames=-1; last_move=$t0; last_shot_check=$t0; why=""
data=ftp://${PS5:-192.168.1.100}:2121/mnt/ext1/homebrew/PPSA99180/mkwps5
while :; do
    sleep 5; now=$(date +%s)
    # (the heartbeat's count only: other lines say "N frames" too; run 54 read "frames 0" from one)
    f=$(grep -o 'alive [0-9.]* s, frames [0-9]*' "$L" | tail -1 | awk '{print $5}'); f=${f:-0}
    if grep -qE '^ps5: exit status|FATAL' "$L"; then sleep 3; why="terminó solo"; break; fi
    # Early-stop watchdog (2026-11-22): if a main 3D / rear-view / shadow render target is left out or gets a
    # zero stand-in (F2 on 2560x1440, 1920x1080, 1280x720 or 3072x3072), stop immediately so we fix it instead of waiting.
    if grep -qE 'render target format .* left out: no image|F2 sustituto cero.*(2560x1440|1920x1080|1280x720|3072x3072)' "$L"; then
        why="pantalla negra / render target principal sin imagen detectado en log (frames $f)"
        break
    fi
    if [[ $f != "$last_frames" ]]; then last_frames=$f; last_move=$now; fi
    if (( f > 0 && now - last_move >= stall )); then why="congelado: frames $f sin moverse ${stall}s"; break; fi
    # a frozen picture while frames still count (eleventh/twelfth runs: presents go on, the GPU gets no new work, music
    # plays): the GPU's fence waits giving up again and again, or the last three 5-s pictures identical
    # (new give-ups in the last minute only: run 56 had 11 spread over 693 s, the first one at its start, and was stopped)
    g=$(grep -c 'gave up after' "$L"); gave+=("$g"); (( ${#gave[@]} > 12 )) && gave=("${gave[@]:1}")
    if (( g - ${gave[0]} > 10 )); then why="imagen congelada: $((g - ${gave[0]})) esperas de la GPU abandonadas en un minuto (frames $f)"; break; fi
    if (( now - last_shot_check >= 15 )); then
        last_shot_check=$now
        # six pictures taken during this run (newer than its start), all identical: 30 s of a still picture. Three
        # (15 s) stopped run 54 at 734 s on a still menu while the game ran at 60 frames a second.
        shots=$(curl -s --max-time 5 "$data/shots/" | awk '{print $9}' | grep '\.png$' | sort | tail -6)
        if [[ $(echo "$shots" | grep -c png) == 6 ]]; then
            sums=$(for p in $shots; do curl -s --max-time 5 "$data/shots/$p" | md5; done | sort -u | wc -l | tr -d ' ')
            if [[ $sums == 1 ]]; then why="imagen congelada: 6 capturas seguidas idénticas (frames $f)"; break; fi
        fi
    fi
    # STRICT=1 (docs/HOJA_DE_RUTA_MEMORIA.md, fase 0e; the maintainer 2026-11-23: a run with a flicker or a hitch is void, cut it at
    # the first one): past the load (RACE seconds of game time, default 90), stop at the first memory trim, texture made
    # again after a trim, hitch over 50 ms (under 20 fps) or free memory under FREE_MIN MiB (default 800).
    if [[ ${STRICT:-0} == 1 ]]; then
        ts=$(grep -o 'alive [0-9.]* s' "$L" | tail -1 | awk '{print int($2)}'); ts=${ts:-0}
        tr=$(grep -o 'trim #[0-9]*' "$L" | tail -1 | tr -dc 0-9); tr=${tr:-0}
        h50=$(grep -o 'hitches >33/50/100 ms [0-9/]*' "$L" | tail -1 | awk '{split($4,a,"/"); print a[2]}'); h50=${h50:-0}
        f4=$(grep -c 'F4 recreada tras quitarla.*after a trim' "$L")
        fr=$(grep -o 'free [0-9]* MiB (largest' "$L" | tail -1 | awk '{print $2}'); fr=${fr:-99999}
        if (( ts < ${RACE:-90} )); then s_tr=$tr; s_h50=$h50; s_f4=$f4
        elif (( tr > ${s_tr:-0} )); then why="STRICT: recorte de memoria en carrera (trim #$tr, ${ts}s, frames $f)"; break
        elif (( f4 > ${s_f4:-0} )); then why="STRICT: textura recreada tras un recorte (${ts}s, frames $f)"; break
        elif (( h50 > ${s_h50:-0} )); then why="STRICT: tirón de más de 50 ms (<20 fps) en carrera (${ts}s, frames $f)"; break
        elif (( fr < ${FREE_MIN:-800} )); then why="STRICT: memoria libre $fr MiB (< ${FREE_MIN:-800}) (${ts}s, frames $f)"; break
        fi
    fi
    if (( now - t0 > 60 )) && ! [ -s "$L" ]; then why="sin log en 60 s"; break; fi
    if (( now - t0 >= max )); then why="tiempo máximo ${max}s (frames $f)"; break; fi
done
echo "fin ($(date +%T)): $why"
st=$("$con" status); [[ $st == *PPSA99180* ]] && echo "cerrando: $("$con" kill PPSA99180)"
cp "$L" "$out/udp.log"
[ -n "$klogpid" ] && { sleep 2; kill "$klogpid" 2>/dev/null; }
data=ftp://${PS5:-192.168.1.100}:2121/mnt/ext1/homebrew/PPSA99180/mkwps5
curl -s "$data/logs/mkw.log" -o "$out/mkw.log"
# the run's pictures (portworld.ini: shots = w0-900:5, shots_dir = …/mkwps5/shots): to the Mac, then off the console
lftp -e "set cmd:fail-exit no; set net:timeout 15; set net:max-retries 2; mirror /mnt/ext1/homebrew/PPSA99180/mkwps5/shots '$out/shots'; rm -r /mnt/ext1/homebrew/PPSA99180/mkwps5/shots; mkdir -p /mnt/ext1/homebrew/PPSA99180/mkwps5/shots; quit" ftp://${PS5:-192.168.1.100}:2121 >/dev/null 2>&1
echo "capturas: $(ls "$out/shots" 2>/dev/null | wc -l | tr -d ' ')"
{
    echo "prueba $name, $(date '+%F %T'): $why"
    grep -m1 'log:' "$out/udp.log"
    grep -E 'FATAL|exit status|access violation|in lifted|failed \(-|gave up' "$out/udp.log" | head -8
    grep alive "$out/udp.log" | tail -1
    python3 "$here/tools/run/ledger.py" "$out/udp.log" 2>&1 | sed -n '/^pendiente/,$p'
    # Quality & FPS audit (2026-11-23): verify real FPS (never silently drop to 55 fps), flicker counts, and OOMs
    python3 - "$out/udp.log" <<'PY'
import re, sys
p = sys.argv[1]
txt = open(p, errors="replace").read()
pts = [(float(m.group(1)), int(m.group(2))) for m in re.finditer(r"alive ([0-9.]+) s, frames ([0-9]+)", txt)]
fps_wins = []
for i in range(10, len(pts), 10):
    dt = pts[i][0] - pts[i-10][0]
    df = pts[i][1] - pts[i-10][1]
    if dt >= 8.0 and pts[i-10][1] >= 3500:
        fps_wins.append(df / dt)
if fps_wins:
    fps_sorted = sorted(fps_wins)
    p10 = fps_sorted[max(0, len(fps_sorted)//10)]
    med = fps_sorted[len(fps_sorted)//2]
    print(f"audit_fps: median={med:.1f} p10={p10:.1f} min={min(fps_wins):.1f} max={max(fps_wins):.1f} (windows={len(fps_wins)})")
f1 = len(re.findall(r"flk: F1 sin contenido", txt))
f2 = len(re.findall(r"flk: F2 sustituto cero", txt))
f2m = len(re.findall(r"flk: F2 sustituto cero.*(2560x1440|1920x1080|1280x720|3072x3072)", txt))
f3 = len(re.findall(r"flk: F3 ", txt))
f4 = len(re.findall(r"flk: F4 recreada", txt))
f5 = len(re.findall(r"flk: F5 re-subida", txt))
f6 = len(re.findall(r"flk: F6 cambio", txt))
oom = len(re.findall(r"out of memory for ", txt))
lo = len(re.findall(r"left out: no image", txt))
icf = len(re.findall(r"image creation failed", txt))
print(f"audit_flk: left_out={lo} F2_main={f2m} F2_total={f2} F1={f1} F3={f3} F4={f4} F5={f5} F6={f6} oom={oom} img_fail={icf}")
PY
    # what the console itself reported (ShadowMountPlus watches game errors: a GPU page fault shows only here)
    curl -s "ftp://${PS5:-192.168.1.100}:2121/data/shadowmount/debug.log" | grep -E 'game error' | tail -2
} > "$out/summary.txt"
cat "$out/summary.txt"
