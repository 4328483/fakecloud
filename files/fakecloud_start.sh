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

echo "[fakecloud] start $(date)"
if [ ! -x "$BIN" ]; then
  echo "[fakecloud] ERROR missing or non-executable $BIN"
  exit 1
fi

# 停掉旧实例，直接从 /var/wany/fakecloud 运行（先 TERM，不退再 KILL）
if [ -f "$PID" ]; then
  P=$(cat "$PID" 2>/dev/null)
  case "$P" in ''|*[!0-9]*) P= ;; esac
  if [ -n "$P" ] && kill -0 "$P" 2>/dev/null; then
    kill "$P" 2>/dev/null
    i=0
    while [ $i -lt 20 ] && kill -0 "$P" 2>/dev/null; do
      i=$((i + 1))
      sleep 0.1
    done
    if kill -0 "$P" 2>/dev/null; then
      kill -9 "$P" 2>/dev/null
      sleep 0.2
    fi
  fi
fi

if $SS -lnt 2>/dev/null | grep -q '127.0.0.1:443 '; then
  echo "[fakecloud] port 127.0.0.1:443 already listening"
else
  setsid "$BIN" -listen 127.0.0.1:443 -payload "$BASE/payload.json" >> "$LOG" 2>&1 < /dev/null &
  echo $! > "$PID"
fi

i=0
while [ $i -lt 30 ]; do
  if $SS -lnt 2>/dev/null | grep -q '127.0.0.1:443 '; then
    break
  fi
  i=$((i + 1))
  sleep 0.1
done
if ! $SS -lnt 2>/dev/null | grep -q '127.0.0.1:443 '; then
  echo "[fakecloud] ERROR server not listening; hosts/CA unchanged"
  tail -20 "$LOG" 2>/dev/null
  exit 1
fi
echo "[fakecloud] server listening 127.0.0.1:443"

# hosts：保留原内容，去掉旧 api-prd 映射，再把 api-prd 指向 127.0.0.1
# 用「/etc/hosts 与 /run/tesla/fakecloud/fakecloud_hosts 是否同一文件（-ef）」判断 bind 挂载是否生效，不依赖挂载数量
HOSTS_SRC="$RUN/fakecloud_hosts"
if [ -f "$HOSTS_SRC" ] && [ /etc/hosts -ef "$HOSTS_SRC" ] && grep -qx '127\.0\.0\.1 api-prd\.vn\.cloud\.tesla\.cn' /etc/hosts 2>/dev/null; then
  echo "[fakecloud] hosts already active"
else
  if [ -f "$HOSTS_SRC" ] && [ /etc/hosts -ef "$HOSTS_SRC" ]; then
    umount /etc/hosts 2>/dev/null || true
  fi
  grep -vE '[[:space:]]api-prd\.vn\.cloud\.tesla\.cn([[:space:]]|$)' /etc/hosts > "$HOSTS_SRC.new" 2>/dev/null
  if [ ! -s "$HOSTS_SRC.new" ]; then
    cp /etc/hosts "$HOSTS_SRC.new"
  fi
  printf '\n127.0.0.1 api-prd.vn.cloud.tesla.cn\n' >> "$HOSTS_SRC.new"
  mv -f "$HOSTS_SRC.new" "$HOSTS_SRC"
  chmod 644 "$HOSTS_SRC"
  if mount --bind "$HOSTS_SRC" /etc/hosts; then
    echo "[fakecloud] hosts bound to loopback"
  else
    echo "[fakecloud] WARN hosts mount failed"
  fi
fi

# CA：原系统 CA 备份 + 假根证书，追加一次后 mount --bind
ORIG="$BASE/sysca.orig.crt"
if [ ! -s "$ORIG" ]; then
  cp /etc/ssl/certs/ca-certificates.crt "$ORIG" || exit 1
fi
CA_SRC="$RUN/fakecloud_ca.crt"
if [ -f "$CA_SRC" ] && [ /etc/ssl/certs/ca-certificates.crt -ef "$CA_SRC" ]; then
  echo "[fakecloud] CA already active"
else
  cat "$ORIG" "$BASE/root-emsign.pem" > "$CA_SRC.new"
  mv -f "$CA_SRC.new" "$CA_SRC"
  chmod 644 "$CA_SRC"
  if mount --bind "$CA_SRC" /etc/ssl/certs/ca-certificates.crt; then
    echo "[fakecloud] CA bound"
  else
    echo "[fakecloud] WARN CA mount failed"
  fi
fi

# Web 控制台（可选，供启动器 App「假云端」页面使用）：127.0.0.1:18888
UI_PORT=18888
UI_BIN="$(dirname "$BIN")/fakecloud_ui"
UI_SOCK=$RUN/fakecloud_ui.sock
UI_PID=$RUN/fakecloud_ui.pid
chmod 755 "$BASE/fakecloud_ui" 2>/dev/null || true
# 先停掉旧的控制台进程（pid 文件 + pidof 兜底），保证换新二进制后能重启生效
if [ -f "$UI_PID" ]; then
  P=$(cat "$UI_PID" 2>/dev/null)
  case "$P" in ''|*[!0-9]*) P= ;; esac
  if [ -n "$P" ] && kill -0 "$P" 2>/dev/null; then
    kill "$P" 2>/dev/null
    sleep 0.2
    kill -9 "$P" 2>/dev/null
  fi
fi
for P in $(pidof fakecloud_ui 2>/dev/null); do
  kill -9 "$P" 2>/dev/null
done
rm -f "$UI_SOCK" "$UI_PID"
if [ -x "$UI_BIN" ]; then
  setsid "$UI_BIN" -listen 127.0.0.1:$UI_PORT -unix "$UI_SOCK" -base "$BASE" -run "$RUN" -start-script "$BASE/fakecloud_start.sh" >> "$RUN/fakecloud_ui.log" 2>&1 < /dev/null &
  echo $! > "$UI_PID"
  i=0
  while [ $i -lt 20 ]; do
    [ -S "$UI_SOCK" ] && break
    i=$((i + 1))
    sleep 0.1
  done
  echo "[fakecloud] ui started 127.0.0.1:$UI_PORT"
  # Chromium 沙箱网络命名空间（chromium）与宿主隔离，页面访问不到宿主 127.0.0.1；
  # 在命名空间内起一个 socat 监听 127.0.0.1:18888，经 unix socket 转发到宿主上的 fakecloud_ui。
  if [ -S "$UI_SOCK" ] && command -v socat >/dev/null 2>&1 && ip netns list 2>/dev/null | grep -q '^chromium '; then
    if ip netns exec chromium $SS -lnt 2>/dev/null | grep -q "127.0.0.1:$UI_PORT "; then
      echo "[fakecloud] ui relay already listening in chromium netns"
    else
      setsid ip netns exec chromium socat TCP-LISTEN:$UI_PORT,bind=127.0.0.1,reuseaddr,fork UNIX-CONNECT:"$UI_SOCK" >> "$RUN/fakecloud_ui_relay.log" 2>&1 < /dev/null &
      echo $! > "$RUN/fakecloud_ui_relay.pid"
      echo "[fakecloud] ui relay started in chromium netns"
    fi
  fi
fi

# 启动器磁贴：首次/文件变化/被清空时自动注册 tesla.fakecloud，QtCar 已在运行则顺便重启刷新图标
REG="$BASE/register_app.sh"
WEB_SRC="$BASE/webapp/tesla.fakecloud"
WEB_DST=/usr/tesla/UI/assets/web-apps/tesla.fakecloud
WEB_MARK="$RUN/webapp_reg.sum"
chmod 755 "$REG" 2>/dev/null || true
if [ -x "$REG" ] && [ -d "$WEB_SRC" ] && [ -d /usr/tesla/UI/assets/web-apps ]; then
  NEW_SUM=$(find "$WEB_SRC" -type f -exec md5sum {} \; 2>/dev/null | sort | md5sum | cut -d' ' -f1)
  OLD_SUM=$(cat "$WEB_MARK" 2>/dev/null)
  if [ -f "$WEB_DST/webapp.json" ] && [ -n "$NEW_SUM" ] && [ "$NEW_SUM" = "$OLD_SUM" ]; then
    echo "[fakecloud] webapp already registered"
  else
    if pidof QtCar >/dev/null 2>&1; then
      sh "$REG" --restart
    else
      sh "$REG"
    fi
    if [ -f "$WEB_DST/webapp.json" ] && [ -n "$NEW_SUM" ]; then
      echo "$NEW_SUM" > "$WEB_MARK"
    fi
  fi
else
  echo "[fakecloud] WARN webapp register skipped (register_app.sh or webapp dir missing)"
fi

echo "[fakecloud] done $(date)"
