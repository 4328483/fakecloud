#!/bin/sh
# 把 tesla.fakecloud WebApp 注册到 Tesla 启动器（/usr/tesla/UI/assets/web-apps/tesla.fakecloud）
# 用法： sh register_app.sh            仅复制/更新 WebApp 文件
#        sh register_app.sh --restart  复制后重启 QtCar 让启动器菜单刷新（约 10 秒黑屏）
# WebApp 目录在 tmpfs 上，车机重启后需要重新执行本脚本（启动器只在 QtCar 启动时读取一次）。
BASE=/var/wany/fakecloud
SRC="$BASE/webapp/tesla.fakecloud"
DST=/usr/tesla/UI/assets/web-apps/tesla.fakecloud

if [ ! -d "$SRC" ]; then
  echo "[register_app] ERROR missing $SRC"
  exit 1
fi
if [ ! -d /usr/tesla/UI/assets/web-apps ]; then
  echo "[register_app] ERROR /usr/tesla/UI/assets/web-apps not found"
  exit 1
fi

rm -rf "$DST"
mkdir -p "$DST" || exit 1
cp -a "$SRC"/. "$DST"/ || exit 1
chmod 755 "$DST" "$DST/config" 2>/dev/null || true
chmod 644 "$DST/webapp.json" "$DST"/*.png "$DST"/webappLocData_*.json 2>/dev/null || true
echo "[register_app] installed $DST"
ls -la "$DST"

if [ "$1" = "--restart" ] || [ "$1" = "restart" ]; then
  echo "[register_app] restarting QtCar ..."
  if command -v sv >/dev/null 2>&1; then
    sv restart /service/qtcar 2>/dev/null || sv restart qtcar 2>/dev/null || true
  elif [ -x /etc/init.d/qtcar ]; then
    /etc/init.d/qtcar restart
  else
    echo "[register_app] WARN no sv; 请手动重启 QtCar"
    exit 0
  fi
  i=0
  while [ $i -lt 40 ]; do
    if pidof QtCar >/dev/null 2>&1; then
      ok=1
      break
    fi
    i=$((i + 1))
    sleep 0.5
  done
  if pidof QtCar >/dev/null 2>&1; then
    echo "[register_app] QtCar restarted pid=$(pidof QtCar)"
  else
    echo "[register_app] WARN QtCar not detected yet"
  fi
fi
