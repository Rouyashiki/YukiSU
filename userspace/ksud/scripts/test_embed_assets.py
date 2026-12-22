#!/usr/bin/env python3

import hashlib
import lzma
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


SCRIPT = Path(__file__).with_name("embed_assets.py")


def extract_array(source: str, name: str) -> bytes:
    match = re.search(
        rf"static const unsigned char {re.escape(name)}\[\] = \{{(.*?)\n\}};",
        source,
        re.DOTALL,
    )
    if not match:
        raise AssertionError(f"array not found: {name}")
    return bytes(int(value, 16) for value in re.findall(r"0x([0-9a-f]{2})", match.group(1)))


class EmbedAssetsTest(unittest.TestCase):
    def test_busybox_cannot_be_embedded(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            assets = root / "assets"
            assets.mkdir()
            generated = root / "assets_data.cpp"
            for name in ("busybox", "libbusybox.so"):
                with self.subTest(name=name):
                    binary = assets / name
                    binary.write_bytes(b"\x7fELF")
                    result = subprocess.run(
                        [sys.executable, str(SCRIPT), str(assets), str(generated)],
                        capture_output=True,
                    )
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(b"BusyBox must be packaged by the Manager", result.stderr)
                    self.assertFalse(generated.exists())
                    binary.unlink()

    def test_assets_without_lkms_use_solid_payload_pack(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            assets = root / "assets"
            assets.mkdir()
            payload = b"ordinary asset" * 128
            (assets / "payload.bin").write_bytes(payload)
            generated = root / "assets_data.cpp"

            subprocess.run(
                [sys.executable, str(SCRIPT), str(assets), str(generated)],
                check=True,
                capture_output=True,
                text=True,
            )
            source = generated.read_text(encoding="utf-8")
            self.assertNotIn("asset_lkm_pack_xz", source)
            packed = extract_array(source, "asset_payload_pack_xz")
            self.assertEqual(1, packed[7])
            self.assertEqual(payload, lzma.decompress(packed))
            self.assertEqual(
                hashlib.sha256(payload).digest(),
                extract_array(source, "asset_payload_bin_sha256"),
            )
            self.assertIn(
                f'{{"payload.bin", asset_payload_pack_xz, sizeof(asset_payload_pack_xz), '
                f"{len(payload)}, 0, {len(payload)}, asset_payload_bin_sha256}},",
                source,
            )
            self.assertLess(
                source.index("if (existing_asset_matches(dest_path, *entry))"),
                source.index("unlink(dest_path.c_str());"),
            )
            self.assertIn("(bin_st.st_mode & 07777) != 0755", source)

    def test_lkms_share_one_deterministic_xz_stream(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            assets = root / "assets"
            assets.mkdir()
            common = b"\x7fELF" + b"\0" * 4096 + (b"shared-kernel-symbol\0" * 1024)
            first = common + b"android14" * 512
            second = common + b"android16" * 512
            (assets / "android16-6.12_kernelsu.ko").write_bytes(second)
            (assets / "android14-6.1_kernelsu.ko").write_bytes(first)
            (assets / "installer.sh").write_bytes(b"#!/bin/sh\r\necho ok\r\n")

            generated = root / "assets_data.cpp"
            subprocess.run(
                [sys.executable, str(SCRIPT), str(assets), str(generated)],
                check=True,
                capture_output=True,
                text=True,
            )
            source = generated.read_text(encoding="utf-8")
            first_output = generated.read_bytes()
            subprocess.run(
                [sys.executable, str(SCRIPT), str(assets), str(generated)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(first_output, generated.read_bytes())

            packed = extract_array(source, "asset_lkm_pack_xz")
            self.assertEqual(1, packed[7])
            self.assertEqual(first + second, lzma.decompress(packed))
            self.assertLess(
                len(packed),
                len(lzma.compress(first, preset=6)) + len(lzma.compress(second, preset=6)),
            )
            total_lkm = len(first) + len(second)
            self.assertIn(
                f'{{"android14-6.1_kernelsu.ko", asset_lkm_pack_xz, sizeof(asset_lkm_pack_xz), '
                f"{len(first)}, 0, {total_lkm}, asset_android14_6_1_kernelsu_ko_sha256}},",
                source,
            )
            self.assertIn(
                f'{{"android16-6.12_kernelsu.ko", asset_lkm_pack_xz, sizeof(asset_lkm_pack_xz), '
                f"{len(second)}, {len(first)}, {total_lkm}, asset_android16_6_12_kernelsu_ko_sha256}},",
                source,
            )
            self.assertEqual(
                hashlib.sha256(first).digest(),
                extract_array(source, "asset_android14_6_1_kernelsu_ko_sha256"),
            )
            self.assertEqual(
                hashlib.sha256(second).digest(),
                extract_array(source, "asset_android16_6_12_kernelsu_ko_sha256"),
            )

            expected_script = b"#!/bin/sh\necho ok\n"
            payload_packed = extract_array(source, "asset_payload_pack_xz")
            self.assertEqual(1, payload_packed[7])
            self.assertEqual(expected_script, lzma.decompress(payload_packed))
            self.assertIn(
                f'{{"installer.sh", asset_payload_pack_xz, sizeof(asset_payload_pack_xz), '
                f"{len(expected_script)}, 0, {len(expected_script)}, asset_installer_sh_sha256}},",
                source,
            )
            self.assertEqual(
                hashlib.sha256(expected_script).digest(),
                extract_array(source, "asset_installer_sh_sha256"),
            )

            corrupted = bytearray(packed)
            corrupted[len(corrupted) // 2] ^= 0x80
            with self.assertRaises(lzma.LZMAError):
                lzma.decompress(corrupted)

    def test_payload_pack_groups_by_isa_and_is_deterministic(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            assets = root / "assets"
            assets.mkdir()
            inputs = {
                "libzygisk32.so": b"ELF32-zygisk",
                "zygiskd64": b"ELF64-daemon",
                "ksuinit": b"ELF64-init",
                "libzygisk64.so": b"ELF64-zygisk",
                "zygiskd32": b"ELF32-daemon",
                "installer.sh": b"#!/bin/sh\r\necho install\r\n",
            }
            for name, data in inputs.items():
                (assets / name).write_bytes(data)

            generated = root / "assets_data.cpp"
            subprocess.run(
                [sys.executable, str(SCRIPT), str(assets), str(generated)],
                check=True,
                capture_output=True,
                text=True,
            )
            first_output = generated.read_bytes()
            source = generated.read_text(encoding="utf-8")
            subprocess.run(
                [sys.executable, str(SCRIPT), str(assets), str(generated)],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertEqual(first_output, generated.read_bytes())

            normalized_script = b"#!/bin/sh\necho install\n"
            ordered = [
                ("ksuinit", inputs["ksuinit"]),
                ("libzygisk64.so", inputs["libzygisk64.so"]),
                ("zygiskd64", inputs["zygiskd64"]),
                ("libzygisk32.so", inputs["libzygisk32.so"]),
                ("zygiskd32", inputs["zygiskd32"]),
                ("installer.sh", normalized_script),
            ]
            expected_raw = b"".join(data for _, data in ordered)
            packed = extract_array(source, "asset_payload_pack_xz")
            self.assertEqual(1, packed[7])
            self.assertEqual(expected_raw, lzma.decompress(packed))

            offset = 0
            for name, data in ordered:
                ident = name.replace(".", "_").replace("-", "_")
                self.assertIn(
                    f'{{"{name}", asset_payload_pack_xz, sizeof(asset_payload_pack_xz), '
                    f"{len(data)}, {offset}, {len(expected_raw)}, asset_{ident}_sha256}},",
                    source,
                )
                offset += len(data)


if __name__ == "__main__":
    unittest.main()
