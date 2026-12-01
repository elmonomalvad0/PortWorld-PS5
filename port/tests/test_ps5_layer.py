"""The PS5 platform layer (runtime/platform/ps5*.c, sdl_ps5.c) against an imitation of the console (c/ps5_fake.c).

Why: the layer's logic (futex locks, threads, fibers, the memory model with the console's 16 KiB protection and 64 KiB
backing, the Vulkan jumps, the DualSense mapping, the sound grains) can run without a console; only the console's own
services are imitated. Linux x86-64 only: the fibers and the Vulkan jumps are x86-64 assembly, the imitation uses Linux
calls. SDL3 and Vulkan headers from the system or PW_TEST_INCLUDE (directories separated by ':').
Usage: uv run pytest tests/test_ps5_layer.py
"""

import os
import platform
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[1]
pytestmark = pytest.mark.skipif(
    platform.system() != "Linux" or platform.machine() not in ("x86_64", "AMD64"), reason="Linux x86-64 only"
)
LAYER = ["ps5.c", "ps5_sync.c", "ps5_mem.c", "ps5_vk.c", "sdl_ps5.c"]


@pytest.fixture(scope="module")
def layer(tmp_path_factory: pytest.TempPathFactory) -> Path:
    cc = shutil.which("gcc") or shutil.which("clang") or shutil.which("cc")
    if not cc:
        pytest.skip("no C compiler")
    extra = [p for p in os.environ.get("PW_TEST_INCLUDE", "").split(":") if p]
    if not any((Path(d) / "SDL3/SDL.h").exists() for d in [*extra, "/usr/include", "/usr/local/include"]):
        pytest.skip("no SDL3 headers")
    exe = tmp_path_factory.mktemp("ps5-layer") / "t_ps5_layer"
    fake = ROOT / "tests/c/ps5_fake"
    inc = [f"-I{fake}", f"-I{ROOT / 'tests/c'}", f"-I{ROOT / 'runtime'}", f"-I{ROOT / 'runtime/platform'}",
           f"-I{ROOT / 'runtime/core/base'}", *(f"-I{d}" for d in extra)]  # fmt: skip
    srcs = [str(ROOT / "runtime/platform" / f) for f in LAYER] + [str(ROOT / "tests/c/ps5_fake.c"),
                                                                  str(ROOT / "tests/c/t_ps5_layer.c")]  # fmt: skip
    subprocess.run([cc, "-std=gnu11", "-O1", "-g", "-fno-omit-frame-pointer", "-include", str(fake / "ps5_linux_uc.h"),
                    *inc, *srcs, "-o", str(exe), "-lpthread", "-lm"], check=True)  # fmt: skip
    return exe


@pytest.mark.parametrize("test", ["sync", "threads", "fibers", "mem", "vk", "pad", "audio"])
def test_layer(layer: Path, test: str) -> None:
    p = subprocess.run([str(layer), test], capture_output=True, text=True, timeout=120)
    assert p.returncode == 0, p.stderr
    assert p.stdout.strip() == f"ok {test}"


def test_vk_stub_names_the_missing_command(layer: Path) -> None:
    p = subprocess.run([str(layer), "vk-stub"], capture_output=True, text=True, timeout=30)
    assert p.returncode == 70
    assert "vk: vkCmdDraw was called before RADV gave its address" in p.stderr
