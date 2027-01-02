<p align="center">
  <img src="docs/banner.svg" alt="fakecloud" width="100%">
</p>

<p align="center">
  <b>Tesla 车机本地假云端 · Go 主服务 + C 控制台 · 原生 HTTP/2 · 支持 GitHub 在线更新</b>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/version-0.1.21-38bdf8?style=flat-square" alt="version">
  <img src="https://img.shields.io/badge/control-127.0.0.1%3A18888-22c55e?style=flat-square" alt="console">
  <img src="https://img.shields.io/badge/server-127.0.0.1%3A443-2563eb?style=flat-square" alt="server">
  <img src="https://img.shields.io/badge/platform-Tesla%20MCU%20(AMD)%20x86__64-f59e0b?style=flat-square" alt="platform">
  <img src="https://img.shields.io/badge/server-Go-00ADD8?style=flat-square&logo=go&logoColor=white" alt="Go">
  <img src="https://img.shields.io/badge/console-C-A8B9CC?style=flat-square&logo=c&logoColor=black" alt="C">
</p>

Tesla 车机本地假云端：主服务 `fakecloud`（Go 原版，`127.0.0.1:443` HTTPS，原生 HTTP/2）与控制台 `fakecloud_ui`（C 版，`127.0.0.1:18888`）配合运行。当前版本：`0.1.21`（版本号见根目录 `VERSION`）。

## 界面预览

<p align="center">
  <img src="docs/console.svg" alt="Fakecloud 控制台界面" width="100%">
</p>

## 架构与在线更新

<p align="center">
  <img src="docs/architecture.svg" alt="fakecloud 架构与在线更新" width="100%">
</p>

## 特性

- **Go 主服务 `fakecloud`**：监听 `127.0.0.1:443`，原生 HTTP/2 ALPN，车机 `api-prd.vn.cloud.tesla.cn` 请求正常命中并输出 `[HIT]` 日志
- **C 控制台 `fakecloud_ui`**：`127.0.0.1:18888`，实时状态/日志查看、启动/重启/停止、payload 热加载、检查更新/立即更新
- **双域名 hosts 映射**：同时处理 `api-prd.vn.cloud.tesla.cn` 与 `api-ap-prd.vn.cloud.tesla.cn`，并注入 dnsmasq 的 mount namespace
- **启动器图标**：自动复制 webapp 到 `/usr/tesla/UI/assets/web-apps/tesla.fakecloud/`，图标无变化时不重启 QtCar
- **在线更新**：优先使用实时 GitHub 镜像 `gh-proxy.com` → `shturl.cc/s` → `ghproxy.net` → `fastly.jsdelivr.net` → `gcore.jsdelivr.net`，下载后校验 sha256 并保留 `payload.json`
- **版本固定同步**：`VERSION`、控制台 `PAGE_VERSION`、更新清单版本保持一致，避免页面无限刷新

## 结构

- `src/fakecloud.c`：C 控制台源码，编译产物 `fakecloud_ui`
- `src/index.html`、`src/index_html.h`、`src/embedded.h`：控制台页面与内嵌资源
- `src/hash.h`、`src/hash_consts.h`：内置 MD5 / SHA256
- `src/go_srv_src/`：Go 主服务源码（`main.go`、`go.mod`、内嵌证书与默认 payload），编译产物 `fakecloud`
- `src/Makefile`：编译 C 控制台和 Go 主服务
- `files/fakecloud_start.sh`：车机启动脚本（启动 Go 主服务 + C 控制台、绑定 hosts/CA、注入 dnsmasq、注册图标）
- `files/install.sh`、`files/uninstall.sh`：车机安装与卸载脚本
- `files/payload.json`、`files/root-emsign.pem`、`files/webapp/tesla.fakecloud/`：默认配置、根证书、WebApp 文件
- `.github/workflows/release.yml`：push 到 main 后同步源码/脚本/文档、校验预编译混合包、发布 Release（tag `v0.1.21`）并回写 `latest.json`
- `latest.json`：车机端更新清单（版本、下载地址、sha256、大小、更新说明）

> `src/fakecloud_ui.c`、`src/main.go` 为旧版遗留文件，已从仓库移除；当前主服务源码在 `src/go_srv_src/`，控制台源码在 `src/fakecloud.c`。

## 车机端在线更新

- 更新清单：`https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json`
- 优先使用实时 GitHub 镜像：`gh-proxy.com` → `shturl.cc/s` → `ghproxy.net` → `fastly.jsdelivr.net` → `gcore.jsdelivr.net`
- 控制台页面“检查更新”→“立即更新”：下载 Release 包、校验 sha256、解压替换 `/var/wany/fakecloud`（保留 `payload.json` 配置），再执行 `fakecloud_start.sh` 重启

## 安装 / 卸载

```sh
sh fakecloud/install.sh
sh fakecloud/install.sh --no-start
sh fakecloud/uninstall.sh
```

## 编译

```sh
cd src
make
```

生成 `fakecloud_ui` 与 `go_srv_src/fakecloud`。车机上由 `fakecloud_start.sh` 分别拉起到 `127.0.0.1:443`（Go 主服务）与 `127.0.0.1:18888`（C 控制台）。

## 作者

<p align="left">
  <a href="https://github.com/4328483">
    <img src="https://avatars.githubusercontent.com/u/44668957?v=4" width="88" alt="4328483">
  </a>
</p>

**悦哥（4328483）** · [GitHub](https://github.com/4328483)

专注特斯拉车机本地化工具开发，主要作品：

- **fakecloud**：特斯拉车机本地假云端 + 本地 Web 控制台，支持在线更新
- **patch-manager**：特斯拉 MCU（AMD）原生车机补丁管理器

欢迎 Star、提交 Issue 或 PR 交流反馈。
