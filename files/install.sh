#!/bin/sh
# Installs or updates fakecloud from an unpacked release package. Runs on the car, as root:
#
#   sh fakecloud-0.1.15/install.sh
#   sh fakecloud-0.1.15/install.sh --no-start
#
# Keeps existing settings under /var/wany/fakecloud (payload.json and sysca.orig.crt).
# After installing, starts the app and registers the menu icon by default; --no-start skips both.
set -eu

AUTO_START=1
for arg in "$@"; do
    case "$arg" in
        --no-start) AUTO_START=0 ;;
        *) echo "错误：未知参数：$arg" >&2; exit 1 ;;
    esac
done

SRC="$(cd "$(dirname "$0")" && pwd)"
DEST="${DEST:-/var/wany/fakecloud}"
STAGE="$DEST/incoming"

die() { echo "错误：$*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "请在车机上以 root 身份运行。"
[ "$(uname -m)" = x86_64 ] || die "这不是特斯拉 MCU（AMD）x86_64 系统（当前：$(uname -m)）。"
[ "$DEST" != /var/wany/fakecloud ] || [ -d /usr/tesla/UI ] || die "请在车机上运行，不要在电脑上运行。"

cd "$SRC"
[ -f sha256.txt ] || die "缺少 sha256.txt，安装包不完整。"
sha256sum -c sha256.txt >/dev/null || die "安装包校验失败，请重新下载并拷贝。"

umask 022
mkdir -p "$DEST"
rm -rf "$STAGE"
mkdir "$STAGE"
trap 'rm -rf "$STAGE"' EXIT
cp -R fakecloud fakecloud_ui fakecloud_start.sh uninstall.sh payload.json root-emsign.pem sha256.txt webapp "$STAGE/"
cd "$STAGE"
sha256sum -c sha256.txt >/dev/null || die "复制到 $DEST 失败，磁盘是否已满？"

mkdir -p "$DEST/webapp/tesla.fakecloud"
chmod 755 fakecloud fakecloud_ui fakecloud_start.sh uninstall.sh webapp/tesla.fakecloud/config
chmod 644 payload.json root-emsign.pem sha256.txt webapp/tesla.fakecloud/icon.png webapp/tesla.fakecloud/webapp.json webapp/tesla.fakecloud/webappLocData_en.json webapp/tesla.fakecloud/webappLocData_zh-CN.json

mv -f fakecloud fakecloud_ui fakecloud_start.sh uninstall.sh root-emsign.pem sha256.txt "$DEST/"
rm -f "$DEST/fakecloud_srv"
# Keep the existing user payload; only install the package copy on a fresh install.
if [ ! -f "$DEST/payload.json" ]; then
    mv -f payload.json "$DEST/payload.json"
fi
for f in webapp/tesla.fakecloud/*; do
    mv -f "$f" "$DEST/webapp/tesla.fakecloud/"
done

echo "已安装到 $DEST。"

if [ "$DEST" = /var/wany/fakecloud ] && [ "$AUTO_START" = 1 ]; then
    echo "正在启动应用并注册菜单图标（首次安装或图标变化时屏幕会黑屏约 10 秒，仅限 P 挡）…"
    sh "$DEST/fakecloud_start.sh"
else
    echo "启动应用并注册菜单图标（首次安装或图标变化时屏幕会黑屏约 10 秒，仅限 P 挡）："
    echo "  sh $DEST/fakecloud_start.sh"
fi
