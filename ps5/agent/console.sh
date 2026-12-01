#!/usr/bin/env bash
# Talks to the console's control agent (ps5/agent/ps5vkctl.c, port 9111) and loads it through the ELF loader (9021).
#   ps5/agent/console.sh load                     send the agent (once per console boot)
#   ps5/agent/console.sh ping|status|procs|users  ask it
#   ps5/agent/console.sh launch|kill|restart [ID] the title (default PPSA99180, Port World)
# PS5=<ip> overrides 192.168.1.100. The agent refuses to close any title but the one really running.
set -euo pipefail
ps5=${PS5:-192.168.1.100}
cmd=${1:?uso: console.sh load|ping|status|procs|users|launch|kill|restart [TITLEID]}
id=${2:-PPSA99180}
case $cmd in
    load)
        elf=/Volumes/MKWBUILD/port-build/ps5/agent/ps5vkctl.elf
        [[ -f $elf ]] || { echo "falta $elf (ps5/toolchain/run.sh bash /work/ps5/agent/build.sh)" >&2; exit 2; }
        if printf 'ping\n' | nc -G 3 -w 5 "$ps5" 9111 2>/dev/null | grep -q '^ok'; then echo "ya cargado"; exit 0; fi
        nc -G 5 -w 5 "$ps5" 9021 < "$elf" >/dev/null; sleep 3
        printf 'ping\n' | nc -G 5 -w 10 "$ps5" 9111 ;;
    launch | kill | restart) printf '%s %s\n' "$cmd" "$id" | nc -G 5 -w 190 "$ps5" 9111 ;;
    *) printf '%s\n' "$cmd" | nc -G 5 -w 25 "$ps5" 9111 ;;
esac
