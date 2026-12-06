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
export MALLOC_ARENA_MAX=2
export MALLOC_TRIM_THRESHOLD_=65536
export JAVA_HOME=/usr/lib/jvm/java-25-openjdk
export HMCL_JAVA_HOME=/usr/lib/jvm/java-25-openjdk
# 只有 Xwayland 真的监听 /tmp/.X11-unix/X0 时才导出 DISPLAY。
# 否则 Mesa EGL 会选中 X11/DRI2 平台并报 "egl: failed to create dri2 screen"，
# 导致 SDL/GLFW 拿不到 GL 上下文（MC 26.3 报 Could not initialize EGL）。
if [ -S /tmp/.X11-unix/X0 ]; then
    export DISPLAY=${DISPLAY:-:0}
else
    unset DISPLAY
fi
/usr/bin/mkdir -p /tmp/home/Desktop /tmp/home/.config /var/cache/hbos/qmlcache
printf 'XDG_DESKTOP_DIR="/tmp/home/Desktop"\n' > /tmp/home/.config/user-dirs.dirs
ln -sfn /opt/minecraft/8888 /tmp/home/8888 2>/dev/null || true
cp -f /usr/share/applications/minecraft-26.3.desktop /tmp/home/Desktop/minecraft-26.3.desktop 2>/dev/null || true
cp -f /usr/share/applications/hbos-installer.desktop /tmp/home/Desktop/hbos-installer.desktop 2>/dev/null || true
chmod +x /tmp/home/Desktop/minecraft-26.3.desktop /tmp/home/Desktop/hbos-installer.desktop 2>/dev/null || true
echo "HBOS_DESKTOP_INIT=$(/usr/bin/ls -la /tmp/home/Desktop 2>&1 | /usr/bin/tr '\n' ';')" > /dev/console
unset QSG_RHI_BACKEND QT_WAYLAND_CLIENT_BUFFER_INTEGRATION
browser_url=${HBOS_BROWSER_URL:-https://www.bilibili.com/}
export QT_MESSAGE_PATTERN="[%{time process}] %{category}: %{message}"
export QT_LOGGING_RULES="kde.plasmashell=true;kf.kded=true;kf.kio.workers.desktop=true;org.kde.plasma.desktop*=true;*.critical=true;*.warning=true"
kde_light=0
if [ -e /etc/hbos-kde-light ] || [ "${HBOS_KDE_LIGHT:-0}" = 1 ]; then
    kde_light=1
fi
/usr/bin/mkdir -p /var/cache/hbos/diag
cat > /tmp/home/.config/kded5rc << 'EOF'
[Module-desktopnotifier]
autoload=true
[Module-appmenu]
autoload=false
[Module-colorcorrectlocationupdater]
autoload=false
[Module-device_automounter]
autoload=false
[Module-devicenotifications]
autoload=false
[Module-donationmessage]
autoload=false
[Module-freespacenotifier]
autoload=false
[Module-geotimezoned]
autoload=false
[Module-kded_touchpad]
autoload=false
[Module-keyboard]
autoload=false
[Module-mprisservice]
autoload=false
[Module-oom-notifier]
autoload=false
[Module-plasma_accentcolor_service]
autoload=false
[Module-plasma-session-shortcuts]
autoload=false
[Module-remotenotifier]
autoload=false
[Module-soliduiserver]
autoload=false
EOF
show_konsole=${HBOS_SHOW_KONSOLE:-1}
[ -e /etc/hbos-kde-no-konsole ] && show_konsole=0
[ "$kde_light" = 1 ] && show_konsole=0
/usr/lib/x86_64-linux-gnu/libexec/kactivitymanagerd > /var/cache/hbos/diag/kamd.log 2>&1 &
/usr/bin/kded6 > /var/cache/hbos/diag/kded6.log 2>&1 &
/usr/bin/plasmashell > /var/cache/hbos/diag/plasmashell.log 2>&1 &
PLASMA_PID=$!
echo "HBOS_PLASMASHELL_PID=$PLASMA_PID"
(
    w=0
    while [ "$w" -lt 40 ] && kill -0 "$PLASMA_PID" 2>/dev/null; do
        log_txt=$(< /var/cache/hbos/diag/plasmashell.log 2>/dev/null || true)
        case "$log_txt" in
            *"Plasma Shell startup completed"*)
                echo "HBOS_KDE_READY" > /dev/console
                break
                ;;
        esac
        sleep 0.5
        w=$((w + 1))
    done
    if [ "$show_konsole" = 1 ]; then
        cat > /tmp/home/.bashrc << 'EOF'
uname -r
/usr/bin/fastfetch
EOF
        (/usr/bin/konsole --nofork --workdir /tmp/home) &
    fi
) &
if [ "$kde_light" = 0 ] && [ "${HBOS_NO_CHROMIUM:-0}" != 1 ] && [ ! -e /etc/hbos-no-chromium ]; then
(
    sleep 90
    {
        echo "=== DESKTOP ==="
        /usr/bin/ls -la /tmp/home/Desktop 2>&1
        echo "=== CONFIG ==="
        /usr/bin/ls -la /tmp/home/.config 2>&1
        echo "=== USER-DIRS ==="
        /usr/bin/cat /tmp/home/.config/user-dirs.dirs 2>&1
        echo "=== APPLETSRC ==="
        /usr/bin/cat /tmp/home/.config/plasma-org.kde.plasma.desktop-appletsrc 2>&1
    } > /var/cache/hbos/diag/desktop-state.txt 2>/dev/null || true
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
if [ -e /etc/hbos-launch-mc ]; then
    (
        i=0
        while [ "$i" -lt 40 ]; do
            log_txt=$(< /var/cache/hbos/diag/plasmashell.log 2>/dev/null || true)
            case "$log_txt" in
                *"Plasma Shell startup completed"*) break ;;
            esac
            sleep 0.5
            i=$((i + 1))
        done
        /usr/bin/mkdir -p /var/cache/hbos
        mc_mode=$(cat /etc/hbos-launch-mc 2>/dev/null || echo direct)
        echo "HBOS_MC_LAUNCH mode=$mc_mode wayland=${WAYLAND_DISPLAY:-missing} display=${DISPLAY:-}" > /dev/console
        if [ "$mc_mode" = "hmcl" ]; then
            /usr/bin/bash /usr/bin/minecraft-26.3 > /var/cache/hbos/hmcl.log 2>&1 &
            wait "$!"
        else
            /usr/bin/bash /usr/bin/minecraft-26.3-direct > /dev/console 2>&1
        fi
        MC_RC=$?
        echo "HBOS_MC_EXIT=$MC_RC" >> /var/cache/hbos/mc-26.3.log
        echo "HBOS_MC_EXIT=$MC_RC" > /dev/console
    ) &
fi
while kill -0 "$PLASMA_PID" 2>/dev/null; do
    sleep 10
done
wait "$PLASMA_PID" 2>/dev/null
PLASMA_RC=$?
echo "HBOS_PLASMASHELL_DONE rc=$PLASMA_RC" > /dev/console
/usr/bin/tail -n 25 /var/cache/hbos/diag/plasmashell.log > /dev/console 2>/dev/null || true
wait
