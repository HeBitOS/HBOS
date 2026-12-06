#!/usr/bin/env python3
"""Offline unit tests for scripts/hpt_fetch_convert.py."""

import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SCRIPT = ROOT / "scripts/hpt_fetch_convert.py"


def run_case(tmp: Path, pkg: str) -> dict:
    proc = subprocess.run(
        [
            sys.executable,
            str(SCRIPT),
            "--config", str(tmp / "config"),
            "--hpt-index", str(tmp / "hpt.json"),
            "--debian-index", str(tmp / "debian.json"),
            "--aur-index", str(tmp / "aur.json"),
            "--out-dir", str(tmp / "out"),
            "--pkg", pkg,
            "--dry-run",
        ],
        capture_output=True,
        text=True,
        check=True,
    )
    return json.loads(proc.stdout.strip())


def main() -> int:
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        (tmp / "config").write_text("style=pacman\nsources=debian,aur,hpt\n", encoding="utf-8")
        (tmp / "hpt.json").write_text(json.dumps({
            "nginx": {"hax": "repo/nginx.hax", "depends": ["libc6", "zlib1g"]},
            "hkernel-sample": {"hax": "repo/hkernel-sample.hax", "depends": []},
        }), encoding="utf-8")
        (tmp / "debian.json").write_text(json.dumps({
            "nginx": {"file": "pool/main/n/nginx.deb", "depends": ["libc6"]},
            "redis": {"file": "pool/main/r/redis.deb", "depends": ["libc6"]},
        }), encoding="utf-8")
        (tmp / "aur.json").write_text(json.dumps({
            "hmcl": {"file": "aur/hmcl.pkg.tar.zst", "depends": ["java-runtime"]},
        }), encoding="utf-8")

        d1 = run_case(tmp, "nginx")
        assert d1["matched_source"] == "debian"
        assert d1["action"] == "hpt_prebuilt"
        assert d1["need_convert"] is False

        d2 = run_case(tmp, "redis")
        assert d2["matched_source"] == "debian"
        assert d2["action"] == "upstream_convert"
        assert d2["need_convert"] is True
        assert d2["need_dep_resolve"] is True

        d3 = run_case(tmp, "hmcl")
        assert d3["matched_source"] == "aur"
        assert d3["action"] == "upstream_convert"
        assert d3["need_convert"] is True

        d4 = run_case(tmp, "hkernel-sample")
        assert d4["matched_source"] == "hpt"
        assert d4["action"] == "hpt_native"
        assert d4["need_convert"] is False

    print("hpt_fetch_convert_test PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
