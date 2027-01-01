#!/bin/sh
# 车机本地假云端启动脚本（127.0.0.1:443）
# 脚本放在 /var/wany/fakecloud/fakecloud_start.sh，同目录还有 fakecloud/payload.json/root-emsign.pem
BASE=/var/wany/fakecloud
RUN=/run/tesla/fakecloud
BIN=$BASE/fakecloud
LOG=$RUN/fakecloud_srv.log
PID=$RUN/fakecloud_srv.pid
SS=/sbin/ss
[ -x "$SS" ] || SS=ss
# /var 是 noexec，先尝试 remount exec（本车实测可行，重启后恢复原样）
if grep -q ' /var .*noexec' /proc/mounts 2>/dev/null; then
  mount -o remount,exec /var 2>/dev/null || true
fi
# remount 失败时兜底：把安装目录 bind 到 /tmp/fakecloud，从 /tmp 运行
if grep -q ' /var .*noexec' /proc/mounts 2>/dev/null; then
  mkdir -p /tmp/fakecloud 2>/dev/null
  if mount --bind "$BASE" /tmp/fakecloud 2>/dev/null; then
    mount -o remount,exec,bind /tmp/fakecloud 2>/dev/null || true
    BIN=/tmp/fakecloud/fakecloud
  fi
fi
mkdir -p "$RUN"
chmod 755 "$RUN" 2>/dev/null || true

# 修正安装文件权限：主程序/启动脚本 755，配置/根证书 644（可重复执行）
chmod 755 "$BASE/fakecloud" "$BASE/fakecloud_start.sh" 2>/dev/null || true
chmod 644 "$BASE/payload.json" "$BASE/root-emsign.pem" 2>/dev/null || true

echo "[fakecloud] 开始 $(date '+%Y-%m-%d %H:%M:%S')"
if [ ! -x "$BIN" ]; then
  echo "[fakecloud] 错误：缺少可执行文件 $BIN"
  exit 1
fi

# 停掉旧实例，直接从 /var/wany/fakecloud 运行（先 TERM，不退再 KILL）
stop_pid() {
  SP=$1
  case "$SP" in ''|*[!0-9]*) return 0 ;; esac
  kill -0 "$SP" 2>/dev/null || return 0
  echo "[fakecloud] 正在停止旧主服务 pid=$SP"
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
if [ -f "$PID" ]; then
  P=$(cat "$PID" 2>/dev/null)
  stop_pid "$P"
fi
# PID 文件过期/缺失时，兜底清理实际监听 127.0.0.1:443 的 fakecloud 进程
LISTEN_PID=$($SS -lntp 2>/dev/null | grep '127.0.0.1:443 ' | sed -n 's/.*pid=\([0-9][0-9]*\).*/\1/p' | head -n 1)
if [ -n "$LISTEN_PID" ] && kill -0 "$LISTEN_PID" 2>/dev/null; then
  LISTEN_CMD=$(tr '\0' ' ' < "/proc/$LISTEN_PID/cmdline" 2>/dev/null || true)
  case "$LISTEN_CMD" in
    *fakecloud*-listen*)
      stop_pid "$LISTEN_PID"
      ;;
    *)
      echo "[fakecloud] 错误：端口 127.0.0.1:443 被进程 $LISTEN_PID 占用：$LISTEN_CMD"
      exit 1
      ;;
  esac
fi
# 等旧进程释放端口
i=0
while [ $i -lt 30 ] && $SS -lnt 2>/dev/null | grep -q '127.0.0.1:443 '; do
  i=$((i + 1))
  sleep 0.1
done
if $SS -lnt 2>/dev/null | grep -q '127.0.0.1:443 '; then
  echo "[fakecloud] 错误：停止旧主服务后 127.0.0.1:443 仍未释放"
  $SS -lntp 2>/dev/null | grep '127.0.0.1:443 ' || true
  exit 1
fi
setsid "$BIN" -listen 127.0.0.1:443 -payload "$BASE/payload.json" >> "$LOG" 2>&1 < /dev/null &
echo $! > "$PID"

i=0
while [ $i -lt 30 ]; do
  if $SS -lnt 2>/dev/null | grep -q '127.0.0.1:443 '; then
    break
  fi
  i=$((i + 1))
  sleep 0.1
done
if ! $SS -lnt 2>/dev/null | grep -q '127.0.0.1:443 '; then
  echo "[fakecloud] 错误：主服务未监听 127.0.0.1:443；hosts/CA 未修改"
  tail -20 "$LOG" 2>/dev/null
  exit 1
fi
echo "[fakecloud] 主服务已监听 127.0.0.1:443"

# 卸载 fakecloud 自己的旧 bind 挂载（源文件被替换/删除后也能清理），不误卸系统挂载
unmount_fc_mount() {
  UT=$1
  while grep " $UT " /proc/self/mountinfo 2>/dev/null | grep -q fakecloud; do
    echo "[fakecloud] 正在卸载旧挂载 $UT"
    umount "$UT" 2>/dev/null || umount -l "$UT" 2>/dev/null || return 1
  done
  return 0
}

# hosts：保留原内容，去掉旧 api-prd 映射，再把 api-prd 指向 127.0.0.1
# 用「/etc/hosts 与 /run/tesla/fakecloud/fakecloud_hosts 是否同一文件（-ef）」判断 bind 挂载是否生效，不依赖挂载数量
HOSTS_SRC="$RUN/fakecloud_hosts"
if [ -f "$HOSTS_SRC" ] && [ /etc/hosts -ef "$HOSTS_SRC" ] && grep -qx '127\.0\.0\.1 api-prd\.vn\.cloud\.tesla\.cn' /etc/hosts 2>/dev/null; then
  echo "[fakecloud] hosts 已生效"
else
  if ! unmount_fc_mount /etc/hosts; then
    echo "[fakecloud] 错误：无法卸载旧的 /etc/hosts 挂载"
    exit 1
  fi
  grep -vE '[[:space:]]api-prd\.vn\.cloud\.tesla\.cn([[:space:]]|$)' /etc/hosts > "$HOSTS_SRC.new" 2>/dev/null
  if [ ! -s "$HOSTS_SRC.new" ]; then
    cp /etc/hosts "$HOSTS_SRC.new"
  fi
  printf '\n127.0.0.1 api-prd.vn.cloud.tesla.cn\n' >> "$HOSTS_SRC.new"
  mv -f "$HOSTS_SRC.new" "$HOSTS_SRC"
  chmod 644 "$HOSTS_SRC"
  if mount --bind "$HOSTS_SRC" /etc/hosts; then
    echo "[fakecloud] hosts 已绑定到本地回环"
  else
    echo "[fakecloud] 警告：hosts 挂载失败"
  fi
fi

# CA：原系统 CA 备份 + 假根证书，追加一次后 mount --bind
ORIG="$BASE/sysca.orig.crt"
if [ ! -s "$ORIG" ]; then
  cp /etc/ssl/certs/ca-certificates.crt "$ORIG" || exit 1
fi
CA_SRC="$RUN/fakecloud_ca.crt"
if [ -f "$CA_SRC" ] && [ /etc/ssl/certs/ca-certificates.crt -ef "$CA_SRC" ]; then
  echo "[fakecloud] CA 已生效"
else
  if ! unmount_fc_mount /etc/ssl/certs/ca-certificates.crt; then
    echo "[fakecloud] 错误：无法卸载旧的系统 CA 挂载"
    exit 1
  fi
  cat "$ORIG" "$BASE/root-emsign.pem" > "$CA_SRC.new"
  mv -f "$CA_SRC.new" "$CA_SRC"
  chmod 644 "$CA_SRC"
  if mount --bind "$CA_SRC" /etc/ssl/certs/ca-certificates.crt; then
    echo "[fakecloud] CA 已绑定"
  else
    echo "[fakecloud] 警告：CA 挂载失败"
  fi
fi

# Web 控制台（可选，供启动器 App「假云端」页面使用）：127.0.0.1:18888
UI_PORT=18888
UI_BIN="$BIN"
UI_SOCK=$RUN/fakecloud_ui.sock
UI_PID=$RUN/fakecloud_ui.pid
# 先停掉旧的控制台进程（pid 文件 + pidof 兜底），保证换新二进制后能重启生效
if [ -f "$UI_PID" ]; then
  P=$(cat "$UI_PID" 2>/dev/null)
  case "$P" in ''|*[!0-9]*) P= ;; esac
  if [ -n "$P" ] && kill -0 "$P" 2>/dev/null; then
    echo "[fakecloud] 正在停止旧控制台 pid=$P"
    kill "$P" 2>/dev/null
    sleep 0.2
    kill -9 "$P" 2>/dev/null
  fi
fi
for P in $(pidof fakecloud_ui 2>/dev/null); do
  echo "[fakecloud] 正在停止旧控制台 pid=$P"
  kill -9 "$P" 2>/dev/null
done
rm -f "$UI_SOCK" "$UI_PID"
if [ -x "$UI_BIN" ]; then
  setsid "$UI_BIN" ui -listen 127.0.0.1:$UI_PORT -unix "$UI_SOCK" -base "$BASE" -run "$RUN" -start-script "$BASE/fakecloud_start.sh" >> "$RUN/fakecloud_ui.log" 2>&1 < /dev/null &
  echo $! > "$UI_PID"
  i=0
  while [ $i -lt 20 ]; do
    [ -S "$UI_SOCK" ] && break
    i=$((i + 1))
    sleep 0.1
  done
  echo "[fakecloud] 控制台已启动 127.0.0.1:$UI_PORT"
  # Chromium 沙箱网络命名空间（chromium）与宿主隔离，页面访问不到宿主 127.0.0.1；
  # 在命名空间内起一个 socat 监听 127.0.0.1:18888，经 unix socket 转发到宿主上的 fakecloud_ui。
  if [ -S "$UI_SOCK" ] && command -v socat >/dev/null 2>&1 && ip netns list 2>/dev/null | grep -q '^chromium '; then
    if ip netns exec chromium $SS -lnt 2>/dev/null | grep -q "127.0.0.1:$UI_PORT "; then
      echo "[fakecloud] 控制台转发中继已在 chromium 网络命名空间监听"
    else
      setsid ip netns exec chromium socat TCP-LISTEN:$UI_PORT,bind=127.0.0.1,reuseaddr,fork UNIX-CONNECT:"$UI_SOCK" >> "$RUN/fakecloud_ui_relay.log" 2>&1 < /dev/null &
      echo $! > "$RUN/fakecloud_ui_relay.pid"
      echo "[fakecloud] 控制台转发中继已在 chromium 网络命名空间启动"
    fi
  fi
fi

# 启动器应用图标：把包内 webapp 复制到 Tesla 启动器目录（不依赖 register_app.sh）
WEB_SRC="$BASE/webapp/tesla.fakecloud"
APP_DST=/usr/tesla/UI/assets/web-apps/tesla.fakecloud
WEB_MARK="$BASE/webapp_reg.sum"
if [ -d "$WEB_SRC" ] && [ -d /usr/tesla/UI/assets/web-apps ]; then
  # 直接比对目标图标目录与包内文件，不再依赖 /run 下的标记文件；
  # 内容完全一致时不复制、不重启 QtCar，避免按钮启动/重启导致车机黑屏。
  ICON_SAME=0
  if [ -f "$APP_DST/webapp.json" ]; then
    ICON_SAME=1
    for f in $(cd "$WEB_SRC" && find . -type f 2>/dev/null); do
      REL=${f#./}
      A_SUM=$(md5sum "$WEB_SRC/$REL" 2>/dev/null | cut -d' ' -f1)
      B_SUM=$(md5sum "$APP_DST/$REL" 2>/dev/null | cut -d' ' -f1)
      if [ -z "$A_SUM" ] || [ "$A_SUM" != "$B_SUM" ]; then
        ICON_SAME=0
        break
      fi
    done
  fi
  if [ "$ICON_SAME" = 1 ]; then
    NEW_SUM=$(find "$WEB_SRC" -type f -exec md5sum {} \; 2>/dev/null | sort | md5sum | cut -d' ' -f1)
    [ -n "$NEW_SUM" ] && echo "$NEW_SUM" > "$WEB_MARK"
    echo "[fakecloud] 应用图标已注册"
  else
    rm -rf "$APP_DST"
    mkdir -p "$APP_DST" || true
    cp -a "$WEB_SRC"/. "$APP_DST"/ 2>/dev/null || true
    chmod 755 "$APP_DST" "$APP_DST/config" 2>/dev/null || true
    chmod 644 "$APP_DST/webapp.json" "$APP_DST"/*.png "$APP_DST"/webappLocData_*.json 2>/dev/null || true
    if [ -f "$APP_DST/webapp.json" ]; then
      NEW_SUM=$(find "$WEB_SRC" -type f -exec md5sum {} \; 2>/dev/null | sort | md5sum | cut -d' ' -f1)
      [ -n "$NEW_SUM" ] && echo "$NEW_SUM" > "$WEB_MARK"
      echo "[fakecloud] 应用图标已安装 $APP_DST"
      # 启动器只在 QtCar 启动时读取 webapp；仅首次安装/图标确实变化时重启 QtCar 刷新图标
      if pidof QtCar >/dev/null 2>&1; then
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
    else
      echo "[fakecloud] 警告：应用图标安装失败"
    fi
  fi
fi

echo "[fakecloud] 启动完成 $(date '+%Y-%m-%d %H:%M:%S')"
