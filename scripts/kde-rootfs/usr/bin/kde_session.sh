#!/usr/bin/bash
exec 2>&1
export HOME=/tmp/home SHELL=/usr/bin/bash
export XDG_RUNTIME_DIR=/tmp/runtime-0
export XDG_CONFIG_HOME=/tmp/home/.config
export XDG_CACHE_HOME=/var/cache/hbos
export XDG_DATA_HOME=/tmp/home/.local/share
export XDG_DATA_DIRS=/usr/share:/usr/local/share XDG_CONFIG_DIRS=/etc/xdg
export XDG_MENU_PREFIX=plasma- XDG_CURRENT_DESKTOP=KDE
export KDE_FULL_SESSION=true KDE_SESSION_VERSION=6 LC_ALL=C.UTF-8
export XCURSOR_THEME=breeze_cursors XCURSOR_SIZE=24
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-session
export QT_QUICK_BACKEND=software QT_QPA_PLATFORM=wayland
export MESA_SHADER_CACHE_DISABLE=true
export QT_PLUGIN_PATH=/usr/lib/x86_64-linux-gnu/qt6/plugins
export QML2_IMPORT_PATH=/usr/lib/x86_64-linux-gnu/qt6/qml
export SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt
unset QSG_RHI_BACKEND QT_WAYLAND_CLIENT_BUFFER_INTEGRATION
browser_url=${HBOS_BROWSER_URL:-https://www.bilibili.com/}
export QT_LOGGING_RULES="*=false;kde.plasmashell=true"
/usr/bin/kded6 2>/dev/null &
/usr/lib/x86_64-linux-gnu/libexec/kactivitymanagerd 2>/dev/null &
echo HBOS_PLASMASHELL_START
/usr/bin/plasmashell --no-respawn &
PLASMA_PID=$!
echo "HBOS_PLASMASHELL_PID=$PLASMA_PID"
sleep 2
if kill -0 "$PLASMA_PID" 2>/dev/null; then
    echo HBOS_PLASMASHELL_ALIVE
else
    echo HBOS_PLASMASHELL_EXITED
fi
show_konsole=${HBOS_SHOW_KONSOLE:-1}
[ -e /etc/hbos-kde-no-konsole ] && show_konsole=0
if [ "$show_konsole" = 1 ]; then
    cat > /tmp/home/.bashrc << 'EOF'
uname -r
/usr/bin/fastfetch
EOF
    (/usr/bin/konsole --nofork --workdir /tmp/home) &
fi
if [ ! -e /etc/hbos-no-chromium ]; then
(
    sleep 6
    rm -rf /var/cache/hbos/chromium-profile/Default/Sessions /var/cache/hbos/chromium-profile/Singleton* 2>/dev/null || true
    unset XDG_DATA_DIRS XDG_CONFIG_DIRS XDG_MENU_PREFIX MESA_SHADER_CACHE_DISABLE
    unset QT_QUICK_BACKEND QT_QPA_PLATFORM QT_PLUGIN_PATH QML2_IMPORT_PATH
    unset KDE_FULL_SESSION KDE_SESSION_VERSION
    exec /usr/lib/chromium/chromium \
        --no-sandbox --no-zygote --single-process --ozone-platform=wayland \
        --use-gl=angle --use-angle=swiftshader --enable-unsafe-swiftshader \
        --no-first-run --disable-http2 --disable-quic \
        --ssl-version-max=tls1.2 \
        --disable-session-crashed-bubble \
        --enable-logging=stderr --log-level=0 \
        --disable-background-networking --disable-component-update \
        --disable-domain-reliability --disable-sync --no-pings \
        --renderer-process-limit=2 --js-flags=--max-old-space-size=1024 \
        --alsa-output-device=default --autoplay-policy=no-user-gesture-required --window-size=1000,700 --user-data-dir=/var/cache/hbos/chromium-profile \
        "$browser_url"
) &
fi
wait "$PLASMA_PID"
