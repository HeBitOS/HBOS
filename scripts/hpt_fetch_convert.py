#!/usr/bin/env python3
"""HPT v2 3-tier upstream lookup (debian -> aur -> hpt) & pkg2hax convert engine."""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
from pathlib import Path
from typing import Dict, List


def parse_config(path: Path | None) -> Dict[str, str]:
    cfg = {
        "style": "apt",
        "sources": "debian,aur,hpt",
        "hpt_repo": "https://pkg.hbos.local/hpt",
        "debian_mirror": "https://mirrors.tuna.tsinghua.edu.cn/debian",
        "aur_mirror": "https://mirrors.tuna.tsinghua.edu.cn/archlinux",
        "hkernel_updates": "true",
    }
    if not path or not path.is_file():
        return cfg
    for raw in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        cfg[k.strip()] = v.strip()
    return cfg


def load_index(path: Path | None) -> Dict[str, dict]:
    if not path or not path.is_file():
        return {}
    data = json.loads(path.read_text(encoding="utf-8"))
    if isinstance(data, dict):
        return data
    raise ValueError(f"Index {path} must be a JSON object keyed by package name")


def resolve_pkg(
    pkg: str,
    cfg: Dict[str, str],
    hpt_idx: Dict[str, dict],
    debian_idx: Dict[str, dict],
    aur_idx: Dict[str, dict],
) -> dict:
    order = [s.strip() for s in cfg["sources"].split(",") if s.strip()]
    idx_map = {"debian": debian_idx, "aur": aur_idx, "hpt": hpt_idx}

    for src in order:
        table = idx_map.get(src, {})
        if pkg not in table:
            continue
        entry = table[pkg]
        if src == "hpt":
            return {
                "package": pkg,
                "order": order,
                "matched_source": "hpt",
                "action": "hpt_native",
                "need_convert": False,
                "need_dep_resolve": True,
                "artifact": entry.get("hax", ""),
                "depends": entry.get("depends", []),
            }
        if pkg in hpt_idx:
            return {
                "package": pkg,
                "order": order,
                "matched_source": src,
                "action": "hpt_prebuilt",
                "need_convert": False,
                "need_dep_resolve": True,
                "artifact": hpt_idx[pkg].get("hax", ""),
                "depends": hpt_idx[pkg].get("depends", entry.get("depends", [])),
            }
        return {
            "package": pkg,
            "order": order,
            "matched_source": src,
            "action": "upstream_convert",
            "need_convert": True,
            "need_dep_resolve": True,
            "upstream_file": entry.get("file", ""),
            "depends": entry.get("depends", []),
        }

    return {
        "package": pkg,
        "order": order,
        "matched_source": "none",
        "action": "not_found",
        "need_convert": False,
        "need_dep_resolve": False,
        "depends": [],
    }


def main(argv: List[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="HPT v2 source resolver and converter")
    parser.add_argument("--config", type=Path, default=None)
    parser.add_argument("--hpt-index", type=Path, required=True)
    parser.add_argument("--debian-index", type=Path, required=True)
    parser.add_argument("--aur-index", type=Path, required=True)
    parser.add_argument("--out-dir", type=Path, default=Path("build/hpt_out"))
    parser.add_argument("--pkg", required=True)
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)

    cfg = parse_config(args.config)
    hpt_idx = load_index(args.hpt_index)
    deb_idx = load_index(args.debian_index)
    aur_idx = load_index(args.aur_index)

    decision = resolve_pkg(args.pkg, cfg, hpt_idx, deb_idx, aur_idx)
    if decision["action"] == "upstream_convert" and not args.dry_run:
        upstream_path = Path(decision["upstream_file"])
        if not upstream_path.is_file():
            print(f"Missing upstream package file: {upstream_path}", file=sys.stderr)
            return 2
        args.out_dir.mkdir(parents=True, exist_ok=True)
        pkg2hax = Path(__file__).resolve().parent.parent / "HPT/tools/pkg2hax.py"
        subprocess.run(
            [sys.executable, str(pkg2hax), str(upstream_path), "--out", str(args.out_dir)],
            check=True,
        )
        decision["converted_dir"] = str(args.out_dir)

    print(json.dumps(decision, ensure_ascii=False, sort_keys=True))
    return 0 if decision["action"] != "not_found" else 1


if __name__ == "__main__":
    raise SystemExit(main())
