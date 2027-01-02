#!/bin/sh
# Uninstalls fakecloud from the car. Runs on the car, as root:
#
#   sh fakecloud-0.1.15/uninstall.sh
#
# Stops the server and console, restores /etc/hosts and the system CA,
# removes the launcher icon and /var/wany/fakecloud.
set -eu

DEST="${DEST:-/var/wany/fakecloud}"
RUN=/run/tesla/fakecloud
APP_DST=/usr/tesla/UI/assets/web-apps/tesla.fakecloud
SS=/sbin/ss
[ -x "$SS" ] || SS=ss

die() { echo "错误：$*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "请在车机上以 root 身份运行。"
[ "$(uname -m)" = x86_64 ] || die "这不是特斯拉 MCU（AMD）x86_64 系统（当前：$(uname -m)）。"
[ "$DEST" != /var/wany/fakecloud ] || [ -d /usr/tesla/UI ] || die "请在车机上运行，不要在电脑上运行。"
case "$DEST" in
    /?*) ;;
    *) die "无效的 DEST：$DEST" ;;
esac
[ "$DEST" != / ] || die "拒绝删除 /"

stop_pid() {
    SP=$1
    LABEL=$2
    case "$SP" in ''|*[!0-9]*) return 0 ;; esac
    kill -0 "$SP" 2>/dev/null || return 0
    echo "[fakecloud] 正在停止$LABEL pid=$SP"
    kill "$SP" 2>/dev/null || true
    i=0
    while [ $i -lt 20 ] && kill -0 "$SP" 2>/dev/null; do
        i=$((i + 1))
        sleep 0.1
    done
    if kill -0 "$SP" 2>/dev/null; then
        kill -9 "$SP" 2>/dev/null || true
        sleep 0.2
    fi
}

# 停主服务（PID 文件 + 实际监听 127.0.0.1:443 的 fakecloud 进程）
if [ -f "$RUN/fakecloud_srv.pid" ]; then
    stop_pid "$(cat "$RUN/fakecloud_srv.pid" 2>/dev/null || true)" 主服务
fi
LISTEN_PID=$($SS -lntp 2>/dev/null | grep '127.0.0.1:443 ' | sed -n 's/.*pid=\([0-9][0-9]*\).*/\1/p' | head -n 1)
if [ -n "$LISTEN_PID" ] && kill -0 "$LISTEN_PID" 2>/dev/null; then
    LISTEN_CMD=$(tr '\0' ' ' < "/proc/$LISTEN_PID/cmdline" 2>/dev/null || true)
    case "$LISTEN_CMD" in
        *fakecloud*-listen*) stop_pid "$LISTEN_PID" 主服务 ;;
    esac
fi

# 停 Web 控制台（PID 文件 + 进程扫描兜底）
if [ -f "$RUN/fakecloud_ui.pid" ]; then
    stop_pid "$(cat "$RUN/fakecloud_ui.pid" 2>/dev/null || true)" 控制台
fi
for D in /proc/[0-9]*; do
    [ -r "$D/cmdline" ] || continue
    CMD=$(tr '\0' ' ' < "$D/cmdline" 2>/dev/null || true)
    case "$CMD" in
        *"/fakecloud_ui "*) stop_pid "${D##*/}" 控制台 ;;
        *"/fakecloud ui "*) stop_pid "${D##*/}" 控制台 ;;
    esac
done

# 停 dnsmasq hosts 注入守护
if [ -f "$RUN/fakecloud_dns_watch.pid" ]; then
    stop_pid "$(cat "$RUN/fakecloud_dns_watch.pid" 2>/dev/null || true)" "DNS 注入守护"
fi
for D in /proc/[0-9]*; do
    [ -r "$D/cmdline" ] || continue
    CMD=$(tr '\0' ' ' < "$D/cmdline" 2>/dev/null || true)
    case "$CMD" in
        *fakecloud_start.sh*--dns-watch*) stop_pid "${D##*/}" "DNS 注入守护" ;;
    esac
done

# 停 chromium 网络命名空间里的 18888 转发中继
if [ -f "$RUN/fakecloud_ui_relay.pid" ]; then
    stop_pid "$(cat "$RUN/fakecloud_ui_relay.pid" 2>/dev/null || true)" 控制台转发中继
fi
for D in /proc/[0-9]*; do
    [ -r "$D/cmdline" ] || continue
    CMD=$(tr '\0' ' ' < "$D/cmdline" 2>/dev/null || true)
    case "$CMD" in
        *socat*TCP-LISTEN:18888*UNIX-CONNECT:*fakecloud_ui.sock*) stop_pid "${D##*/}" 控制台转发中继 ;;
    esac
done

unmount_fc_mount() {
    UT=$1
    while grep " $UT " /proc/self/mountinfo 2>/dev/null | grep -q fakecloud; do
        echo "[fakecloud] 正在卸载旧挂载 $UT"
        umount "$UT" 2>/dev/null || umount -l "$UT" 2>/dev/null || return 1
    done
    return 0
}

# 还原 hosts 与系统 CA 的 bind 挂载
if unmount_fc_mount /etc/hosts; then
    echo "[fakecloud] 已还原 /etc/hosts"
fi
if unmount_fc_mount /etc/ssl/certs; then
    echo "[fakecloud] 已还原系统 CA 目录"
fi
CA_FILE=/etc/ssl/certs/ca-certificates.crt
if unmount_fc_mount "$CA_FILE"; then
    echo "[fakecloud] 已还原系统 CA"
fi
# 重启 dnsmasq，清除注入到其 minijail 命名空间的 hosts 映射
if command -v sv >/dev/null 2>&1; then
    sv restart /service/dnsmasq >/dev/null 2>&1 || sv restart dnsmasq >/dev/null 2>&1 || true
    echo "[fakecloud] 已恢复车机 DNS 解析"
fi
if grep -q ' /tmp/fakecloud ' /proc/mounts 2>/dev/null; then
    umount /tmp/fakecloud
    echo "[fakecloud] 已卸载 /tmp/fakecloud"
fi
rmdir /tmp/fakecloud 2>/dev/null || true

# 删除启动器应用图标并刷新 QtCar
REMOVED_ICON=0
if [ -d "$APP_DST" ]; then
    rm -rf "$APP_DST"
    echo "[fakecloud] 已删除启动器图标 $APP_DST"
    REMOVED_ICON=1
fi
if [ "$REMOVED_ICON" = 1 ] && pidof QtCar >/dev/null 2>&1; then
    echo "[fakecloud] 正在重启 QtCar 刷新应用图标…"
    if command -v sv >/dev/null 2>&1; then
        sv restart /service/qtcar 2>/dev/null || sv restart qtcar 2>/dev/null || true
    elif [ -x /etc/init.d/qtcar ]; then
        /etc/init.d/qtcar restart
    else
        echo "[fakecloud] 警告：没有 sv/init.d qtcar，请手动重启 QtCar"
    fi
    i=0
    while [ $i -lt 40 ]; do
        pidof QtCar >/dev/null 2>&1 && break
        i=$((i + 1))
        sleep 0.5
    done
fi

# 删除运行时文件与安装目录
rm -rf "$RUN"
echo "[fakecloud] 已删除 $RUN"
if [ -d "$DEST" ]; then
    rm -rf "$DEST"
    echo "[fakecloud] 已删除 $DEST"
else
    echo "[fakecloud] $DEST 不存在"
fi

echo "[fakecloud] 卸载完成"
