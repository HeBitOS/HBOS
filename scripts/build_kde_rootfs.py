#!/usr/bin/env python3
"""Reconstruct build/tmp/kwin_root from Debian trixie binary packages.

Idempotent and cached: downloaded .deb files live in build/tmp/trixie-debs/
so reruns reuse the local cache.
"""
from __future__ import annotations

import argparse
import concurrent.futures
import lzma
import os
import re
import shutil
import subprocess
import sys
import urllib.request
from pathlib import Path

MIRRORS = [
    "https://mirrors.tuna.tsinghua.edu.cn/debian/",
    "http://deb.debian.org/debian/",
]

SEED_PACKAGES = [
    "kwin-wayland",
    "plasma-desktop",
    "plasma-workspace",
    "plasma-workspace-data",
    "breeze",
    "breeze-icon-theme",
    "konsole",
    "chromium",
    "dbus-daemon",
    "bash",
    "coreutils",
    "grep",
    "sed",
    "ca-certificates",
    "fonts-dejavu-core",
    "libasound2-data",
    "libasound2-plugins",
    "libasound2t64",
    "libwayland-server0",
    "wayland-protocols",
    "qt6-wayland",
    "qt6-qpa-plugins",
    "qt6-svg-plugins",
    "qt6-image-formats-plugins",
    "libsqlite3-0",
    "libc-bin",
    "locales",
    "tzdata",
    "xkb-data",
    "shared-mime-info",
    "fontconfig",
    "fontconfig-config",
    "libnss3",
    "kded6",
    "kactivitymanagerd",
    "qml6-module-org-kde-desktop",
    "qml6-module-org-kde-kirigami",
    "qml6-module-org-kde-kirigamiaddons-components",
    "qml6-module-qtquick-controls",
    "qml6-module-qtquick-layouts",
    "qml6-module-qtquick-templates",
    "qml6-module-qtquick-window",
    "qml6-module-qtqml-workerscript",
    "plasma-workspace-wallpapers",
]

# Heavy optional / hardware-only packages that bloat the 2 GiB ext2 image
# without being needed for software-rendered Wayland + Chromium.
SKIP_PACKAGES = {
    "firmware-linux-free",
    "linux-image-amd64",
    "systemd-sysv",
    "initramfs-tools",
    "mesa-vulkan-drivers",
    "libgl1-mesa-dri",
    "libglx-mesa0",
    "libllvm19",
    "libllvm18",
    "libllvm17",
    "libclang1-19",
    "texlive-base",
    "perl-doc",
    "man-db",
    "manpages",
    "gcc-14",
    "cpp-14",
    "gdb",
    "valgrind",
}


def fetch_url(rel_path: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_suffix(dest.suffix + ".part")
    last_err = None
    for base in MIRRORS:
        url = base + rel_path
        for attempt in range(3):
            try:
                req = urllib.request.Request(url, headers={"User-Agent": "hbos-rootfs/1.0"})
                with urllib.request.urlopen(req, timeout=60) as resp, open(tmp, "wb") as out:
                    shutil.copyfileobj(resp, out, length=1024 * 256)
                tmp.replace(dest)
                return
            except Exception as e:
                last_err = e
    raise RuntimeError(f"Failed to download {rel_path}: {last_err}")


def load_index(index_path: Path) -> tuple[dict[str, dict], dict[str, list[str]]]:
    with lzma.open(index_path, "rt", encoding="utf-8", errors="replace") as f:
        data = f.read()
    packages: dict[str, dict] = {}
    provides: dict[str, list[str]] = {}
    for block in data.split("\n\n"):
        if not block.strip():
            continue
        fields: dict[str, str] = {}
        key = None
        for line in block.splitlines():
            if line.startswith(" ") and key:
                fields[key] += " " + line.strip()
            elif ":" in line:
                k, v = line.split(":", 1)
                key = k.strip()
                fields[key] = v.strip()
        name = fields.get("Package")
        if not name:
            continue
        packages[name] = fields
        if "Provides" in fields:
            for item in fields["Provides"].split(","):
                vname = item.strip().split()[0].split(":")[0]
                if vname:
                    provides.setdefault(vname, []).append(name)
    return packages, provides


def parse_deps(dep_str: str) -> list[list[str]]:
    groups = []
    if not dep_str:
        return groups
    for part in dep_str.split(","):
        alts = []
        for alt in part.split("|"):
            tok = alt.strip()
            if not tok:
                continue
            name = re.split(r"[\s(]", tok, maxsplit=1)[0].split(":")[0]
            if name:
                alts.append(name)
        if alts:
            groups.append(alts)
    return groups


def resolve_closure(
    seeds: list[str],
    packages: dict[str, dict],
    provides: dict[str, list[str]],
) -> list[str]:
    selected: set[str] = set()
    queue: list[str] = []

    def pick(alts: list[str]) -> str | None:
        # Prefer already-selected package
        for a in alts:
            if a in selected:
                return a
        for a in alts:
            if a in packages and a not in SKIP_PACKAGES:
                return a
        for a in alts:
            for prov in provides.get(a, []):
                if prov in selected:
                    return prov
        for a in alts:
            for prov in provides.get(a, []):
                if prov in packages and prov not in SKIP_PACKAGES:
                    return prov
        return None

    for s in seeds:
        if s in packages:
            if s not in selected:
                selected.add(s)
                queue.append(s)
        else:
            p = pick([s])
            if p and p not in selected:
                selected.add(p)
                queue.append(p)
            else:
                print(f"[warn] seed package not found in trixie index: {s}", file=sys.stderr)

    idx = 0
    while idx < len(queue):
        pkg = queue[idx]
        idx += 1
        fields = packages[pkg]
        for field in ("Pre-Depends", "Depends"):
            for alts in parse_deps(fields.get(field, "")):
                chosen = pick(alts)
                if chosen and chosen not in selected:
                    selected.add(chosen)
                    queue.append(chosen)

    return sorted(selected)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--rootfs", default="build/tmp/kwin_root")
    ap.add_argument("--cache", default="build/tmp/trixie-debs")
    ap.add_argument("--jobs", type=int, default=16)
    args = ap.parse_args()

    cache = Path(args.cache)
    rootfs = Path(args.rootfs)
    index_path = cache / "Packages.xz"

    if not index_path.exists():
        print("[1/5] Downloading Debian trixie Packages.xz...", flush=True)
        fetch_url("dists/trixie/main/binary-amd64/Packages.xz", index_path)
    else:
        print(f"[1/5] Using cached {index_path}", flush=True)

    packages, provides = load_index(index_path)
    closure = resolve_closure(SEED_PACKAGES, packages, provides)
    total_dl = sum(int(packages[p].get("Size", "0")) for p in closure)
    total_inst = sum(int(packages[p].get("Installed-Size", "0")) for p in closure)
    print(
        f"[2/5] Resolved {len(closure)} packages "
        f"(download ~{total_dl // (1024*1024)} MiB, installed ~{total_inst // 1024} MiB)",
        flush=True,
    )

    to_download = []
    deb_paths: list[Path] = []
    for p in closure:
        fn = packages[p]["Filename"]
        dest = cache / Path(fn).name
        deb_paths.append(dest)
        if not dest.exists():
            to_download.append((fn, dest))

    if to_download:
        print(f"[3/5] Downloading {len(to_download)} .deb packages with {args.jobs} workers...", flush=True)
        done = 0
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            futs = [ex.submit(fetch_url, fn, dest) for fn, dest in to_download]
            for fut in concurrent.futures.as_completed(futs):
                fut.result()
                done += 1
                if done % 50 == 0 or done == len(to_download):
                    print(f"      downloaded {done}/{len(to_download)}", flush=True)
    else:
        print(f"[3/5] All {len(deb_paths)} .deb packages already cached", flush=True)

    print(f"[4/5] Extracting into {rootfs}...", flush=True)
    if rootfs.exists():
        shutil.rmtree(rootfs)
    rootfs.mkdir(parents=True, exist_ok=True)
    for d in ("usr/bin", "usr/sbin", "usr/lib", "usr/lib64", "etc", "tmp", "var/cache/hbos", "dev", "proc", "sys"):
        (rootfs / d).mkdir(parents=True, exist_ok=True)
    # Usrmerge symlinks so packages extracting to /lib, /bin, /sbin, /lib64 merge cleanly
    for link, target in (("bin", "usr/bin"), ("sbin", "usr/sbin"), ("lib", "usr/lib"), ("lib64", "usr/lib64")):
        p = rootfs / link
        if not p.exists() and not p.is_symlink():
            p.symlink_to(target)

    for i, deb in enumerate(deb_paths, 1):
        subprocess.run(["dpkg-deb", "-x", str(deb), str(rootfs)], check=True)
        if i % 100 == 0 or i == len(deb_paths):
            print(f"      extracted {i}/{len(deb_paths)}", flush=True)

    print("[5/5] Finalizing rootfs (ld-linux, certs, locale, xdg-shell, etc)...", flush=True)
    # Ensure /lib64/ld-linux-x86-64.so.2 exists
    ld_src = rootfs / "usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"
    ld_dst = rootfs / "usr/lib64/ld-linux-x86-64.so.2"
    if ld_src.exists() and not ld_dst.exists() and not ld_dst.is_symlink():
        ld_dst.symlink_to("../lib/x86_64-linux-gnu/ld-linux-x86-64.so.2")

    # CA certificates
    cert_dst = rootfs / "etc/ssl/certs/ca-certificates.crt"
    cert_dst.parent.mkdir(parents=True, exist_ok=True)
    host_cert = Path("/etc/ssl/certs/ca-certificates.crt")
    if host_cert.exists():
        shutil.copyfile(host_cert.resolve(), cert_dst)

    # Basic /etc files
    (rootfs / "etc/passwd").write_text("root:x:0:0:root:/root:/usr/bin/bash\n")
    (rootfs / "etc/group").write_text("root:x:0:\n")
    (rootfs / "etc/hosts").write_text("127.0.0.1 localhost\n::1 localhost\n")
    (rootfs / "etc/resolv.conf").write_text("nameserver 10.0.2.3\n")
    tz_src = rootfs / "usr/share/zoneinfo/Asia/Shanghai"
    if tz_src.exists():
        shutil.copyfile(tz_src, rootfs / "etc/localtime")
    elif Path("/etc/localtime").exists():
        shutil.copyfile(Path("/etc/localtime").resolve(), rootfs / "etc/localtime")

    # Generate xdg-shell-server-protocol.{h,c} for tools/hbos_wl_fb.c
    xdg_xml = rootfs / "usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml"
    if xdg_xml.exists():
        out_tmp = Path("build/tmp")
        out_tmp.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            ["wayland-scanner", "server-header", str(xdg_xml), str(out_tmp / "xdg-shell-server-protocol.h")],
            check=True,
        )
        subprocess.run(
            ["wayland-scanner", "private-code", str(xdg_xml), str(out_tmp / "xdg-shell-server-protocol.c")],
            check=True,
        )
        print("      generated build/tmp/xdg-shell-server-protocol.{h,c}", flush=True)
    else:
        print(f"[warn] missing {xdg_xml}", file=sys.stderr)

    # Strip large docs/man/locale bloat if needed to stay comfortably inside 2 GiB ext2
    for bloat in ("usr/share/doc", "usr/share/man", "usr/share/info", "usr/share/help"):
        bp = rootfs / bloat
        if bp.exists():
            shutil.rmtree(bp, ignore_errors=True)

    print("Done reconstructing rootfs.", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
