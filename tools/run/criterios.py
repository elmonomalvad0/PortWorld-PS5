#!/usr/bin/env python3
"""Criterios de cierre firmados por the maintainer el 27/11/2026 (fable.md, P2 y P5; docs/HOJA_DE_RUTA_MEMORIA.md).

  tools/run/criterios.py udp1.log [udp2.log ...] [--desde 10] [--hasta 60] [--max 0.2]

P2 (fase 4): por cada log, pendiente Theil-Sen (mediana de las pendientes por pares, robusta a los escalones de dlmalloc)
de `cheap` (montón mapeado) y de `cheap_use` (en uso) entre los minutos --desde y --hasta; PASA si la MEDIANA de los logs
es <= --max en las dos. La hoja pide 3 GP de 60 min con el mismo binario.

P5 (fase 2): en cada log, 0 fallos contiguos y hueco mínimo en carrera >= max(2 x mayor petición contigua nuestra, 64 MiB).
La mayor petición es el máximo de «blocks max» y «heap/shm max» de las líneas `mem: huecos`; el hueco, el `largest` de
las líneas del recuperador desde --carrera segundos.

P3 (fase 3; criterio de the maintainer del 28/11): libre >= 1.500 en carrera (el residente se escribe, pero no decide), relecturas del almacén de intercambio < 5/min en carrera y 0 lecturas malas (líneas
`ps5: swap store`). Con --p3.

Sale con 0 si todo PASA y 1 si algo FALLA.
"""
import argparse
import os
import re
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ledger  # noqa: E402

RE_SWAP = re.compile(r"ps5: swap store: (\d+) MiB out now \((\d+) units written, (\d+) read back, worst ([0-9.]+) ms, (\d+) bad\)")
RE_CONTIG = re.compile(r"ours contiguous: blocks max (\d+) MiB \((\d+) failed\), heap/shm max (\d+) MiB \((\d+) failed\)")


def theil_sen(points):
    """MiB/min: mediana de (v_j - v_i) / (t_j - t_i) sobre todos los pares; None con menos de 4 puntos."""
    p = [(t / 60.0, v) for t, v in points]
    if len(p) < 4:
        return None
    sl = [(p[j][1] - p[i][1]) / (p[j][0] - p[i][0]) for i in range(len(p)) for j in range(i + 1, len(p))
          if p[j][0] > p[i][0]]
    return statistics.median(sl) if sl else None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("logs", nargs="+")
    ap.add_argument("--desde", type=float, default=10.0, help="minuto inicial de la pendiente (P2)")
    ap.add_argument("--hasta", type=float, default=60.0, help="minuto final de la pendiente (P2)")
    ap.add_argument("--max", type=float, default=0.2, help="MiB/min admitidos para la mediana (P2)")
    ap.add_argument("--carrera", type=float, default=90.0, help="segundos de carga que no cuentan para el hueco (P5)")
    ap.add_argument("--p3", action="store_true", help="comprueba también el criterio de la fase 3 (residente, intercambio)")
    a = ap.parse_args()

    fallos, p2 = [], {"cheap": [], "cheap_use": []}
    for log in a.logs:
        rows, alive, _ev, _info = ledger.parse(log)
        cols = ledger.series(rows)
        name = os.path.basename(os.path.dirname(os.path.abspath(log))) or log
        line = [f"{name}:"]
        for c in p2:
            pts = [(t, v) for t, v in cols.get(c, []) if a.desde * 60 <= t <= a.hasta * 60]
            s = theil_sen(pts)
            if s is None:
                line.append(f"{c} sin datos")
                continue
            p2[c].append(s)
            line.append(f"{c} {s:+.2f} MiB/min")
        # P5: mayor petición contigua y fallos (máximos de todas las líneas), hueco mínimo en carrera
        req = failed = 0
        with open(log, errors="replace") as f:
            for ln in f:
                m = RE_CONTIG.search(ln)
                if m:
                    req = max(req, int(m.group(1)), int(m.group(3)))
                    failed = max(failed, int(m.group(2)) + int(m.group(4)))
        lg = [v for t, v in cols.get("largest", []) if t >= a.carrera]
        need = max(2 * req, 64)
        if lg:
            hmin = min(lg)
            line.append(f"hueco mín {hmin:.0f} MiB, exige {need} (petición {req}), fallos contiguos {failed}")
            if hmin < need:
                fallos.append(f"P5 {name}: hueco mínimo {hmin:.0f} MiB < {need} MiB (2 x {req}, mínimo 64)")
        else:
            line.append("hueco sin datos")
        if failed:
            fallos.append(f"P5 {name}: {failed} peticiones contiguas fallidas")
        if a.p3:
            live, parked = dict(cols.get("live", [])), dict(cols.get("parked", []))
            res = [(t, live[t] + parked.get(t, 0)) for t in sorted(live) if t >= a.carrera]
            if res:
                rmax = max(v for _, v in res)
                rs = theil_sen([(t, v) for t, v in res if t >= a.desde * 60])
                line.append(f"residente máx {rmax:.0f} MiB, pendiente {rs if rs is not None else 0:+.2f}")
                # (28/11) el residente ya no decide el cierre: el juego llena su pool de texturas (p285);
                # se escribe para seguirlo

            fr = [v for t, v in cols.get("free", []) if t >= a.carrera]
            if fr and min(fr) < 1500:
                fallos.append(f"P3 {name}: libre mínimo {min(fr):.0f} MiB < 1.500")
            sw = []
            with open(log, errors="replace") as f:
                for ln in f:
                    m = RE_SWAP.search(ln)
                    if m:
                        sw.append(tuple(float(x) for x in m.groups()))
            if not sw:
                fallos.append(f"P3 {name}: sin líneas del almacén de intercambio (¿ps5_swap = 0?)")
            else:
                dur = max((t for t, _ in cols.get("free", [(0, 0)])), default=0) / 60.0
                per_min = sw[-1][2] / dur if dur > 0 else 0
                line.append(f"intercambio {sw[-1][0]:.0f} MiB fuera, {per_min:.1f} relecturas/min, peor {sw[-1][3]:.2f} ms, "
                            f"{sw[-1][4]:.0f} malas")
                if per_min >= 5:
                    fallos.append(f"P3 {name}: {per_min:.1f} relecturas del intercambio por minuto (>= 5)")
                if sw[-1][4]:
                    fallos.append(f"P3 {name}: {sw[-1][4]:.0f} lecturas malas del intercambio")
        print("  ".join(line))
    for c, v in p2.items():
        if not v:
            fallos.append(f"P2: {c} sin datos")
            continue
        med = statistics.median(v)
        print(f"P2 {c}: mediana {med:+.2f} MiB/min de {len(v)} partidas (exige <= {a.max:.2f}"
              f"{'; la hoja pide 3' if len(v) < 3 else ''})")
        if med > a.max:
            fallos.append(f"P2: {c} mediana {med:+.2f} MiB/min > {a.max:.2f}")
    if len(a.logs) < 3:
        fallos.append(f"P2: {len(a.logs)} partidas; la hoja pide 3 GP de 60 min con el mismo binario")
    print("\n" + ("PASA" if not fallos else "FALLA:\n  - " + "\n  - ".join(fallos)))
    return 0 if not fallos else 1


if __name__ == "__main__":
    sys.exit(main())
