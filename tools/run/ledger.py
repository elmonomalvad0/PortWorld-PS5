#!/usr/bin/env python3
"""Desglose de memoria y veredicto de una partida en la PS5 (docs/HOJA_DE_RUTA_MEMORIA.md, fase 0j).

Lee el log UDP de una partida (work/scratch/runs/<nombre>/udp.log) y saca, por minuto, lo que ocupa cada partida de
memoria, su pendiente (MiB/min) desde el minuto --desde, la proyección del libre a --proyecta minutos y un veredicto.

  tools/run/ledger.py udp.log [--desde 3] [--proyecta 180] [--carrera 90] [--libre-min 1500] [--json]

Sale con 0 si PASA y 1 si FALLA. Las cifras son MiB; los tirones van con sus fps.
"""
import argparse
import json
import re
import sys

RE_ALIVE = re.compile(r"alive ([0-9.]+) s, frames (\d+), flexible free (\d+) MiB.*?hitches >33/50/100 ms (\d+)/(\d+)/(\d+).*?largest free block (\d+) MiB")
RE_RECLAIM = re.compile(
    r"reclaim: parked (\d+) MiB, zero (\d+) MiB, packed (\d+) MiB, live (\d+) MiB \(incomp (\d+) MiB\), pin (\d+) MiB "
    r"\(zpool flex (\d+) \+ dir (\d+) MiB, used (\d+) MiB\); heap (\d+)/(\d+) MiB.*?ub (\d+) MiB \(ufree (\d+) MiB\).*?"
    r"free (\d+) MiB \(largest (\d+) MiB\)")
RE_LEDGER = re.compile(r"mem: ledger frame (\d+): (.*) \(MiB\)")
RE_TRIM = re.compile(r"trim #(\d+)")
RE_INCOMP = re.compile(r"incomp parked (\d+) MiB, woken <1m (\d+) <5m (\d+) <15m (\d+) later (\d+)")
RE_INCTEX = re.compile(r"of textures parked (\d+) MiB, woken <1m (\d+) <5m (\d+) <15m (\d+) later (\d+)")
RE_FLK = re.compile(r"flk: frames (\d+)-(\d+): F1 (\d+), F2 (\d+), F6 (\d+), F4 (\d+), F5 (\d+)")
RE_FT = re.compile(r"frametime: 60 s: (\d+) frames in ([0-9.]+) s, mean ([0-9.]+) fps, 1% low ([0-9.]+) fps, over 25 ms (\d+), 50 ms (\d+), 100 ms (\d+)")
RE_F4TRIM = re.compile(r"F4 recreada tras quitarla.*after a trim")
RE_BAD = re.compile(r"FATAL|game error|image creation failed|left out: no image|F2 sustituto cero|out of memory")
RE_BALLAST = re.compile(r"ps5: ballast (\d+) of")
RE_BOOT = re.compile(r"memoria directa libre (\d+) MiB")
RE_RACE = re.compile(r"race: in a race at the start of (\S+)")
RE_CHANGEMAP = re.compile(r"seq: enter ChangeMap frame \d+ at ([0-9.]+) s")

GUEST = ["parked", "zero", "packed", "live", "incomp", "pin", "zpool_flex", "zpool_dir", "zpool_used", "cheap_use",
         "cheap", "guest_ub", "ufree", "free", "largest"]


def parse(path):
    t = 0.0
    rows = []          # (t, dict) one per reclaim or ledger line
    alive = []         # (t, frames, flex, h33, h50, h100, largest)
    ev = {"trim": [], "flk": [], "ft": [], "f4trim": [], "bad": []}
    info = {"ballast": 0, "boot_free": None, "races": []}
    last_map = None   # la última carga de circuito: una «carrera» sin carga detrás es el podio del final de la copa
    with open(path, "rb") as f:
        for raw in f:
            line = raw.decode("utf-8", "replace")
            m = RE_ALIVE.search(line)
            if m:
                t = float(m.group(1))
                alive.append((t, int(m.group(2)), int(m.group(3)), int(m.group(4)), int(m.group(5)), int(m.group(6)),
                              int(m.group(7))))
                continue
            m = RE_RECLAIM.search(line)
            if m:
                d = dict(zip(GUEST, map(int, m.groups())))
                m2 = RE_INCOMP.search(line)
                if m2:
                    d["incomp_parked"] = int(m2.group(1))
                    for k, v in zip(("woken_1m", "woken_5m", "woken_15m", "woken_later"), m2.groups()[1:]):
                        d[k] = int(v)
                m3 = RE_INCTEX.search(line)
                if m3:
                    d["tex_parked"] = int(m3.group(1))
                    for k, v in zip(("tex_woken_1m", "tex_woken_5m", "tex_woken_15m", "tex_woken_later"), m3.groups()[1:]):
                        d[k] = int(v)
                rows.append((t, d))
                continue
            m = RE_LEDGER.search(line)
            if m:
                d, tok, i = {}, m.group(2).split(), 0
                while i < len(tok):   # "name value" or "name count value"
                    name, vals = tok[i], []
                    i += 1
                    while i < len(tok) and re.fullmatch(r"-?[0-9.]+", tok[i]):
                        vals.append(float(tok[i]))
                        i += 1
                    if len(vals) == 1:
                        d[name] = vals[0]
                    elif len(vals) == 2:
                        d[name + "_n"], d[name] = vals[0], vals[1]
                if "gpu_driver" in d and "phys_chunks" in d:   # lo del controlador sin lo que el port pide fuera de VMA
                    d["driver_own"] = d["gpu_driver"] - d["phys_chunks"] - d.get("placed", 0) - d.get("shadow", 0)
                rows.append((t, d))
                continue
            m = RE_TRIM.search(line)
            if m:
                ev["trim"].append((t, int(m.group(1))))
            m = RE_FLK.search(line)
            if m:
                ev["flk"].append((t,) + tuple(map(int, m.groups())))
            m = RE_FT.search(line)
            if m:
                ev["ft"].append((t, float(m.group(3)), float(m.group(4)), int(m.group(6)), int(m.group(7))))
            if RE_F4TRIM.search(line):
                ev["f4trim"].append(t)
            if RE_BAD.search(line):
                ev["bad"].append((t, line.strip()[:160]))
            m = RE_CHANGEMAP.search(line)
            if m:
                last_map = float(m.group(1))
            m = RE_RACE.search(line)
            if m:
                # solo una carrera de verdad: la que sigue a la carga de su circuito (ChangeMap en los 60 s anteriores);
                # la ceremonia del podio al acabar cada copa también escribe «race: in a race» y no carga circuito
                # (comprobación del guion de la V4, 24/11: 5 «carreras» por copa)
                if last_map is not None and t - last_map <= 60.0:
                    info["races"].append((t, m.group(1)))
                last_map = None
            m = RE_BALLAST.search(line)
            if m:
                info["ballast"] = int(m.group(1))
            m = RE_BOOT.search(line)
            if m and info["boot_free"] is None:
                info["boot_free"] = int(m.group(1))
    return rows, alive, ev, info


def series(rows):
    cols = {}
    for t, d in rows:
        for k, v in d.items():
            cols.setdefault(k, []).append((t, float(v)))
    return cols


def slope(points, t0):
    """MiB/min por mínimos cuadrados desde t0 (s); None con menos de 4 puntos o menos de 2 min."""
    p = [(t / 60.0, v) for t, v in points if t >= t0]
    if len(p) < 4 or p[-1][0] - p[0][0] < 2.0:
        return None
    n = len(p)
    mx, my = sum(x for x, _ in p) / n, sum(y for _, y in p) / n
    den = sum((x - mx) ** 2 for x, _ in p)
    return sum((x - mx) * (y - my) for x, y in p) / den if den else None


def at(points, t):
    best = None
    for pt, v in points:
        if pt <= t:
            best = v
    return best


def guion_v4(a, out, fallos):
    # (25/11: «no se puede olvidar») el guion soak_gp_8x2 entra 4 veces al menú de copas: copa A, copa B,
    # y en la vuelta 2 otra vez A y B. La 4.ª entrada (2.ª copa de la vuelta 2, ~minuto 51) nunca se ha visto en
    # la consola: se comprueba aquí cada vez. Los circuitos cargados tras cada entrada (líneas «presence: cup menu
    # entry N» y «presence: course X», desde p229) tienen que ser, tras la 4.ª, los mismos que tras la 2.ª.
    # (La tabla «classic grand prix: …» no sirve: se escribe entera al arrancar.)
    entradas, actual = [], None
    for l in open(a.log, errors="replace"):
        m = re.search(r"presence: cup menu entry (\d+)", l)
        if m:
            actual = []
            entradas.append(actual)
            continue
        m = re.search(r"presence: course (\S+)", l)
        if m and actual is not None and (not actual or actual[-1] != m.group(1)):
            actual.append(m.group(1))
    out["guion_entradas"] = entradas
    if not entradas:
        estado = "sin líneas «presence: cup menu entry» (ejecutable anterior a p229): no se puede comprobar"
    elif len(entradas) >= 4 and entradas[3]:
        ok4 = entradas[3][:len(entradas[1])] == entradas[1] or entradas[3] == entradas[1][:len(entradas[3])]
        estado = (f"VISTA y {'correcta' if ok4 else 'INCORRECTA'} (2.ª: {', '.join(entradas[1])}; "
                  f"4.ª: {', '.join(entradas[3])})")
        if not ok4:
            fallos.append("guion V4: la 4.ª entrada no repite los circuitos de la 2.ª")
    else:
        estado = f"NO VISTA todavía: la partida llegó a {len(entradas)} de 4 entradas al menú de copas"
    out["guion_4a_entrada"] = estado
    if not a.json:
        print(f"\nguion V4, 4.ª entrada (2.ª copa de la vuelta 2): {estado}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("log")
    ap.add_argument("--desde", type=float, default=3.0, help="minuto desde el que se mide la pendiente")
    ap.add_argument("--proyecta", type=float, default=180.0, help="minutos a los que se proyecta el libre")
    ap.add_argument("--carrera", type=float, default=90.0, help="segundos de carga que no cuentan para el veredicto")
    ap.add_argument("--libre-min", type=float, default=1500.0, help="MiB libres exigidos (ya descontado el lastre)")
    ap.add_argument("--pendiente-max", type=float, default=0.5, help="MiB/min admitidos por columna")
    ap.add_argument("--en-carrera", type=float, default=60.0, help="segundos tras cada salida a los que se compara")
    ap.add_argument("--vuelta-max", type=float, default=50.0, help="MiB que una partida puede crecer de la vuelta 1 a la 2")
    ap.add_argument("--vueltas", type=int, default=0, help="carreras por vuelta (V4: 8); 0 = sin comparar vueltas")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--corte", default="", help="motivo del corte STRICT (summary.txt), que va el primero en el veredicto")
    ap.add_argument("--solo-errores", action="store_true",
                    help="V2 (fallos provocados): solo FATAL, game error y F1/F2, y que cada fallo anunciado se dispare")
    ap.add_argument("--degradacion", action="store_true",
                    help="V2-V5 con lastre (fable.md P4 27/11): solo FATAL, game error, F1/F2 y fin anómalo; y, si el "
                         "lastre se suelta (ps5: ballast released), libre >= 1500 en <= 60 s y sin F4/F5 desde entonces + 60 s")
    a = ap.parse_args()

    rows, alive, ev, info = parse(a.log)
    if not alive:
        print("FALLA: el log no tiene latidos ([ps5] alive ...)")
        return 1
    cols = series(rows)
    dur = alive[-1][0]
    show = ["gpu_usage", "gpu_vma", "gpu_driver", "driver_own", "phys_chunks", "astc_bc7", "astc_rgba8", "targets",
            "targets_old", "targets_dead", "targets_over",
            "dup", "guest_ub", "live", "incomp", "incomp_parked", "woken_1m", "woken_5m", "woken_15m", "packed", "cheap",
            "free", "largest"]
    show = [c for c in show if c in cols]

    out = {"duracion_s": dur, "lastre": info["ballast"], "libre_arranque": info["boot_free"], "tabla": [], "pendientes": {}}
    if not a.json:
        print(f"partida de {dur / 60:.1f} min, {alive[-1][1]} fotogramas; lastre {info['ballast']} MiB; "
              f"directa libre al arrancar {info['boot_free']} MiB")
        print("min  " + " ".join(f"{c[:11]:>11}" for c in show))
    m = 1
    while m * 60 <= dur + 30:
        vals = [at(cols[c], m * 60) for c in show]
        out["tabla"].append({"min": m, **{c: v for c, v in zip(show, vals)}})
        if not a.json:
            print(f"{m:3d}  " + " ".join(f"{v:11.0f}" if v is not None else f"{'-':>11}" for v in vals))
        m += 1 if dur < 1200 else 5

    t0 = a.desde * 60
    fallos = []
    if not a.json:
        print(f"\npendiente desde el minuto {a.desde:g} (MiB/min):")
    for c in show:
        s = slope(cols[c], t0)
        out["pendientes"][c] = s
        if s is None:
            continue
        if not a.json:
            print(f"  {c:14} {s:+8.2f}")
        # La hoja (apartado 5) exige ≤ --pendiente-max a CADA partida del desglose (24/11: ningún cambio puede
        # rebajar el análisis). Fuera solo lo que no es una partida de memoria: el libre y el hueco (se juzgan por
        # mínimo y proyección; bajar es lo malo) y los contadores acumulados de las sondas (despertares).
        if c not in ("free", "largest", "incomp_parked") and not c.startswith(("woken_", "tex_woken_")) and s > a.pendiente_max:
            fallos.append(f"{c} crece {s:+.2f} MiB/min")

    # libre: mínimo en carrera y proyección
    free_pts = [(t, v) for t, v in cols.get("free", []) if t >= a.carrera]
    if free_pts:
        fmin = min(v for _, v in free_pts)
        out["libre_min"] = fmin
        if fmin < a.libre_min:
            fallos.append(f"libre mínimo en carrera {fmin:.0f} MiB (< {a.libre_min:.0f})")
        s = slope(cols["free"], t0)
        if s is not None:
            proj = free_pts[-1][1] + s * (a.proyecta - dur / 60.0)
            out["libre_proyectado"] = proj
            if not a.json:
                print(f"\nlibre ahora {free_pts[-1][1]:.0f} MiB, pendiente {s:+.2f} MiB/min -> a los {a.proyecta:g} min: {proj:.0f} MiB")
            if proj < a.libre_min:
                fallos.append(f"libre proyectado a {a.proyecta:g} min: {proj:.0f} MiB (< {a.libre_min:.0f})")
    elif alive and alive[-1][0] - a.carrera >= 20:   # una ventana de carrera más corta no tiene por qué traer ninguna
        fallos.append("sin línea 'reclaim:' en carrera (¿ps5_reclaim = 0?)")

    # recortes, centinelas, tirones y fluidez en carrera
    trims = [n for t, n in ev["trim"] if t >= a.carrera]
    if trims:
        base = max([n for t, n in ev["trim"] if t < a.carrera] or [trims[0] - 1])
        if trims[-1] > base:
            fallos.append(f"{trims[-1] - base} recortes de memoria en carrera")
    f4 = sum(1 for t in ev["f4trim"] if t >= a.carrera)
    if f4:
        fallos.append(f"F4 tras recorte en carrera (al menos {f4} líneas)")
    f1 = sum(x[3] for x in ev["flk"] if x[0] >= a.carrera)
    f2 = sum(x[4] for x in ev["flk"] if x[0] >= a.carrera)
    f5 = sum(x[7] for x in ev["flk"] if x[0] >= a.carrera + 60)
    if f1 or f2:
        fallos.append(f"F1 {f1}, F2 {f2}")
    if f5:
        fallos.append(f"F5 {f5} re-subidas en carrera")
    h0 = next((x for x in alive if x[0] >= a.carrera), alive[-1])
    h = (alive[-1][3] - h0[3], alive[-1][4] - h0[4], alive[-1][5] - h0[5])
    out["tirones"] = h
    if h[0]:
        fallos.append(f"tirones en carrera >33/50/100 ms (<30/20/10 fps): {h[0]}/{h[1]}/{h[2]}")
    ft = [x for x in ev["ft"] if x[0] >= a.carrera + 60]
    if ft:
        worst_mean, worst_low = min(x[1] for x in ft), min(x[2] for x in ft)
        out["fps_media_min"], out["fps_1pc_min"] = worst_mean, worst_low
        if worst_mean < 59.5 or worst_low < 55.0:
            fallos.append(f"fluidez: peor minuto {worst_mean:.1f} fps de media, 1 % más lento {worst_low:.1f} fps")
    bad = [x for x in ev["bad"] if x[0] >= 0]
    if a.solo_errores:
        # V2 (hoja, apartado 5 bis): pasa con 0 FATAL y 0 F1/F2 y con cada fallo provocado disparado; las líneas de alivio
        # («out of memory … textures trimmed», «image creation failed») son el alivio funcionando, no errores
        fallos = []
        hard = [x for x in bad if re.search(r"FATAL|game error", x[1])]
        if hard:
            fallos.append(f"{len(hard)} errores graves; el primero a los {hard[0][0]:.0f} s: {hard[0][1]}")
        f1a = sum(x[3] for x in ev["flk"]); f2a = sum(x[4] for x in ev["flk"])
        if f1a or f2a:
            fallos.append(f"F1 {f1a}, F2 {f2a}")
        txt = open(a.log, errors="replace").read()
        armed, fired = len(re.findall(r"fail_alloc: call \d+ of \w+ will fail on purpose", txt)), \
            len(re.findall(r"fail_alloc: \w+ call \d+ failed on purpose", txt))
        out["fallos_provocados"] = [armed, fired]
        if armed == 0 or fired < armed:
            fallos.append(f"fallos provocados: {fired} disparados de {armed} anunciados")
    elif a.degradacion:
        # (fable.md P4) degradación controlada: el recorte, F4/F5, tirones y pendientes son lo esperado con lastre
        fallos = [f for f in fallos if f.startswith(("F1 ", "corte fin anómalo"))]
        hard = [x for x in bad if re.search(r"FATAL|game error|device lost|DEVICE_LOST", x[1])]
        if hard:
            fallos.append(f"{len(hard)} errores graves; el primero a los {hard[0][0]:.0f} s: {hard[0][1]}")
        txt = open(a.log, errors="replace").read()
        m = re.search(r"ps5: ballast released at (\d+) s", txt)
        if m:
            tr = float(m.group(1))
            out["lastre_soltado"] = tr
            back = [(t, v) for t, v in cols.get("free", []) if tr <= t <= tr + 60 and v >= 1500]
            if not back:
                fallos.append(f"libre no vuelve a >= 1500 MiB en los 60 s tras soltar el lastre (a los {tr:.0f} s)")
            late4 = sum(1 for t in ev["f4trim"] if t >= tr + 60)
            late5 = sum(x[7] for x in ev["flk"] if x[0] >= tr + 60)
            if late4 or late5:
                fallos.append(f"F4 {late4} / F5 {late5} después de soltar el lastre + 60 s")
    elif bad:
        fallos.append(f"{len(bad)} errores; el primero a los {bad[0][0]:.0f} s: {bad[0][1]}")
    if a.corte:
        fallos.insert(0, f"corte {a.corte}")

    # (fase 0i) por carreras: lo que ocupa cada columna a los --en-carrera s de empezar cada carrera; de la segunda a la
    # última no debe crecer más de --vuelta-max MiB (lo que crece al cambiar de escena se acumula en horas)
    races = info["races"]
    out["carreras"] = []
    if len(races) >= 2:
        if not a.json:
            print(f"\npor carreras ({len(races)} empezadas; valores a los {a.en_carrera:g} s de cada salida):")
            print("  n   salida  " + " ".join(f"{c[:10]:>10}" for c in show))
        for i, (rt, node) in enumerate(races):
            vals = [at(cols[c], rt + a.en_carrera) for c in show]
            out["carreras"].append({"n": i + 1, "t": rt, "nodo": node, **{c: v for c, v in zip(show, vals)}})
            if not a.json:
                print(f"  {i + 1:<3} {rt:7.0f}s " + " ".join(f"{v:10.0f}" if v is not None else f"{'-':>10}" for v in vals))
        # V4 de la hoja: --vueltas N carreras por vuelta; cada carrera de la vuelta 2 frente a la misma de la vuelta 1
        if a.vueltas:
            full = [r for r in out["carreras"] if r["t"] + a.en_carrera <= dur]
            pares = [(full[i], full[i + a.vueltas]) for i in range(a.vueltas) if i + a.vueltas < len(full)]
            if len(pares) < a.vueltas:
                fallos.append(f"V4 incompleta: {len(full)} carreras medidas de {2 * a.vueltas} (vuelta 2 sin terminar)")
            for r1, r2 in pares:
                for c in show:
                    if c in ("free", "largest") or c.startswith(("woken_", "tex_woken_")) or c == "incomp_parked":
                        continue
                    if r1.get(c) is not None and r2.get(c) is not None and r2[c] - r1[c] > a.vuelta_max:
                        fallos.append(f"{c}: carrera {r2['n']} (vuelta 2) {r2[c] - r1[c]:+.0f} MiB frente a la {r1['n']} (vuelta 1)")
                if r1.get("free") is not None and r2.get("free") is not None and r1["free"] - r2["free"] > a.vuelta_max:
                    fallos.append(f"free: carrera {r2['n']} tiene {r1['free'] - r2['free']:.0f} MiB menos libres que la {r1['n']}")
    if a.vueltas:
        guion_v4(a, out, fallos)
    out["veredicto"] = "PASA" if not fallos else "FALLA"
    out["motivos"] = fallos
    if a.json:
        print(json.dumps(out, ensure_ascii=False))
    else:
        print("\n" + ("PASA" if not fallos else "FALLA:\n  - " + "\n  - ".join(fallos)))
    return 0 if not fallos else 1


if __name__ == "__main__":
    sys.exit(main())
