"""Regression checks for release targets and concurrent model downloads."""

from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from io import BytesIO
import json
from pathlib import Path
import struct
import sys
from tempfile import TemporaryDirectory
from threading import Barrier
from unittest import TestCase, main
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "packaging"))
import assets
from release import matches_target, verify_build


class PackagingChecks(TestCase):
    def test_executable_targets(self):
        elf = bytearray(64)
        elf[:7] = b"\x7fELF\x02\x01\x01"
        struct.pack_into("<HH", elf, 16, 3, 62)
        dos = bytearray(64)
        dos[:2] = b"MZ"
        struct.pack_into("<I", dos, 60, 64)
        pe = dos + b"PE\0\0\x64\x86" + bytes(18) + b"\x0b\x02"
        intel, arm = 0x01000007, 0x0100000C

        def macho(cpu):
            return struct.pack("<IIIIIIII", 0xFEEDFACF, cpu, 0, 8, 0, 0, 0, 0)

        fat = (struct.pack(">II", 0xCAFEBABE, 2) +
               struct.pack(">IIIII", intel, 0, 48, 32, 0) +
               struct.pack(">IIIII", arm, 0, 80, 32, 0) + macho(intel) + macho(arm))
        cases = [
            (elf, {"linux-x86-64"}),
            (pe, {"windows-x86-64"}),
            (macho(intel), {"macos-x86-64"}),
            (macho(arm), {"macos-arm64"}),
            (fat, {"macos-x86-64", "macos-arm64"}),
            (fat[:-1], {"macos-x86-64"}),
            (b"not a binary", set()),
        ]
        targets = ("linux-x86-64", "windows-x86-64", "macos-arm64", "macos-x86-64")
        with TemporaryDirectory() as work:
            binary = Path(work) / "plugin.xpl"
            for contents, expected in cases:
                binary.write_bytes(contents)
                self.assertEqual({target for target in targets if matches_target(binary, target)}, expected)

    def test_build_matches_staged_binaries_and_uses_current_helper(self):
        binaries = ["provider.xpl", "diagnostic.xpl", "xspeak-engine"]
        build_id = "1" * 64

        with TemporaryDirectory() as work:
            root = Path(work)
            (root / binaries[0]).write_bytes(b"provider binary")
            (root / binaries[1]).write_bytes(b"diagnostic binary")
            helper = root / binaries[2]
            helper.write_bytes(f"XSPEAK_BUILD_ID:{build_id}:end".encode("ascii"))

            def write_manifest(version):
                digests = {role: sha256((root / filename).read_bytes()).hexdigest()
                           for role, filename in zip(("provider", "diagnostic", "engine"), binaries)}
                (root / "build-manifest.json").write_text(json.dumps({"version": version, "build_id": build_id, "sha256": digests}),
                                                          encoding="utf-8")

            write_manifest("0.2.0")
            verify_build(root, binaries, "0.2.0")
            with self.assertRaisesRegex(ValueError, "does not match release"):
                verify_build(root, binaries, "0.3.0")
            helper.write_bytes(f"XSPEAK_BUILD_ID:{'2' * 64}:end".encode("ascii"))
            with self.assertRaisesRegex(ValueError, "differs from the CMake install"):
                verify_build(root, binaries, "0.2.0")
            write_manifest("0.2.0")
            with self.assertRaisesRegex(ValueError, "built from different sources"):
                verify_build(root, binaries, "0.2.0")

    def test_concurrent_downloads_of_one_asset(self):
        data = b"synthetic model contents"
        row = {"path": "model/asset", "url": "https://example.invalid/asset",
               "sha256": sha256(data).hexdigest(), "bytes": len(data)}
        opened = Barrier(2, timeout=5)

        class Download(BytesIO):
            def read(self, size=-1):
                if not self.tell():
                    opened.wait()
                return super().read(size)

        with TemporaryDirectory() as work, patch.object(assets, "urlopen", side_effect=lambda *a, **k: Download(data)):
            root = Path(work)
            with ThreadPoolExecutor(max_workers=2) as pool:
                downloads = [pool.submit(assets.process, root, row, True, "") for _ in range(2)]
                for download in downloads:
                    download.result(timeout=10)
            self.assertTrue(assets.matches(root / row["path"], row))
            self.assertEqual(list((root / "model").iterdir()), [root / row["path"]])


if __name__ == "__main__":
    main()
