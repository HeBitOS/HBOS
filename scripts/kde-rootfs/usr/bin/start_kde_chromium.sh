#!/usr/bin/bash
export HOME=/tmp/home
export XDG_RUNTIME_DIR=/tmp/runtime-0
export XDG_CONFIG_HOME=/tmp/home/.config
export XDG_DATA_HOME=/tmp/home/.local/share
export XDG_CACHE_HOME=/tmp/home/.cache
export XDG_DATA_DIRS=/usr/share:/usr/local/share
export XDG_CONFIG_DIRS=/etc/xdg
export XDG_MENU_PREFIX=plasma-
export XDG_CURRENT_DESKTOP=KDE
export KDE_FULL_SESSION=true
export KDE_SESSION_VERSION=6
export LC_ALL=C.UTF-8
export KWIN_COMPOSE=Q
export QT_QUICK_BACKEND=software
unset QSG_RHI_BACKEND
# 禁用：Qt6 没有 wayland-shm 客户端插件（只有 wayland-egl），
# 设了会报 Failed to load client buffer integration 并让客户端拿不到 buffer。
unset QT_WAYLAND_CLIENT_BUFFER_INTEGRATION
export MESA_SHADER_CACHE_DISABLE=true
export QT_PLUGIN_PATH=/usr/lib/x86_64-linux-gnu/qt6/plugins
export QML2_IMPORT_PATH=/usr/lib/x86_64-linux-gnu/qt6/qml
export SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt
export XCURSOR_THEME=breeze_cursors
export XCURSOR_SIZE=24

/usr/bin/mkdir -p /tmp/runtime-0 /tmp/home/.config /tmp/home/.local/share /tmp/home/.cache /tmp/home/Desktop /tmp/home/.local/share/konsole /tmp/home/.pki /var/cache/hbos/config/chromium /var/cache/hbos/config/chromium/Default /var/cache/hbos/chromium /var/cache/hbos/chromium-profile/Default /var/cache/hbos/chromium-profile/Default/Cache /var/cache/hbos/chromium-profile/Default/Cache/Cache_Data
/usr/bin/chmod 700 /tmp/runtime-0
printf '[Mouse]\ncursorTheme=breeze_cursors\ncursorSize=24\n' > /tmp/home/.config/kcminputrc
/usr/bin/cp /etc/xdg/kwinrulesrc /tmp/home/.config/kwinrulesrc 2>/dev/null || true

/usr/bin/hbos-pthread-test
echo "HBOS_PTHREAD_EXIT=$?"

/usr/bin/hbos-smp-vm-test
echo "HBOS_SMP_VM_EXIT=$?"

/usr/bin/hbos-dns-test
echo "HBOS_DNS_EXIT=$?"

/usr/bin/hbos-netlink-test
echo "HBOS_NETLINK_EXIT=$?"

/usr/bin/hbos-loopback-test
echo "HBOS_LOOPBACK_EXIT=$?"

/usr/bin/hbos-loopback-epoll-test
echo "HBOS_LOOPBACK_EPOLL_EXIT=$?"

/usr/bin/hbos-clear-child-tid-kill-test
echo "HBOS_CLEARTID_KILL_EXIT=$?"

/usr/bin/hbos-alsa-test
echo "HBOS_ALSA_EXIT=$?"

ulimit -n 256
/usr/bin/dbus-daemon --session --address=unix:path=/tmp/dbus-session --fork
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-session

# 本轮只开 plasmashell 一类日志（kwin_core 已证明对本问题没信息量，且拖慢单核）。
export QT_LOGGING_RULES="kde.plasmashell=true"

# 壁纸排查：plasmashell 的 stderr 落到 ext2（宿主 debugfs 读回）。
/usr/bin/mkdir -p /var/cache/hbos/diag /var/cache/hbos/config
/usr/bin/hbos-sqlite-test
echo "HBOS_SQLITE_EXIT=$?"

/usr/bin/hbos_wl_fb wayland-fb /usr/bin/kwin_wayland \
    --wayland-display wayland-fb \
    --width 1920 --height 1080 \
    --socket wayland-0 \
    --no-lockscreen \
    --exit-with-session "/usr/bin/bash /usr/bin/kde_session.sh"
echo "KDE_SESSION_EXIT=$?"
