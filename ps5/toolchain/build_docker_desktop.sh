#!/usr/bin/env bash
# Compila incrementalmente el runtime PS5 y enlaza eboot.bin usando Docker Desktop y volúmenes Linux ext4
# superpuestos sobre /Volumes/MKWBUILD montado en solo lectura (:ro), sin tocar /Volumes/MKWBUILD.
# Uso:
#   ps5/toolchain/build_docker_desktop.sh [work/referencias/p290-mesa7523/eboot.bin] [libvulkan_radeon.ps5.a.mesa7523]
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:/Applications/Docker.app/Contents/Resources/bin:$PATH"
export DOCKER_HOST="unix://$HOME/.docker/run/docker.sock"
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd)
out_eboot=${1:-"$here/work/scratch/eboot.bin"}
radv_name=${2:-libvulkan_radeon.ps5.a.mesa7523}

[[ -d /Volumes/MKWBUILD/ps5tc ]] || {
    echo "falta /Volumes/MKWBUILD (hdiutil attach /Volumes/WORK/MKWBUILD.sparsebundle -readonly)" >&2
    exit 1
}
if ! docker info >/dev/null 2>&1; then
    open -g -a Docker || true
    for _ in $(seq 1 30); do docker info >/dev/null 2>&1 && break; sleep 2; done
fi
if ! docker image inspect mkwps5-toolchain:latest >/dev/null 2>&1; then
    docker build -t mkwps5-toolchain -f "$here/ps5/container/Dockerfile.toolchain" "$here/ps5/container"
fi
for v in mkwps5-rw-obj mkwps5-rw-ps5 mkwps5-rw-vkbuild mkwps5-ccache; do
    docker volume inspect "$v" >/dev/null 2>&1 || docker volume create "$v" >/dev/null
done
docker run --rm -v /Volumes/MKWBUILD:/ro:ro -v mkwps5-rw-obj:/dst_obj -v mkwps5-rw-vkbuild:/dst_vk mkwps5-toolchain bash -c '
    [ -f /dst_obj/build.ninja ] || cp -a /ro/port-build/obj-ps5/. /dst_obj/
    [ -x /dst_vk/host/ps5-native-tool ] || cp -a /ro/ps5tc/projects/PS5_Vulkan/build/. /dst_vk/
'
mkdir -p "$(dirname "$out_eboot")"
rel_out=${out_eboot#"$here/"}
docker run --rm -v "$here:/work" -v /Volumes/MKWBUILD/ps5tc:/tc:ro -v /Volumes/MKWBUILD/port-build:/work/port/build:ro \
    -v /Volumes/MKWBUILD:/out:ro -v mkwps5-rw-obj:/work/port/build/obj-ps5 -v mkwps5-rw-ps5:/work/port/build/ps5 \
    -v mkwps5-rw-vkbuild:/tc/projects/PS5_Vulkan/build -v mkwps5-ccache:/root/.cache \
    mkwps5-toolchain bash -c "
        set -euo pipefail
        ninja -f /work/port/build/obj-ps5/build.ninja -j 6
        RADV_ARCHIVE=/tc/projects/PS5_Vulkan/.deps/native/radv-release/lib/$radv_name bash /work/ps5/toolchain/link_title.sh
        cp /work/port/build/ps5/title/PPSA99180/eboot.bin '/work/$rel_out'
        sha256sum '/work/$rel_out'
    "
