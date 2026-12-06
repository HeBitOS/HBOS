#!/usr/bin/env bash
# Pack a KDE + Chromium rootfs tree into the MBR/ext2 disk image that
# `make run-kde` boots.  Idempotent: every run rebuilds the image from
# whatever the rootfs currently contains.
#
# Layout (matches the delivered build/hbos-kde-chromium.img):
#   MBR, one type-0x83 partition at LBA 2048, ext2 inside it.
#   block_size 4096, inode_size 256, 131072 inodes (61843 free in the
#   shipped image, so the rootfs fits with headroom).
#
# Why the image is assembled in two pieces instead of `mke2fs -E offset`:
# e2fsck and debugfs do not understand the `offset` extended option, so a
# filesystem written at an offset can never be verified before it is handed
# to the guest.  Building the partition standalone keeps `e2fsck -fn` real.
#
# usage: scripts/mk_kde_image.sh [rootfs] [out.img]
#        scripts/mk_kde_image.sh --reproducible      (byte-identical runs)
# env:   KDE_IMG_SIZE  disk image size (default 3072M)
set -euo pipefail

ROOTFS=build/tmp/kwin_root
OUT=build/hbos-kde-chromium.img
IMG_SIZE=${KDE_IMG_SIZE:-3584M}   # disk image size; KDE_IMG_SIZE overrides for tests
FS_BLOCK_SIZE=4096
FS_INODE_SIZE=256
FS_INODES=131072
PART_START_LBA=2048
REPRODUCIBLE=0

# Files the guest autostart chain and the KDE session depend on.  A missing
# entry here produces a bootable image that never reaches the desktop, so it
# is a hard error rather than a warning.
REQUIRED=(
    usr/bin/kde_session.sh
    usr/bin/start_kde_chromium.sh
    usr/bin/fastfetch
    usr/bin/neofetch
    usr/bin/uname
    usr/bin/plasmashell
    usr/bin/konsole
    usr/lib/chromium/chromium
    etc/hbos-autostart
)

usage() { awk 'NR>1 && /^#/ {sub(/^# ?/,""); print; next} NR>1 {exit}' "$0"; exit "${1:-0}"; }
die()  { printf '错误: %s\n' "$*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help)     usage 0 ;;
        --reproducible) REPRODUCIBLE=1; shift ;;
        --)            shift; break ;;
        -*)            die "未知选项 $1" ;;
        *)             break ;;
    esac
done
[ $# -ge 1 ] && ROOTFS=$1
[ $# -ge 2 ] && OUT=$2
[ $# -gt 2 ] && die "参数过多: $*"

cd "$(dirname "$0")/.."

# mke2fs -d copies the tree as the invoking user; the shipped image also
# carries uid 1000 for the session scripts, so no root is needed.  Running as
# root would silently rewrite every owner to 0.
[ "$(id -u)" -eq 0 ] && echo "警告: 以 root 运行会把 rootfs 全部属主写成 0（现有镜像为 1000）" >&2

# ---- 1. rootfs sanity ------------------------------------------------------
[ -d "$ROOTFS" ] || die "rootfs 目录不存在: $ROOTFS"

# 宿主文件系统是否允许改文件时间戳。本仓库可能常驻 NTFS（ntfs3），它一律
# 对 utimensat 返回 EPERM，于是：
#   - cp -a          的"保留时间戳"失败 -> 整条命令非 0 -> set -e 中止
#   - dpkg-deb --extract 内部 tar 同样失败 -> 打包直接报错
# 镜像内文件时间戳对 guest 没有任何影响，所以探测一次后走不保留时间戳的路径。
if probe="$ROOTFS/.hbos-utime-probe" && : > "$probe" 2>/dev/null &&
   touch -m -d @1000000000 "$probe" 2>/dev/null; then
    TIMESTAMP_OK=1
else
    TIMESTAMP_OK=0
    printf '[rootfs] 宿主拒绝 utimensat（如 ntfs3）：不保留时间戳\n'
fi
rm -f "$ROOTFS/.hbos-utime-probe"

# 覆盖复制目录树（保留权限位；时间戳视宿主能力而定）。
copy_tree() {
    if [ "$TIMESTAMP_OK" -eq 1 ]; then
        cp -a "$1" "$2"
    else
        cp -R --preserve=mode "$1" "$2"
    fi
}

# 解包 deb 到 rootfs。dpkg-deb --extract 在不能 utime 的宿主上会整体失败，
# 改走 tar 管道并显式 --touch（不改时间）+ -p（保留权限位）。
extract_deb() {
    if [ "$TIMESTAMP_OK" -eq 1 ]; then
        dpkg-deb --extract "$1" "$2"
    else
        dpkg-deb --fsys-tarfile "$1" | tar -x -p --touch -C "$2" -f -
    fi
}

copy_tree scripts/kde-rootfs/. "$ROOTFS/"
if [ -d "$ROOTFS/usr/share/mime/packages" ] && command -v update-mime-database >/dev/null 2>&1; then
    update-mime-database "$ROOTFS/usr/share/mime" >/dev/null 2>&1 || true
fi
mkdir -p "$ROOTFS/lib/modules"
for mod in build/modules/linux_gpu_drm.so build/modules/linux_gpu_drm.hko \
           build/modules/linux_gpu_virtio.so build/modules/linux_gpu_virtio.hko; do
    [ -f "$mod" ] && cp -f "$mod" "$ROOTFS/lib/modules/"
done
rm -rf "$ROOTFS/opt/apps/io.github.msojocs.bilibili" "$ROOTFS/usr/share/doc/io.github.msojocs.bilibili"
rm -f "$ROOTFS/usr/bin/bilibili" \
      "$ROOTFS/usr/share/applications/io.github.msojocs.bilibili.desktop" \
      "$ROOTFS/usr/share/icons/hicolor/scalable/apps/io.github.msojocs.bilibili.svg" \
      "$ROOTFS/usr/share/dbus-1/services/org.kde.KSplash.service" \
      "$ROOTFS/usr/share/dbus-1/services/org.kde.plasma.Notifications.service" \
      "$ROOTFS/usr/share/dbus-1/services/org.kde.runners.baloo.service"
chmod 0755 "$ROOTFS/usr/bin/fastfetch" "$ROOTFS/usr/bin/neofetch"
ln -sfn bash "$ROOTFS/usr/bin/sh"
rm -rf "$ROOTFS/usr/share/X11/xkb/compiled"
ln -sfn /tmp/xkb "$ROOTFS/usr/share/X11/xkb/compiled"
for f in "${REQUIRED[@]}"; do
    [ -e "$ROOTFS/$f" ] || die "KDE rootfs 缺少必需文件: $f"
done
for f in usr/bin/fastfetch usr/bin/neofetch usr/bin/uname; do
    [ -x "$ROOTFS/$f" ] || die "KDE rootfs 命令不可执行: $f"
done
[ -d "$ROOTFS/usr/share/icons/breeze_cursors/cursors" ] || die "KDE rootfs 缺少 breeze_cursors 光标主题"
mkdir -p "$ROOTFS/usr/share/icons/default"
printf '[Icon Theme]\nInherits=breeze_cursors\n' > "$ROOTFS/usr/share/icons/default/index.theme"
# Populate essential Breeze SVGs into hicolor/scalable so panel & desktop icons
# resolve immediately without forcing Qt/KDE to scan all 20k+ files in breeze/.
if [ -d "$ROOTFS/usr/share/icons/breeze" ]; then
    _hbos_copy_icon() {
        local src="$1" dst_dir="$2" name="${3:-}"
        if [ -f "$ROOTFS/usr/share/icons/breeze/$src" ]; then
            mkdir -p "$ROOTFS/usr/share/icons/hicolor/scalable/$dst_dir"
            cp -Lf "$ROOTFS/usr/share/icons/breeze/$src" \
                "$ROOTFS/usr/share/icons/hicolor/scalable/$dst_dir/${name:-$(basename "$src")}"
        fi
    }
    _hbos_copy_icon places/22/start-here-kde-symbolic.svg places
    _hbos_copy_icon places/32/start-here-kde.svg places
    _hbos_copy_icon places/22/start-here-kde-plasma-symbolic.svg places
    _hbos_copy_icon places/22/start-here-symbolic.svg places
    _hbos_copy_icon places/32/folder.svg places
    _hbos_copy_icon places/32/user-desktop.svg places
    _hbos_copy_icon places/32/user-home.svg places
    _hbos_copy_icon places/32/user-trash.svg places
    _hbos_copy_icon devices/64/drive-harddisk.svg devices
    _hbos_copy_icon devices/22/drive-harddisk-symbolic.svg devices
    _hbos_copy_icon categories/32/applications-games.svg categories
    _hbos_copy_icon categories/32/applications-games.svg apps
    _hbos_copy_icon categories/22/applications-games-symbolic.svg categories
    _hbos_copy_icon categories/22/applications-games-symbolic.svg apps
    _hbos_copy_icon apps/48/utilities-terminal.svg apps
    _hbos_copy_icon apps/22/utilities-terminal-symbolic.svg apps
    _hbos_copy_icon mimetypes/32/inode-directory.svg mimetypes
    _hbos_copy_icon mimetypes/22/inode-directory-symbolic.svg mimetypes
    _hbos_copy_icon mimetypes/32/application-x-desktop.svg mimetypes
    _hbos_copy_icon mimetypes/32/text-plain.svg mimetypes
    _hbos_copy_icon mimetypes/32/unknown.svg mimetypes
    _hbos_copy_icon actions/22/application-menu.svg actions
    _hbos_copy_icon actions/22/configure.svg actions
    _hbos_copy_icon actions/22/system-run.svg actions
    _hbos_copy_icon actions/22/window-close.svg actions
    _hbos_copy_icon actions/22/window-close-symbolic.svg actions
    _hbos_copy_icon actions/22/tab-new.svg actions
    _hbos_copy_icon actions/22/edit-copy.svg actions
    _hbos_copy_icon actions/22/edit-paste.svg actions
    _hbos_copy_icon actions/22/edit-find.svg actions
    _hbos_copy_icon actions/22/view-split-left-right.svg actions
    _hbos_copy_icon actions/22/view-refresh.svg actions
    _hbos_copy_icon actions/22/dialog-ok.svg actions
    _hbos_copy_icon actions/22/dialog-cancel.svg actions
fi
printf '[rootfs] KDE Breeze cursor theme active (breeze_cursors)\n'
if [ -d /usr/share/icons/Adwaita/cursors ]; then
    mkdir -p "$ROOTFS/usr/share/icons"
    rm -rf "$ROOTFS/usr/share/icons/Adwaita"
    copy_tree /usr/share/icons/Adwaita "$ROOTFS/usr/share/icons/Adwaita"
fi
if [ -f /usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc ]; then
    install -D -m 0644 /usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc \
        "$ROOTFS/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc"
else
    die "缺少 Noto CJK 字体: /usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc"
fi
gcc -O2 tests/linux_sqlite.c -o "$ROOTFS/usr/bin/hbos-sqlite-test" \
    -L"$ROOTFS/usr/lib/x86_64-linux-gnu" \
    -Wl,-rpath-link,"$ROOTFS/usr/lib/x86_64-linux-gnu" -l:libsqlite3.so.0
${CC:-cc} -O2 -pthread -DTHREADS=8 -DITERATIONS=10000 \
    '-DPTHREAD_TEST_LABEL="HBOS_GLIBC_PTHREAD"' \
    tests/linux_musl_pthread.c -lm -o "$ROOTFS/usr/bin/hbos-pthread-test"
${CC:-cc} -O2 -pthread tests/linux_smp_vm.c -o "$ROOTFS/usr/bin/hbos-smp-vm-test"
${CC:-cc} -O2 -pthread tests/linux_loopback.c -o "$ROOTFS/usr/bin/hbos-loopback-test"
${CC:-cc} -O2 -pthread tests/linux_loopback_epoll.c \
    -o "$ROOTFS/usr/bin/hbos-loopback-epoll-test"
[ -x "$ROOTFS/usr/bin/hbos-loopback-epoll-test" ] || \
    die "无法创建 guest epoll 回归探针"
${CC:-cc} -O2 tests/linux_dns.c -o "$ROOTFS/usr/bin/hbos-dns-test"
${CC:-cc} -O2 tests/linux_netlink.c -o "$ROOTFS/usr/bin/hbos-netlink-test"
${CC:-cc} -O2 tests/linux_clear_child_tid_kill.c \
    -o "$ROOTFS/usr/bin/hbos-clear-child-tid-kill-test"
${CC:-cc} -O2 tests/linux_alsa_pcm.c -L"$ROOTFS/usr/lib/x86_64-linux-gnu" \
    -Wl,-rpath-link,"$ROOTFS/usr/lib/x86_64-linux-gnu" \
    -l:libasound.so.2 -o "$ROOTFS/usr/bin/hbos-alsa-test"
if [ -f build/tmp/xdg-shell-server-protocol.c ] && [ -f build/tmp/xdg-shell-server-protocol.h ]; then
    ${CC:-cc} -O2 -Ibuild/tmp tools/hbos_wl_fb.c build/tmp/xdg-shell-server-protocol.c \
        -L"$ROOTFS/usr/lib/x86_64-linux-gnu" \
        -Wl,-rpath-link,"$ROOTFS/usr/lib/x86_64-linux-gnu" \
        -l:libwayland-server.so.0 -o "$ROOTFS/usr/bin/hbos_wl_fb"
fi
if [ -f tools/libhbos_wl_virgl.c ]; then
    ${CC:-cc} -shared -fPIC -O2 -Wall -Wextra -I/usr/include/libdrm \
        tools/libhbos_wl_virgl.c \
        -L"$ROOTFS/usr/lib/x86_64-linux-gnu" \
        -Wl,-rpath-link,"$ROOTFS/usr/lib/x86_64-linux-gnu" \
        -ldl -l:libwayland-client.so.0 \
        -o "$ROOTFS/usr/lib/libhbos_wl_virgl.so"
fi
ROOTFS_ABS=$(readlink -f "$ROOTFS")
OUT_ABS=$(readlink -f "$(dirname "$OUT")")/$(basename "$OUT")
case "$OUT_ABS/" in
    "$ROOTFS_ABS"/*) die "输出路径位于 rootfs 内部: $OUT_ABS" ;;
esac

MISSING=()
for f in "${REQUIRED[@]}"; do
    [ -e "$ROOTFS/$f" ] || MISSING+=("$f")
done
if [ "${#MISSING[@]}" -gt 0 ]; then
    printf '错误: rootfs 缺少 %d 个关键文件，拒绝打包（否则镜像能启动但进不了桌面）:\n' \
        "${#MISSING[@]}" >&2
    printf '  - %s\n' "${MISSING[@]}" >&2
    printf 'rootfs: %s\n' "$ROOTFS_ABS" >&2
    exit 1
fi

NFILES=$(find "$ROOTFS" -xdev -type f | wc -l)
NDIRS=$(find "$ROOTFS" -xdev -type d | wc -l)
[ "$NFILES" -gt 100 ] || die "rootfs 看起来是空的（仅 $NFILES 个文件）: $ROOTFS_ABS"

mkdir -p "$(dirname "$OUT")"

# ---- 2. free space precheck ------------------------------------------------
# Peak usage is the whole disk image plus the standalone partition image; the
# previous image stays in place until the atomic rename, so count it too.
IMG_BYTES=$(numfmt --from=iec "$IMG_SIZE")
PART_BYTES=$((IMG_BYTES - PART_START_LBA * 512))
NEED_BYTES=$((IMG_BYTES + PART_BYTES + 512 * 1024 * 1024))
AVAIL_BYTES=$(df -B1 --output=avail "$(dirname "$OUT")" | tail -1 | tr -d ' ')
if [ "$AVAIL_BYTES" -lt "$NEED_BYTES" ]; then
    die "$(printf '磁盘空间不足: 需要 %.2f GiB（镜像 %.2f GiB + 分区 %.2f GiB + 512 MiB 余量），%s 仅剩 %.2f GiB' \
        "$(awk -v b="$NEED_BYTES" 'BEGIN{printf "%.2f", b/1073741824}')" \
        "$(awk -v b="$IMG_BYTES"  'BEGIN{printf "%.2f", b/1073741824}')" \
        "$(awk -v b="$PART_BYTES" 'BEGIN{printf "%.2f", b/1073741824}')" \
        "$(dirname "$OUT")" \
        "$(awk -v b="$AVAIL_BYTES" 'BEGIN{printf "%.2f", b/1073741824}')")"
fi
printf '空间   : 需要 %s（镜像+分区+余量），%s 可用 %s\n' \
    "$(numfmt --to=iec "$NEED_BYTES")" "$(dirname "$OUT")" "$(numfmt --to=iec "$AVAIL_BYTES")"

WORK=$(mktemp -d "$(dirname "$OUT")/.tmp-kde-img.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

# ---- 3. rootfs snapshot stamp ---------------------------------------------
NEWEST=$(find "$ROOTFS" -xdev -type f -newermt '-30 minutes' 2>/dev/null | wc -l)
NEWEST_MTIME=$(find "$ROOTFS" -xdev -type f -printf '%T@\n' 2>/dev/null | awk 'BEGIN{m=0} {if ($1+0>m) m=$1+0} END{printf "%.0f", m}')
NEWEST_MTIME=$(date -d "@${NEWEST_MTIME%%.*}" '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo unknown)

printf '=== HBOS KDE image ===\n'
printf 'rootfs : %s (%s 个文件, %s 个目录, %s)\n' \
    "$ROOTFS_ABS" "$NFILES" "$NDIRS" "$(du -sh "$ROOTFS" | cut -f1)"
printf '快照   : 最新 mtime %s，近 30 分钟内有改动 %s 个文件\n' "$NEWEST_MTIME" "$NEWEST"
printf '输出   : %s (%s)\n\n' "$OUT_ABS" "$IMG_SIZE"
START=$SECONDS

# ---- 4. standalone ext2 partition -----------------------------------------
PART="$WORK/part.img"
FS_BLOCKS=$((PART_BYTES / FS_BLOCK_SIZE))
if ! truncate -s "$PART_BYTES" "$PART" 2>/dev/null; then
    dd if=/dev/zero of="$PART" bs=1M count=$((PART_BYTES / 1048576)) status=none
fi

MKE2FS_ARGS=(-t ext2 -q -b "$FS_BLOCK_SIZE" -I "$FS_INODE_SIZE" -N "$FS_INODES")
if [ "$REPRODUCIBLE" -eq 1 ]; then
    # Fixed UUID/hash seed plus a fixed timestamp inside every inode makes two
    # runs over an unchanged rootfs byte-identical.
    MKE2FS_ARGS+=(-U 6b4f3c1e-8d2a-4f7b-9c5e-0a1b2c3d4e5f
                  -E "hash_seed=9f8e7d6c-5b4a-4938-8271-60513f2e1d0c")
    export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-1735689600}
fi

echo "[1/4] 构建 ext2 分区（${FS_BLOCKS} 个 ${FS_BLOCK_SIZE}B 块, ${FS_INODES} inodes）..."
mke2fs "${MKE2FS_ARGS[@]}" -d "$ROOTFS" "$PART" "$FS_BLOCKS"

# ---- 5. verify the filesystem before it can reach the guest ----------------
echo "[2/4] 校验 ext2 分区 (e2fsck -fn)..."
if ! FSCK_OUT=$(e2fsck -fn "$PART" 2>&1); then
    printf '%s\n' "$FSCK_OUT" >&2
    die "e2fsck 校验失败，拒绝产出镜像"
fi
case "$FSCK_OUT" in
    *"FILE SYSTEM WAS MODIFIED"*) die "e2fsck 报告文件系统不一致：$FSCK_OUT" ;;
esac

SB=$(dumpe2fs -h "$PART" 2>/dev/null)
FS_INO_TOTAL=$(awk -F': *' '/^Inode count/{print $2}' <<<"$SB")
FS_INO_FREE=$(awk -F': *' '/^Free inodes/{print $2}' <<<"$SB")
FS_BLK_TOTAL=$(awk -F': *' '/^Block count/{print $2}' <<<"$SB")
FS_BLK_FREE=$(awk -F': *' '/^Free blocks/{print $2}' <<<"$SB")
FS_BS=$(awk -F': *' '/^Block size/{print $2}' <<<"$SB")
[ "$FS_BS" = "$FS_BLOCK_SIZE" ] || die "块大小不符: 期望 $FS_BLOCK_SIZE, 实际 $FS_BS"
[ "${FS_INO_FREE:-0}" -gt 0 ] || die "inode 已耗尽（$FS_INO_TOTAL 个全用光），rootfs 超出几何上限"
# <1% free blocks means the next rootfs edit cannot be packed; fail loudly
# instead of shipping an image that is one commit away from breaking.
[ $((FS_BLK_FREE * 100 / FS_BLK_TOTAL)) -ge 1 ] || \
    die "空闲块仅 $FS_BLK_FREE/$FS_BLK_TOTAL (<1%)，rootfs 已接近镜像容量上限"

# ---- 6. embed into MBR disk image -----------------------------------------
echo "[3/4] 组装 MBR 磁盘镜像..."
DISK="$WORK/disk.img"
if truncate -s "$IMG_BYTES" "$DISK" 2>/dev/null; then
    printf 'label: dos\nstart=%s, type=83\n' "$PART_START_LBA" | sfdisk -q "$DISK"
    dd if="$PART" of="$DISK" bs=1M seek=$((PART_START_LBA * 512 / 1048576)) conv=notrunc status=none
else
    dd if=/dev/zero of="$DISK" bs=1M count=$((PART_START_LBA * 512 / 1048576)) status=none
    cat "$PART" >> "$DISK"
    printf 'label: dos\nstart=%s, type=83\n' "$PART_START_LBA" | sfdisk -q "$DISK"
fi

# Read the partition back out of the finished disk and compare digests: this
# catches a truncated or misaligned dd, the one way the assembly can silently
# corrupt an otherwise verified filesystem.
PART_SHA=$(sha256sum "$PART" | cut -d' ' -f1)
DISK_SHA=$(dd if="$DISK" bs=1M skip=$((PART_START_LBA * 512 / 1048576)) status=none | sha256sum | cut -d' ' -f1)
[ "$PART_SHA" = "$DISK_SHA" ] || \
    die "分区回读校验失败：嵌入后的数据 ($DISK_SHA) 与分区镜像 ($PART_SHA) 不一致"
printf '      分区回读 sha256 %s… 一致\n' "${PART_SHA:0:16}"

# ---- 7. atomic publish ----------------------------------------------------
echo "[4/4] 原子替换 $OUT_ABS ..."
chmod 644 "$DISK"
mv -f "$DISK" "$OUT_ABS"

ELAPSED=$((SECONDS - START))
printf '\n=== 完成 ===\n'
printf '镜像   : %s\n' "$OUT_ABS"
printf '大小   : %s 字节 (%s)\n' "$(stat -c %s "$OUT_ABS")" "$(du -h "$OUT_ABS" | cut -f1)"
printf 'inode  : %s/%s 已用, 空闲 %s\n' \
    "$((FS_INO_TOTAL - FS_INO_FREE))" "$FS_INO_TOTAL" "$FS_INO_FREE"
printf '数据块 : %s/%s 已用 (%s%%), 块大小 %s\n' \
    "$((FS_BLK_TOTAL - FS_BLK_FREE))" "$FS_BLK_TOTAL" \
    "$(( (FS_BLK_TOTAL - FS_BLK_FREE) * 100 / FS_BLK_TOTAL ))" "$FS_BS"
printf '耗时   : %s 秒\n' "$ELAPSED"
printf '快照   : rootfs 最新 mtime %s\n' "$NEWEST_MTIME"
[ "$NEWEST" -gt 0 ] && printf '提示   : 打包期间有 %s 个文件在近 30 分钟内被改过，本镜像只反映上述时刻\n' "$NEWEST"
exit 0
