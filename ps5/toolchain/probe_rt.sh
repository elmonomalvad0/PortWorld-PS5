#!/usr/bin/env bash
# Sonda de la fase 4: compila (solo sintaxis) cada fuente del runtime con el compilador del SDK de PS5.
# Uso (desde el Mac): docker run --rm -v "$PWD:/work" -v /Volumes/MKWBUILD/port-build:/work/port/build -v /Volumes/MKWBUILD/ps5tc:/tc \
#   mkwps5-toolchain bash /work/ps5/toolchain/probe_rt.sh   (resultado en /tc/mkw/probe/res.tsv). Cabeceras de anfitrión solo para la sintaxis
# (zstd, xxhash, opus, vpx) en /tc/mkw/hostinc: en la PS5 esas bibliotecas habrá que construirlas.
set -u
SDK=/tc/deps/ps5-payload-sdk; RT=/work/port/runtime; OUT=/tc/mkw/probe; mkdir -p $OUT; : > $OUT/res.tsv
INC=$(find $RT -name '*.h' -printf '%h\n' | sort -u | sed 's/^/-I/' | tr '\n' ' ')
VMA=$(ls -d /work/port/build/obj-x86_64/rt 2>/dev/null)
FLAGS="-fsyntax-only -O2 -march=znver2 -fno-strict-aliasing -DRT_GAME_ID=\"x\" $INC -I/work/port/build/generated -I/work/port/build/obj-x86_64/rt -I/work/port/build/vma -I$RT/third_party -I$RT -I/tc/deps/cpm/vulkanheaders/v1.4.345/include -I/tc/mkw/hostinc -I/tc/deps/cpm/vulkanmemoryallocator/v3.3.0/include"
find $RT \( -name '*.c' -o -name '*.cpp' \) | grep -vE '/platform/(linux|win32)|_win\.|/ui/launcher/' | sort > $OUT/list.txt
while read -r f; do
  if [[ $f == *.cpp ]]; then cc="$SDK/bin/prospero-clang++ -std=c++17"; else cc="$SDK/bin/prospero-clang -std=gnu11"; fi
  if err=$($cc $FLAGS -c "$f" 2>&1 >/dev/null); then echo -e "ok\t$f" >> $OUT/res.tsv
  else first=$(grep -m1 -E "error:" <<<"$err" | sed 's/.*error: //'); echo -e "err\t$f\t$first" >> $OUT/res.tsv; fi
done < $OUT/list.txt
echo "total $(wc -l < $OUT/list.txt), ok $(grep -c ^ok $OUT/res.tsv), err $(grep -c ^err $OUT/res.tsv)"
