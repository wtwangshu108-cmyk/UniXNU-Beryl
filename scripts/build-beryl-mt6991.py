#!/usr/bin/env python3
"""Build libBerylMt6991.a (ufshc.c, usb_mtk.c, mtk_pmif.c, beryl_mt6991_shims.c)
against the XNU 12377.121.6 arm64e 16K C compile record."""
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ.get("UNIXNU_DEVICE", ROOT)).resolve()
OBJECTS = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
OUT = ROOT / "build/beryl-mt6991"
DRIVER_DIR = DEVICE / "drivers/BerylMt6991"
SOURCES = (
    "beryl_mt6991_shims.c",
    "mtk_pmif.c",
    "ufshc.c",
    "usb_mtk.c",
)


def c_compiler_record():
    for path in sorted(OBJECTS.rglob("*.o.json")):
        try:
            record = json.loads(path.read_text().strip().rstrip(","))
        except (OSError, ValueError):
            continue
        source = str(record.get("file", ""))
        arguments = record.get("arguments")
        if source.endswith(".c") and isinstance(arguments, list):
            return path, record
    raise SystemExit("No XNU C compile record; kernel bootstrap pass must run first")


record_path, record = c_compiler_record()
record_args = list(record["arguments"])
record_directory = Path(record.get("directory", ROOT)).resolve()
record_source = Path(record["file"])
if not record_source.is_absolute():
    record_source = (record_directory / record_source).resolve()

OUT.mkdir(parents=True, exist_ok=True)
objs = []
for name in SOURCES:
    src = (DRIVER_DIR / name).resolve()
    obj = OUT / (src.stem + ".o")
    command = [
        "xcrun", "--sdk", "iphoneos", "clang", *record_args[1:],
        f"-I{DRIVER_DIR}",
        f"-I{DRIVER_DIR / 'include'}",
        "-Wno-error",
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
            command[i] = str(src)
            replaced = True
        i += 1
    if not replaced:
        raise SystemExit(f"Could not replace {record_source} in {record_path}")
    res = subprocess.run(command, cwd=record_directory, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (OUT / f"{src.stem}.log").write_text(res.stdout)
    if res.returncode:
        raise SystemExit(f"{name} compile failed:\n{res.stdout[-6000:]}")
    objs.append(str(obj))

archive = OUT / "libBerylMt6991.a"
subprocess.run(["xcrun", "ar", "rcs", str(archive), *objs], check=True)
report = {
    "sources": list(SOURCES),
    "archive_sha256": hashlib.sha256(archive.read_bytes()).hexdigest(),
}
(OUT / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
print("PASS: libBerylMt6991.a built ->", archive)
