#!/usr/bin/env bash
# Builds the console's control agent (ps5vkctl, from PS5_Vulkan's payload/ps5vkctl, GPL-3.0-or-later) with the payload
# SDK, inside the toolchain container:   ps5/toolchain/run.sh bash /work/ps5/agent/build.sh
# Out: /work/port/build/ps5/agent/ps5vkctl.elf. Load it once per console boot: ps5/agent/console.sh load.
set -euo pipefail
sdk=${PS5_PAYLOAD_SDK:-/tc/deps/ps5-payload-sdk}
out=/work/port/build/ps5/agent
mkdir -p "$out"
"$sdk/bin/prospero-clang" -std=c11 -O2 -g -Wall -Wextra -Werror -o "$out/ps5vkctl.elf" /work/ps5/agent/ps5vkctl.c \
    -lSceSystemService -lSceUserService -lpthread
ls -l "$out/ps5vkctl.elf"
