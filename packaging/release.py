"""Build a portable archive from the CMake install tree and verified model assets."""

import argparse
from hashlib import file_digest
import json
from pathlib import Path
import re
import struct
import sys
import tomllib
from zipfile import ZIP_DEFLATED, ZipFile

from assets import MANIFEST, matches


def release_version():
    with (Path(__file__).resolve().parent.parent / "Cargo.toml").open("rb") as manifest:
        return tomllib.load(manifest)["package"]["version"]


def matches_target(path, target):
    """Check the executable format and CPU, including slices of universal Mach-O binaries."""
    with path.open("rb") as file:
        header = file.read(64)
        if target == "linux-x86-64":
            if len(header) < 64 or header[:7] != b"\x7fELF\x02\x01\x01":
                return False
            kind, cpu = struct.unpack_from("<HH", header, 16)
            return cpu == 62 and kind in (2, 3)
        if target == "windows-x86-64":
            if len(header) < 64 or header[:2] != b"MZ":
                return False
            (offset,) = struct.unpack_from("<I", header, 60)
            file.seek(offset)
            pe = file.read(26)
            return offset >= 64 and len(pe) == 26 and pe[:6] == b"PE\0\0\x64\x86" and pe[24:26] == b"\x0b\x02"

        wanted_cpu = 0x0100000C if target == "macos-arm64" else 0x01000007

        def matching_macho(header):
            if len(header) < 32 or header[:4] != b"\xcf\xfa\xed\xfe":
                return False
            (cpu, _, kind) = struct.unpack_from("<III", header, 4)
            return cpu == wanted_cpu and kind in (2, 6, 8)

        if matching_macho(header):
            return True
        fat = {b"\xca\xfe\xba\xbe": ">IIIII", b"\xca\xfe\xba\xbf": ">IIQQII",
               b"\xbe\xba\xfe\xca": "<IIIII", b"\xbf\xba\xfe\xca": "<IIQQII"}
        if len(header) < 8 or header[:4] not in fat:
            return False
        layout = struct.Struct(fat[header[:4]])
        (count,) = struct.unpack_from(layout.format[0] + "I", header, 4)
        if not 1 <= count <= 64:
            return False
        file.seek(8)
        table = file.read(count * layout.size)
        if len(table) != count * layout.size:
            return False
        length = path.stat().st_size
        for cpu, _, offset, size, *_ in layout.iter_unpack(table):
            if cpu == wanted_cpu and offset >= 8 + len(table) and size >= 32 and offset + size <= length:
                file.seek(offset)
                if matching_macho(file.read(32)):
                    return True
        return False


def verify_build(install, binaries, version):
    try:
        manifest = json.loads((install / "build-manifest.json").read_text(encoding="utf-8"))
        staged_version = manifest["version"]
        build_id = manifest["build_id"]
        hashes = manifest["sha256"]
        if not re.fullmatch(r"[0-9a-f]{64}", build_id):
            raise ValueError("invalid build ID")
    except (KeyError, TypeError, ValueError) as error:
        raise ValueError(f"Invalid CMake build manifest: {error}") from error

    if staged_version != version:
        raise ValueError(f"Staged build version {staged_version!r} does not match release {version!r}. Rebuild and reinstall.")
    for role, name in zip(("provider", "diagnostic", "engine"), binaries, strict=True):
        with (install / name).open("rb") as file:
            if not isinstance(hashes, dict) or file_digest(file, "sha256").hexdigest() != hashes.get(role):
                raise ValueError(f"Staged binary differs from the CMake install: {name}")
    marker = f"XSPEAK_BUILD_ID:{build_id}:end".encode("ascii")
    if marker not in (install / binaries[-1]).read_bytes():
        raise ValueError("The staged helper was built from different sources. Rebuild all binaries together.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("install", type=Path)
    parser.add_argument("models", type=Path)
    parser.add_argument("target", choices=["windows-x86-64", "linux-x86-64", "macos-arm64", "macos-x86-64"])
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    metadata = json.loads(MANIFEST.read_text(encoding="utf-8"))
    module = {"windows": "win", "linux": "lin", "macos": "mac"}[args.target.split("-")[0]]
    binaries = [f"X-Speech-Speak/64/{module}.xpl", f"X-Speech-Speak-Diagnostic/64/{module}.xpl",
                "X-Speech-Speak/bin/xspeak-engine" + (".exe" if module == "win" else "")]
    required = ["README.md", "LICENSE", "xspeech_speak.h", "include/xspeech_speak.h", "licenses/rust/index.tsv", "build-manifest.json",
                "X-Speech-Speak/NotoSans-Regular.ttf", *binaries]
    catalogs = {"en.json", "fr.json", "es.json"}
    catalogs.update(path.name for path in (args.install / "X-Speech-Speak/locales").glob("*.json"))
    required.extend(f"X-Speech-Speak/locales/{name}" for name in sorted(catalogs))
    missing = [name for name in required if not (args.install / name).is_file()]
    if missing:
        parser.error("Incomplete CMake install: " + ", ".join(missing))
    for name in binaries:
        binary = args.install / name
        if binary.is_symlink() or not matches_target(binary, args.target):
            parser.error(f"Staged binary does not match {args.target}: {name}")
    version = release_version()
    try:
        verify_build(args.install, binaries, version)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    for row in metadata["files"]:
        if not matches(args.models / row["path"], row):
            parser.error(f"Asset does not match the release manifest: {row['path']}")
    args.output.mkdir(parents=True, exist_ok=True)
    path = args.output / f"X-Speech-Speak-{version}-{args.target}.zip"
    temporary = path.with_suffix(".zip.part")
    try:
        with ZipFile(temporary, "w", compression=ZIP_DEFLATED, compresslevel=3) as zip_file:
            binary_paths = [args.install / name for name in required if not name.startswith("licenses/")]
            notices = [file for file in (args.install / "licenses").rglob("*") if file.is_file()]
            for file in sorted(binary_paths + notices):
                if file.is_symlink():
                    parser.error(f"Staged file is a symbolic link: {file.relative_to(args.install)}")
                zip_file.write(file, file.relative_to(args.install).as_posix())
            for row in metadata["files"]:
                zip_file.write(args.models / row["path"], f"X-Speech-Speak/{row['path']}")
            zip_file.write(MANIFEST, "X-Speech-Speak/asset-manifest.json")
            for notice in sorted(Path(__file__).with_name("notices").iterdir()):
                if notice.is_file():
                    zip_file.write(notice, f"licenses/{notice.name}")
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)
    with path.open("rb") as handle:
        digest = file_digest(handle, "sha256").hexdigest()
    path.with_suffix(".zip.sha256").write_text(f"{digest}  {path.name}\n", encoding="ascii")
    print(path)
    return 0


if __name__ == "__main__":
    sys.exit(main())
