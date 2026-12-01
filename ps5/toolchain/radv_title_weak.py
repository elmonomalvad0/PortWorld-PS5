# SPDX-License-Identifier: GPL-3.0-or-later (sigue tools/build-radv-title.sh de PS5_Vulkan)
# Uso: python3 radv_title_weak.py <build-radv-title.sh> <copia de salida>
# Copia de build-radv-title.sh con un paso más: referencias débiles sin definir ligadas a 0.
import sys
src = open(sys.argv[1]).read()
old_start = '"$sdk_root/bin/prospero-lld" "${radv_linker_script[@]}" --eh-frame-hdr "${radv_link_flags[@]}" \\\n'
i = src.index(old_start); j = src.index('"$tool" link --in', i)
body = src[i:j].rstrip().replace('--eh-frame-hdr "${radv_link_flags[@]}"', '--eh-frame-hdr "${radv_link_flags[@]}" "$@"')
new = ('link() {\n' + body + '\n}\nlink\n'
 'for library in "$sdk_root"/target/lib/*.so "$work/stubs/libSceAgc.so" "$work/stubs/libSceAgcDriver.so"; do\n'
 '    case ${library##*/} in libkernel_sys.so | libScePosixForWebKit.so) continue ;; esac\n'
 '    "$sdk_root/bin/llvm-nm" -D --defined-only "$library" 2>/dev/null | awk \'{ print $NF }\'\n'
 'done | sort -u > "$work/exported.txt"\n'
 '"$sdk_root/bin/llvm-nm" -D --undefined-only "$work/llvm-pie.elf" |\n'
 '    awk \'$1 == "w" || $1 == "v" { sub(/@.*/, "", $2); print $2 }\' | sort -u |\n'
 '    comm -23 - "$work/exported.txt" | sed \'s/.*/--defsym=&=0/\' > "$work/weak.rsp"\n'
 'echo "débiles ligadas a 0: $(wc -l < "$work/weak.rsp")"\n'
 '[[ ! -s $work/weak.rsp ]] || link @"$work/weak.rsp"\n')
open(sys.argv[2], 'w').write(src[:i] + new + src[j:])
