#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""
Safely back up GA100 (CMP 170HX) InfoROM images via NVFlash and optionally wipe
overclock-trial pollution from the 7,280-byte RRL (Row Remap List) object (and
optionally the ECC aggregate counter object), with atomic readback verification.

Requires:
  - Linux booted with NVIDIA kernel modules unloaded and target GPUs unbound
  - `patch_inforom.py` from `gpu-unlock/tools` on PYTHONPATH (or `--tools-dir`)
  - Official `nvflash` binary (`>= 5.867`)
"""
import argparse
import fcntl
import hashlib
import json
import os
import re
import struct
import sys
import tempfile
from datetime import datetime, timezone
from pathlib import Path


def extract_serial(objects: dict[bytes, bytes]) -> str:
    obd = objects.get(b"OBD", b"")
    m = re.findall(rb"132[0-9]{10}", obd)
    return m[0].decode("ascii") if m else "unknown"


def zero_rrl_and_ecc(pi, data: bytes, wipe_ecc: bool = False) -> tuple[bytes, dict[str, int]]:
    objects = pi.parse_ifr(data)
    patched = bytearray(data)
    stats = {"rrl_nonzero_before": 0, "ecc_nonzero_before": 0}
    for slot in pi.DIRECTORY:
        entry = data[slot : slot + 5]
        if entry == bytes(5):
            break
        tag, offset = struct.unpack("<3sH", entry)
        size = struct.unpack_from("<H", data, offset + 5)[0]
        if tag == b"RRL":
            if size != 7280 or data[offset : offset + 8] != b"RRL\x01\x00\x70\x1c\x01":
                raise ValueError(f"Unexpected RRL header/size: {data[offset:offset+8]!r} size={size}")
            nz = sum(1 for b in data[offset + 8 : offset + size] if b != 0)
            stats["rrl_nonzero_before"] = nz
            if nz > 0:
                patched[offset + 8 : offset + size] = bytes(size - 8)
                objects[b"RRL"] = bytes(patched[offset : offset + size])
        elif wipe_ecc and tag == b"ECC":
            nz = sum(1 for b in data[offset + 8 : offset + size] if b != 0)
            stats["ecc_nonzero_before"] = nz
            if nz > 0:
                patched[offset + 8 : offset + size] = bytes(size - 8)
                objects[b"ECC"] = bytes(patched[offset : offset + size])

    result = bytes(patched)
    verified = pi.parse_ifr(result)
    if any(verified[t] != obj for t, obj in objects.items()):
        raise ValueError("Internal error: object verification mismatch after RRL/ECC zeroing")
    return result, stats


def discover_ga100_bdfs(pi) -> list[str]:
    out = []
    for dev in sorted(Path("/sys/bus/pci/devices").iterdir()):
        try:
            v = int((dev / "vendor").read_text(), 16)
            d = int((dev / "device").read_text(), 16)
            if v == 0x10DE and d in (0x20C2, 0x2082, 0x20B5) and d in pi.SUPPORTED_DEVICES:
                out.append(dev.name.lower())
        except Exception:
            pass
    return out


def process_card(
    pi,
    executable: str,
    bdf: str,
    backup_root: Path,
    preserve_serials: set[str],
    dry_run: bool = False,
    wipe_ecc: bool = False,
) -> dict:
    identity = pi.check_device(bdf)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    directory = Path(tempfile.mkdtemp(prefix=f"rrlclean-{bdf}-{stamp}-", dir=backup_root)).resolve()
    pi.sync_directory(directory.parent)
    original = directory / "original.ifr"
    candidate = directory / "patched.ifr"
    readback = directory / "readback.ifr"
    log = directory / "nvflash.log"

    if pi.run_nvflash(executable, bdf, log, "--save", original):
        raise RuntimeError(f"[{bdf}] NVFlash backup failed; see {log}")
    before = pi.seal_export(original)
    objs_before = pi.parse_ifr(before)
    serial = extract_serial(objs_before)

    if serial in preserve_serials:
        rrl_nz = sum(1 for b in objs_before.get(b"RRL", b"")[8:] if b != 0)
        res = {
            "bdf": bdf,
            "serial": serial,
            "action": "PRESERVED_RRL",
            "rrl_nonzero_bytes": rrl_nz,
            "dir": str(directory),
        }
        pi.write_file(directory / "summary.json", (json.dumps(res, indent=2) + "\n").encode())
        print(f"[{bdf}] serial={serial}: PRESERVED RRL intact (rrl_nonzero_bytes={rrl_nz})", flush=True)
        return res

    patched, stats = zero_rrl_and_ecc(pi, before, wipe_ecc=wipe_ecc)
    pi.write_file(candidate, patched)
    manifest = {
        "bdf": bdf,
        "serial": serial,
        "target": identity,
        "stats": stats,
        "sha256": {
            "original.ifr": hashlib.sha256(before).hexdigest(),
            "patched.ifr": hashlib.sha256(patched).hexdigest(),
        },
    }
    pi.write_file(directory / "backup.json", (json.dumps(manifest, indent=2) + "\n").encode())

    if patched == before:
        print(f"[{bdf}] serial={serial}: Already 0 RRL/ECC nonzero bytes; skipping SPI write.", flush=True)
        return {"bdf": bdf, "serial": serial, "action": "ALREADY_CLEAN", "stats": stats, "dir": str(directory)}

    if dry_run:
        print(f"[{bdf}] serial={serial}: DRY_RUN would zero {stats}; skipping SPI write.", flush=True)
        return {"bdf": bdf, "serial": serial, "action": "DRY_RUN", "stats": stats, "dir": str(directory)}

    if pi.check_device(bdf) != identity or original.read_bytes() != before or candidate.read_bytes() != patched:
        raise RuntimeError(f"[{bdf}] Device or saved files changed before flash; aborting")

    print(f"[{bdf}] serial={serial}: Flashing cleaned RRL/ECC ({stats})...", flush=True)
    with pi.uninterrupted_write():
        status = pi.run_nvflash(executable, bdf, log, "--flashinforom", candidate)
        read_status = pi.run_nvflash(executable, bdf, log, "--save", readback)
    if read_status:
        raise RuntimeError(f"[{bdf}] Readback failed after flash (flash_rc={status}); see {log}")
    actual = pi.parse_ifr(pi.seal_export(readback))
    expected = pi.parse_ifr(patched)
    diffs = sorted(t.decode() for t in (actual.keys() | expected.keys()) if actual.get(t) != expected.get(t))
    if status or diffs:
        raise RuntimeError(f"[{bdf}] Flash verification failed: rc={status}, diffs={diffs}; see {log}")
    pi.write_file(directory / "verified.txt", b"Fresh IFR readback matches cleaned RRL/ECC byte-for-byte.\n")
    print(f"[{bdf}] serial={serial}: FLASH & READBACK VERIFIED CLEAN!", flush=True)
    return {"bdf": bdf, "serial": serial, "action": "WIPED_AND_VERIFIED", "stats": stats, "dir": str(directory)}


def main() -> int:
    ap = argparse.ArgumentParser(description="Clean OC-polluted InfoROM RRL entries on GA100 CMP 170HX cards.")
    ap.add_argument("--nvflash", required=True, help="Path to nvflash x64 executable")
    ap.add_argument("--backup-dir", required=True, help="Persistent directory for sealed original/readback IFR backups")
    ap.add_argument("--tools-dir", default="", help="Path containing gpu-unlock's patch_inforom.py")
    ap.add_argument("--bdfs", default="", help="Optional comma-separated PCI BDFs (default: auto-discover all GA100)")
    ap.add_argument("--preserve-serials", default="", help="Comma-separated board serials whose genuine factory RRL must be preserved")
    ap.add_argument("--wipe-ecc", action="store_true", help="Also zero the InfoROM ECC aggregate history object")
    ap.add_argument("--dry-run", action="store_true", help="Back up and verify patch locally without writing to SPI")
    args = ap.parse_args()

    if args.tools_dir:
        sys.path.insert(0, args.tools_dir)
    import patch_inforom as pi

    if os.geteuid() != 0:
        raise RuntimeError("Must run as root with NVIDIA driver unloaded")
    if not os.path.isfile(args.nvflash):
        raise RuntimeError(f"nvflash not found at {args.nvflash}")

    backup_root = Path(args.backup_dir).resolve()
    backup_root.mkdir(parents=True, exist_ok=True)
    preserve_serials = {s.strip() for s in args.preserve_serials.split(",") if s.strip()}
    bdfs = [b.strip().lower() for b in args.bdfs.split(",") if b.strip()] or discover_ga100_bdfs(pi)
    if not bdfs:
        raise RuntimeError("No unbound GA100 (10de:20c2 / 10de:2082) devices found")

    results = []
    with open("/run/lock/gpu-unlock-inforom.lock", "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        for bdf in bdfs:
            results.append(
                process_card(
                    pi,
                    args.nvflash,
                    bdf,
                    backup_root,
                    preserve_serials=preserve_serials,
                    dry_run=args.dry_run,
                    wipe_ecc=args.wipe_ecc,
                )
            )
    print(json.dumps(results, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
