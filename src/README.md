# fakecloud 0.1.21 源码（Go 主服务 + C 控制台）

车机本地假云端拆分为两个进程：

- `fakecloud`：Go 原版主服务，监听 `127.0.0.1:443`，原生支持 HTTPS / HTTP/2，负责返回 `payload.json`、处理 `[HIT]`、`[STUB]`、`[STUB503]`、`[APE_BLOCKED]`、`[BLOCK-APE]` 日志。
- `fakecloud_ui`：C 控制台界面，监听 `127.0.0.1:18888`，负责状态、日志、启停、payload 热加载和 GitHub 在线更新。

## 目录

- `fakecloud.c` / `index.html` / `index_html.h` / `embedded.h`：C 控制台
- `go_srv_src/`：Go 主服务源码（`main.go`、`go.mod`、内嵌证书和默认 payload）
- `Makefile`：编译 C 控制台和 Go 主服务
- `fakecloud_start.sh`：车机启动脚本，按顺序启动 Go 主服务、C 控制台并绑定 hosts/CA、注入 dnsmasq
- `install.sh` / `uninstall.sh`：车机安装与卸载脚本
- `payload.json` / `root-emsign.pem`：默认配置与根证书

## 编译

```sh
make            # 生成 fakecloud_ui 与 go_srv_src/fakecloud
```

也可以单独编译：

```sh
gcc -Os -s -Wno-deprecated-declarations -o fakecloud_ui fakecloud.c -lssl -lcrypto -lpthread
cd go_srv_src && CGO_ENABLED=0 go build -trimpath -ldflags='-s -w' -o fakecloud .
```

## 运行

安装后由 `/var/wany/fakecloud/fakecloud_start.sh` 拉起：

```sh
/var/wany/fakecloud/fakecloud -listen 127.0.0.1:443 -payload /var/wany/fakecloud/payload.json
/var/wany/fakecloud/fakecloud_ui ui -listen 127.0.0.1:18888 \
  -unix /run/tesla/fakecloud/fakecloud_ui.sock -base /var/wany/fakecloud \
  -run /run/tesla/fakecloud -start-script /var/wany/fakecloud/fakecloud_start.sh
```

版本号：`0.1.21`（C 控制台 `PAGE_VERSION` 与 VERSION 保持一致）。
