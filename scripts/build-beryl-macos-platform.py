#!/usr/bin/env python3
"""Build libBerylBootLog.a against the XNU 12377.121.6 arm64e 16K compile record."""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ.get("UNIXNU_DEVICE", ROOT)).resolve()
OBJECTS = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
OUT = ROOT / "build/beryl-xnu-platform"


def compiler_record():
    for pattern in ("*.cpo.json", "*.o.json"):
        for path in sorted(OBJECTS.rglob(pattern)):
            try:
                record = json.loads(path.read_text().strip().rstrip(","))
            except (OSError, ValueError):
                continue
            source = str(record.get("file", ""))
            arguments = record.get("arguments")
            if source.endswith((".cpp", ".cc", ".cxx")) and isinstance(arguments, list):
                return path, record
    raise SystemExit("No XNU C++ compile record; kernel bootstrap pass must run first")


record_path, record = compiler_record()
record_args = list(record["arguments"])
record_directory = Path(record.get("directory", ROOT)).resolve()
record_source = Path(record["file"])
if not record_source.is_absolute():
    record_source = (record_directory / record_source).resolve()

darwin = os.environ.get("UNIXNU_XNU_DARWIN", "25.5.0")
version = os.environ.get("UNIXNU_XNU_VERSION", "12377.121.6")
if not darwin or not version or any(ch not in "0123456789." for ch in darwin + version):
    raise SystemExit("Invalid UNIXNU_XNU_DARWIN/UNIXNU_XNU_VERSION")

OUT.mkdir(parents=True, exist_ok=True)
source = (DEVICE / "drivers/BerylBootLog/BerylBootLog.cpp").resolve()
obj = OUT / "BerylBootLog.o"
archive = OUT / "libBerylBootLog.a"

command = [
    "xcrun", "--sdk", "iphoneos", "clang++", *record_args[1:],
    f'-DBERYL_XNU_DARWIN="{darwin}"', f'-DBERYL_XNU_BUILD="{version}"',
]
replaced = False
i = 4
while i < len(command):
    val = command[i]
    if val == "-o" and i + 1 < len(command):
        command[i + 1] = str(obj)
        i += 2
        continue
    try:
        cand = Path(val)
        cand = (record_directory / cand).resolve() if not cand.is_absolute() else cand.resolve()
    except (OSError, ValueError):
        cand = None
    if cand == record_source:
        command[i] = str(source)
        replaced = True
    i += 1
if not replaced:
    raise SystemExit(f"Could not replace {record_source} in {record_path}")

result = subprocess.run(command, cwd=record_directory, stdout=subprocess.PIPE,
                        stderr=subprocess.STDOUT, text=True)
(OUT / "BerylBootLog.log").write_text(result.stdout)
if result.returncode:
    raise SystemExit(f"BerylBootLog.cpp compile failed:\n{result.stdout[-6000:]}")

subprocess.run(["xcrun", "ar", "rcs", str(archive), str(obj)], check=True)
report = {
    "darwin": darwin,
    "xnu_version": version,
    "source_sha256": hashlib.sha256(source.read_bytes()).hexdigest(),
    "archive_sha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
}
(OUT / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
print("PASS: libBerylBootLog.a built for macOS 27.3 / XNU", version)
