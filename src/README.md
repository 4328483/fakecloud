# fakecloud (C 版，单二进制双模式)

车机本地假云端：主服务（443 HTTPS）+ 本地 Web 控制台（127.0.0.1:18888）合并为一个可执行文件。

## 模式

- 主服务（默认）：`fakecloud -listen 127.0.0.1:443 -payload /var/wany/fakecloud/payload.json`
- 控制台：`fakecloud ui -listen 127.0.0.1:18888 -unix /run/tesla/fakecloud/fakecloud_ui.sock -base /var/wany/fakecloud -run /run/tesla/fakecloud -start-script /var/wany/fakecloud/fakecloud_start.sh`
- 兼容：以 `fakecloud_ui` 名称（符号链接或改名）启动时，也会进入控制台模式。

控制台版本：0.1.15。

## 安装

在车机上解压安装包后，以 root 执行：

```sh
sh fakecloud-0.1.15/install.sh
# 只安装不立即启动/注册图标：
sh fakecloud-0.1.15/install.sh --no-start
```

## 卸载

在车机上以 root 执行：

```sh
sh fakecloud-0.1.15/uninstall.sh
# 已安装到车机时也可以执行：
sh /var/wany/fakecloud/uninstall.sh
```

卸载会停止主服务和控制台、还原 `/etc/hosts` 与系统 CA、删除启动器图标，并移除 `/var/wany/fakecloud` 和 `/run/tesla/fakecloud`。

## 编译

```sh
make
```

产物为一个二进制 `fakecloud`。启动脚本 `fakecloud_start.sh` 会用同一个文件分别启动主服务和控制台，不需要单独的 `fakecloud_ui` 文件。
