# ps5/

Lo propio de la consola (fases 3 a 7 de `docs/HOJA_DE_RUTA.md`): build cruzado, `sce_sys/`, empaquetado, despliegue y
herramientas de prueba. La capa de plataforma en sí vive dentro del port: `port/runtime/platform/ps5*.c`.

Licencia de lo que se escriba aquí tomando como molde Longshot PS5 o PS5_Vulkan: GPL-3.0-or-later.

## Revisiones fijadas

| Pieza | Revisión | De dónde sale |
|---|---|---|
| mkw-recomp (`port/`) | `v0.1.13`, commit `bd367ee27338` | importado el 2026-11-16 con `git archive` desde `work/refs/mkw-recomp` |
| PS5_Vulkan | `7f492b4c` | `work/refs/ps5-vulkan`; la que Longshot PS5 usa |
| PS5_Mesa | `0f86253f674c425052948eb3cb116c81e646a734` | fijada por PS5_Hookshot beta.2 (`work/refs/ps5-longshot/ps5/README.md`) |
| PS5_PayloadSDK | `55a2de04e3364f0a6c8d6c337dc95436cf091ef0` | ídem |
| ps5-payload-dev/sdk | `v0.42` (prospero-clang 18, lld) | README de PS5_Vulkan |

## Actualizar `port/` a una versión nueva de mkw-recomp

1. `git -C work/refs/mkw-recomp fetch --tags && git -C work/refs/mkw-recomp checkout <versión>`.
2. Guardar nuestros cambios sobre `port/` como parche: `git diff <commit de la importación anterior> -- port > work/reports/port_local.patch`.
3. Sustituir `port/` por `git -C work/refs/mkw-recomp archive <versión> | tar -x -C port` (con `port/` vacío), reaplicar el parche, resolver conflictos.
4. Repetir las comprobaciones de las fases 1 y 5 y apuntar la versión en esta tabla y en el log.

Regla: nuestros añadidos a `port/` van en **archivos nuevos** siempre que se pueda (`ps5*.c`, destino `ps5` del build), y los cambios a
archivos de mkw-recomp, pequeños y marcados con `/* (ps5) … */`, para que este paso sea barato.
