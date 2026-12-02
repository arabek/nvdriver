#!/usr/bin/env python3
"""Offline tests for check_native_shader, check_system_memory_abi,
check_ramin_oracle, check_root_migration_oracle, and generate_abi.
"""
import contextlib
import importlib.util
import io
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ROOT / rel)
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


class NativeShaderAndAbiToolsTest(unittest.TestCase):
    def test_native_shader_fallback_elf_parser_detects_tampered_embedded_binary(self):
        mod = _load("check_native_shader", "tools/check_native_shader.py")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            checkpoint = Path("reports/checkpoints/native-hello-baseline-2da2fe783377")
            for rel in (
                checkpoint / "reports/native-hello-original-580/validation.json",
                checkpoint / "target/hardware-hello/native_hello.sm70.cubin",
                Path("tests/hardware/native_hello.cu"),
                Path("src/nvidia/src/compute/native_hello_sm70.bin"),
            ):
                dst = root / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(ROOT / rel, dst)

            with (
                mock.patch.object(mod, "ROOT", root),
                mock.patch.object(mod, "BASELINE", root / checkpoint),
                contextlib.redirect_stdout(io.StringIO()),
            ):
                # Real cubin passes via stdlib ELF64 fallback even under python3 -O.
                mod.main()

                # Corrupting the embedded binary must fail even under python3 -O.
                emb = root / "src/nvidia/src/compute/native_hello_sm70.bin"
                data = bytearray(emb.read_bytes())
                data[0] ^= 0xFF
                emb.write_bytes(bytes(data))
                with self.assertRaisesRegex(SystemExit, "differs from baseline cubin"):
                    mod.main()

    def test_system_memory_abi_portable_discovery(self):
        mod = _load("check_system_memory_abi", "tools/check_system_memory_abi.py")
        with tempfile.TemporaryDirectory() as tmp:
            sdk_inc = Path(tmp) / "src/common/sdk/nvidia/inc"
            sdk_inc.mkdir(parents=True)
            (sdk_inc / "nvos.h").write_text("/* stub */\n", encoding="utf-8")
            with mock.patch.dict(os.environ, {"NV_RS_OPEN_GPU_SRC": tmp}, clear=True):
                self.assertEqual(mod.find_sdk_include_dir(), sdk_inc)
            missing = str(Path(tmp) / "missing")
            with mock.patch.dict(
                os.environ,
                {"NV_RS_OPEN_GPU_SRC": missing, "NV_RS_ANALYSIS_ROOT": missing},
                clear=True,
            ):
                with self.assertRaisesRegex(SystemExit, "nvos.h"):
                    mod.find_sdk_include_dir()

    def test_ramin_and_root_migration_portable_discovery(self):
        ramin = _load("check_ramin_oracle", "tools/check_ramin_oracle.py")
        root_mig = _load("check_root_migration_oracle", "tools/check_root_migration_oracle.py")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "src"
            for rel in list(ramin.REQUIRED_REL) + [root_mig.VASPACE_REL]:
                p = src / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text("", encoding="utf-8")
            with mock.patch.dict(os.environ, {"NV_RS_OPEN_GPU_SRC": tmp}, clear=True):
                self.assertEqual(ramin.find_open_gpu_src(), src)
                self.assertEqual(root_mig.find_gpu_vaspace_source(), src / root_mig.VASPACE_REL)

            missing = str(Path(tmp) / "missing")
            with mock.patch.dict(
                os.environ,
                {"NV_RS_OPEN_GPU_SRC": missing, "NV_RS_ANALYSIS_ROOT": missing},
                clear=True,
            ):
                with self.assertRaisesRegex(SystemExit, "RAMIN sources"):
                    ramin.find_open_gpu_src()
                with self.assertRaisesRegex(SystemExit, "gpu_vaspace.c"):
                    root_mig.find_gpu_vaspace_source()

    def test_generate_abi_portable_rustfmt_resolution(self):
        mod = _load("generate_abi", "tools/generate_abi.py")
        with mock.patch.dict(os.environ, {"RUSTFMT": "/custom/rustfmt"}, clear=True):
            self.assertEqual(mod.find_rustfmt(), "/custom/rustfmt")
        with tempfile.TemporaryDirectory() as tmp:
            fake = Path(tmp) / "bin/rustfmt"
            fake.parent.mkdir(parents=True)
            fake.write_text("", encoding="utf-8")
            with (
                mock.patch.dict(os.environ, {"CARGO_HOME": tmp}, clear=True),
                mock.patch.object(shutil, "which", return_value=None),
            ):
                self.assertEqual(mod.find_rustfmt(), str(fake))


if __name__ == "__main__":
    unittest.main()
