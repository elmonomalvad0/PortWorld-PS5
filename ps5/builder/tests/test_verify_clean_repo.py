#!/usr/bin/env python3
"""Tests unitarios con datos 100% sintéticos para ps5/builder/verify_clean_repo.py.

Comprueba los 5 puntos críticos:
1. Comprobación obligatoria de símbolos con llvm-nm / nm (falla si no existe el binario nm; detecta símbolos
   levantados `f_700*` tanto en `.o` sueltos como en miembros dentro de un archivo `.a`).
2. Búsqueda de FORBIDDEN_BYTES (`build_id` de 1.8.0 y 1.0.0) en todo el archivo, incluyendo cuando cae justo en la
   frontera entre dos bloques de lectura (> 256 KiB).
3. Bloqueo de C generado (`main_*.c`, `sdk_*.c`, `subsdk0_*.c`, `subsdk1_*.c`, `layout.h`, `layout.json`, `patches.h`
   y cualquier `.c` que defina `f_7[0-9a-f]{9}(`) y de shaders SPIR-V (`.spv` o magia `03 02 23 07`), permitiendo
   solo un SPIR-V sintético cuyo SHA-256 esté en la lista blanca explícita.
4. Bloqueo de `main`, `sdk`, `subsdk0`, `subsdk1`, `main.npdm`, `rtld` y cabeceras `NSO0` / `NRO0`.
5. Inspección recursiva dentro de archivos comprimidos (`.zip`, `.tar.zst`) y dentro del bloque Zstd adjunto al final
   de un ejecutable único `.exe` con cola `PWBLDR01`.
"""
from __future__ import annotations

import hashlib
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import verify_clean_repo as vcr  # noqa: E402


def compile_synthetic_obj_and_archive(tmp: Path, symbol_name: str) -> tuple[Path, Path]:
    """Compila un .c sintético de 1 línea con el símbolo indicado a .o y lo empaqueta en un .a."""
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    ar = shutil.which("llvm-ar") or shutil.which("ar")
    if not cc or not ar:
        raise unittest.SkipTest("No hay compilador C o ar en el entorno de test")
    c_file = tmp / "synth.c"
    o_file = tmp / "synth.o"
    a_file = tmp / "libsynth.a"
    c_file.write_text(f"int {symbol_name}(void) {{ return 42; }}\n", encoding="utf-8")
    subprocess.run([cc, "-c", str(c_file), "-o", str(o_file)], check=True)
    c_file.unlink()
    subprocess.run([ar, "rcs", str(a_file), str(o_file)], check=True)
    return o_file, a_file


def make_zstd_bytes(raw_bytes: bytes) -> bytes:
    try:
        import zstandard as zstd  # type: ignore
        return zstd.ZstdCompressor().compress(raw_bytes)
    except ImportError:
        pass
    zstd_bin = shutil.which("zstd")
    if not zstd_bin:
        raise unittest.SkipTest("No hay zstandard ni binario zstd disponible")
    proc = subprocess.run([zstd_bin, "-q", "-c"], input=raw_bytes, stdout=subprocess.PIPE, check=True)
    return proc.stdout


class TestVerifyCleanRepo(unittest.TestCase):
    def test_clean_directory_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "readme.txt").write_text("Runtime libre sin datos del juego.\n", encoding="utf-8")
            (root / "helper.c").write_text("int rt_helper_init(void) { return 0; }\n", encoding="utf-8")
            o_file, a_file = compile_synthetic_obj_and_archive(root, "rt_clean_symbol")
            self.assertTrue(o_file.is_file() and a_file.is_file())
            vcr.verify_directory_clean(root)

    def test_1_missing_llvm_nm_fails_closed(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "ok.txt").write_text("ok\n", encoding="utf-8")
            orig_which = shutil.which
            try:
                shutil.which = lambda _name: None  # type: ignore[assignment]
                with self.assertRaises(RuntimeError):
                    vcr.verify_directory_clean(root, llvm_nm= root / "nonexistent_llvm_nm")
            finally:
                shutil.which = orig_which

    def test_1_lifted_symbol_in_o_and_a_member_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            o_file, a_file = compile_synthetic_obj_and_archive(tmp, "f_7000123400")
            # Caso 1a: objeto .o con símbolo f_7000123400
            dir_o = tmp / "case_o"
            dir_o.mkdir()
            shutil.copy2(o_file, dir_o / "chunk.o")
            with self.assertRaises(SystemExit):
                vcr.verify_directory_clean(dir_o)

            # Caso 1b: archivo estático .a con un miembro que define f_7000123400
            dir_a = tmp / "case_a"
            dir_a.mkdir()
            shutil.copy2(a_file, dir_a / "libmkw_runtime.a")
            with self.assertRaises(SystemExit):
                vcr.verify_directory_clean(dir_a)

    def test_2_forbidden_build_id_anywhere_in_file_blocked(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            # Colocar el build_id d00e4f399e411d06 cruzando exactamente la frontera del bloque de 256 KiB
            boundary_offset = 256 * 1024 - 3
            blob = b"A" * boundary_offset + bytes.fromhex("d00e4f399e411d06") + b"B" * 1024
            (root / "data.bin").write_bytes(blob)
            with self.assertRaises(SystemExit):
                vcr.verify_directory_clean(root)

    def test_3_generated_c_and_spirv_blocked_with_whitelist(self) -> None:
        for bad_name in ("main_001.c", "sdk_000.c", "subsdk0_01.c", "subsdk1_02.c", "layout.h", "layout.json", "patches.h"):
            with tempfile.TemporaryDirectory() as td:
                root = Path(td)
                (root / bad_name).write_text("// generated\n", encoding="utf-8")
                with self.assertRaises(SystemExit, msg=f"Debería bloquear {bad_name}"):
                    vcr.verify_directory_clean(root)

        # C con nombre inocente pero que define una función levantada f_7[0-9a-f]{9}(
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            (root / "innocent.c").write_text("void f_7001a2b3c4(void *c) {}\n", encoding="utf-8")
            with self.assertRaises(SystemExit):
                vcr.verify_directory_clean(root)

        # SPIR-V por magia 03 02 23 07 sin extensión .spv -> bloqueado si no está en la lista blanca; permitido si su SHA-256 está en la lista blanca
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            spv_bytes = b"\x03\x02\x23\x07\x00\x01\x00\x00\x00\x00\x00\x00"
            spv_hash = hashlib.sha256(spv_bytes).hexdigest()
            (root / "shader.bin").write_bytes(spv_bytes)
            with self.assertRaises(SystemExit):
                vcr.verify_directory_clean(root)
            # Con el SHA-256 en la lista blanca explícita del runtime debe pasar
            vcr.verify_directory_clean(root, allowed_spv_sha256={spv_hash})

    def test_4_forbidden_filenames_and_nso_nro_magics_blocked(self) -> None:
        for fname in ("main", "sdk", "subsdk0", "subsdk1", "main.npdm", "rtld", "eboot.bin"):
            with tempfile.TemporaryDirectory() as td:
                root = Path(td)
                (root / fname).write_bytes(b"dummy")
                with self.assertRaises(SystemExit, msg=f"Debería bloquear {fname}"):
                    vcr.verify_directory_clean(root)

        for magic in (b"NSO0", b"NRO0"):
            with tempfile.TemporaryDirectory() as td:
                root = Path(td)
                (root / "module.bin").write_bytes(magic + b"\x00" * 64)
                with self.assertRaises(SystemExit, msg=f"Debería bloquear magia {magic!r}"):
                    vcr.verify_directory_clean(root)

    def test_5_hidden_inside_zip_tar_zst_and_onefile_exe_blocked(self) -> None:
        # 5a: archivo prohibido escondido dentro de un .zip
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            zpath = root / "bundle.zip"
            with zipfile.ZipFile(zpath, "w") as zf:
                zf.writestr("nested/dir/main_042.c", "int x = 0;\n")
            with self.assertRaises(SystemExit):
                vcr.verify_directory_clean(root)

        # 5b: archivo con build_id 1.0.0 escondido dentro de un .tar.zst
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            raw_tar = root / "inner.tar"
            secret = root / "secret.bin"
            secret.write_bytes(b"hello" + bytes.fromhex("9e244438c3d8ef1c") + b"world")
            with tarfile.open(raw_tar, "w") as tf:
                tf.add(secret, arcname="deep/secret.bin")
            zst_bytes = make_zstd_bytes(raw_tar.read_bytes())
            raw_tar.unlink()
            secret.unlink()
            (root / "kit.tar.zst").write_bytes(zst_bytes)
            with self.assertRaises(SystemExit):
                vcr.verify_directory_clean(root)

        # 5c: paquete final .exe de un solo archivo (§11.5) con cola PWBLDR01 que esconde un NRO0 dentro de su payload Zstd
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            raw_tar = root / "payload.tar"
            bad_mod = root / "plugin.bin"
            bad_mod.write_bytes(b"NRO0" + b"\x00" * 32)
            with tarfile.open(raw_tar, "w") as tf:
                tf.add(bad_mod, arcname="kit/plugin.bin")
            zst_payload = make_zstd_bytes(raw_tar.read_bytes())
            raw_tar.unlink()
            bad_mod.unlink()

            stub = b"MZ" + b"\x90" * 126
            payload_offset = len(stub)
            footer = struct.pack("<Q8s", payload_offset, b"PWBLDR01")
            exe_path = root / "PortWorld-FPKG-Builder.exe"
            exe_path.write_bytes(stub + zst_payload + footer)
            with self.assertRaises(SystemExit):
                vcr.verify_directory_clean(exe_path)


if __name__ == "__main__":
    unittest.main()
