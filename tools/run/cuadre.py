"""Cuadre de memoria de la fase 0 (hoja de ruta de memoria).

Con las líneas `mem: cuadre` (p226 en adelante; ps5_mem.c ps5_cuadre_log), todas las partidas se tomaron en el mismo
instante por un solo hilo: directa = libre + juego (ub) + RADV + montón C + zpool directo + spare + lastre + memoria compartida
comprometida + resto;
flexible = libre + ocupada, y la ocupada se reparte con el recorrido de sceKernelVirtualQuery (bytes comprometidos como
flexible y como pila, por nombre). Criterio de cierre: la suma de partidas con dueño más el libre da 12.016 + 720 MiB
con un error de ±150.

Sin líneas `mem: cuadre` (logs anteriores a p226) hace el cálculo antiguo con muestras desfasadas, solo orientativo.

Uso: python3 tools/run/cuadre.py <udp.log> [--nombres]
"""
import re
import sys

L = open(sys.argv[1], errors="replace").read().splitlines()
show_names = "--nombres" in sys.argv

NUM = r"(\d+)"
rx = re.compile(
    r"mem: cuadre (\S+) t=(\d+): direct total (\d+) free (\d+) \(largest (\d+)\) = game_ub (\d+) \+ radv (\d+) "
    r"\(failed \d+\) \+ heap_c (\d+) \(in use (\d+), peak (\d+), segs \d+, arenas \d+, libc fallbacks (\d+)\) \+ "
    r"zpool_dir (\d+) \+ spare (\d+) \+ ballast (\d+); shm committed (\d+) objects (\d+) views (\d+) ranges (\d+); "
    r"flexible configured (\d+) free (\d+), zpool_flex (\d+); mapped committed: flexible (\d+) direct (\d+) "
    r"stack (\d+) other (\d+) \(reserved (\d+), (\d+) mappings\); took ([\d.]+) \+ ([\d.]+) ms")
rows = []
names = {}
for l in L:
    m = rx.search(l)
    if m:
        g = m.groups()
        v = dict(zip(["tag", "t", "dtot", "dfree", "dlarge", "ub", "radv", "heap", "heap_use", "heap_peak", "fallbacks",
                      "zdir", "spare", "ballast", "shm", "shm_obj", "shm_views", "shm_ranges", "fconf", "ffree", "zflex",
                      "m_flex", "m_dir", "m_stack", "m_other", "reserved", "maps", "took1", "took2"], g))
        for k in v:
            if k != "tag": v[k] = float(v[k])
        rows.append(v)
        continue
    m = re.search(r"mem: cuadre (\S+) names (\w+):(.*)", l)
    if m:
        names[(m.group(1), m.group(2), len(rows))] = m.group(3).strip()

if not rows:
    # cálculo antiguo, orientativo (muestras desfasadas)
    radv = None; flex = None; out = []; t = 0
    for l in L:
        m = re.search(r"mem: ledger radv frame (\d+): (.*)", l)
        if m:
            radv = sum(int(x) for x in re.findall(r"\w+ \d+ (\d+) \(peak", m.group(2)))
        m = re.search(r"alive ([\d.]+) s.*flexible free (\d+) MiB", l)
        if m: t = float(m.group(1)); flex = int(m.group(2))
        m = re.search(r"reclaim: .*pin (\d+) MiB \(zpool flex (\d+) \+ dir (\d+).*heap (\d+)/(\d+) MiB.*ub (\d+) MiB.*free (\d+) MiB \(largest", l)
        if m and radv is not None and flex is not None:
            pin, zf, zd, hu, hm, ub, fr = map(int, m.groups())
            held = 12016 - fr
            out.append((t, held, ub, radv, hm, zd, held - ub - radv - zd, 720 - flex, zf))
    print("(sin líneas 'mem: cuadre': cálculo antiguo con muestras desfasadas, solo orientativo)")
    print("  t(s)  directa_ocupada  juego(ub)  radv  montón  zpool_dir  directa_sin_explicar | flex_ocupada zpool_flex")
    for i, r in enumerate(out):
        if i % max(1, len(out) // 14) == 0 or i == len(out) - 1:
            print("%6.0f %10d %10d %7d %6d %8d %12d          | %6d %6d" % r)
    sys.exit(0)

print("Cuadre con muestras simultáneas (MiB). Directa: ocupada = total - libre; con dueño = ub + RADV + montón C + "
      "zpool directo + spare + lastre + memoria compartida comprometida.")
print("Flexible: ocupada = configurada - libre; con dueño = comprometida como flexible + pila (sceKernelVirtualQuery).")
print(" momento     t | directa ocupada  con_dueño  sin_dueño | flexible ocupada  con_dueño  sin_dueño | total sin dueño "
      "| montón_C  shm_comm  tardó(ms)")
worst = 0
for v in rows:
    d_used = v["dtot"] - v["dfree"]
    # la memoria compartida comprometida (ps5_vrange_commit de libps5platform) es directa: p226 mostró la flexible
    # entera con dueño en el recorrido (ejecutable 390 MiB + anónimos + libc.prx + pila) y la biblioteca solo pide al
    # núcleo directa o anónima (flexible); con ella, la directa mapeada coincide con los dueños al MiB (10.715/10.714)
    d_own = v["ub"] + v["radv"] + v["heap"] + v["zdir"] + v["spare"] + v["ballast"] + v["shm"]
    f_used = v["fconf"] - v["ffree"]
    f_own = v["m_flex"] + v["m_stack"]
    rest = (d_used - d_own) + (f_used - f_own)
    worst = max(worst, abs(rest))
    print("%8s %5d | %12.0f %10.0f %10.0f | %13.0f %10.0f %10.0f | %10.0f      | %8.0f %8.0f  %5.0f+%-5.0f" % (
        v["tag"], v["t"], d_used, d_own, d_used - d_own, f_used, f_own, f_used - f_own, rest, v["heap"], v["shm"],
        v["took1"], v["took2"]))
v = rows[-1]
print("\nÚltima línea: directa total %.0f, flexible configurada %.0f; mapeos comprometidos: flexible %.0f, directa %.0f, "
      "pila %.0f, otra %.0f, reservado %.0f (%.0f mapeos); caídas del montón a libc: %.0f" % (
          v["dtot"], v["fconf"], v["m_flex"], v["m_dir"], v["m_stack"], v["m_other"], v["reserved"], v["maps"],
          v["fallbacks"]))
if show_names:
    for (tag, cls, i), s in names.items():
        print("  %-7s %-8s %s" % (tag, cls, s))
print("\nVEREDICTO: %s (peor resto %.0f MiB; criterio ±150)" % ("CUADRA" if worst <= 150 else "NO CUADRA", worst))
sys.exit(0 if worst <= 150 else 1)
