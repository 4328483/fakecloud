<p align="center">
  <img src="docs/banner.svg" alt="fakecloud" width="100%">
</p>

<p align="center">
  <b>Tesla 车机本地假云端 · 主服务 + 控制台单二进制 · 支持 GitHub 在线更新</b>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/version-0.1.16-38bdf8?style=flat-square" alt="version">
  <img src="https://img.shields.io/badge/control-127.0.0.1%3A18888-22c55e?style=flat-square" alt="console">
  <img src="https://img.shields.io/badge/server-127.0.0.1%3A443-2563eb?style=flat-square" alt="server">
  <img src="https://img.shields.io/badge/platform-Tesla%20MCU%20(AMD)%20x86__64-f59e0b?style=flat-square" alt="platform">
</p>

Tesla 车机本地假云端：主服务（443 HTTPS）与本地 Web 控制台（`127.0.0.1:18888`）合并为单个可执行文件 `fakecloud`，支持 GitHub 在线更新。当前版本：`0.1.16`（版本号见根目录 `VERSION`）。

## 界面预览

<p align="center">
  <img src="docs/console.svg" alt="Fakecloud 控制台界面" width="100%">
</p>

## 架构与在线更新

<p align="center">
  <img src="docs/architecture.svg" alt="fakecloud 架构与在线更新" width="100%">
</p>

## 结构

- `src/fakecloud.c`：单二进制 C 源码（主服务 + 控制台 `ui` 模式）
- `src/index.html`、`src/index_html.h`、`src/embedded.h`：控制台页面与内嵌证书等资源
- `src/hash.h`、`src/hash_consts.h`：内置 MD5 / SHA256 实现
- `src/Makefile`：源码编译入口（`make` 生成 `fakecloud`）
- `files/fakecloud_start.sh`：车机启动脚本（同时启动主服务与控制台，按需注册启动器图标）
- `files/install.sh`、`files/uninstall.sh`：车机安装与卸载脚本（中文输出）
- `files/payload.json`、`files/root-emsign.pem`、`files/webapp/tesla.fakecloud/`：默认配置、根证书、WebApp 文件
- `.github/workflows/release.yml`：push 到 main 后同步源码/脚本、校验预编译统一二进制、组装 `fakecloud-<版本>.tar.gz`、发布 Release（tag `v<版本>`）并回写 `latest.json`
- `latest.json`：车机端更新清单（版本、下载地址、sha256、大小、更新说明）

> `src/fakecloud_ui.c`、`src/main.go` 为旧架构遗留文件，不再参与构建。

## 车机端在线更新

- 更新清单：`https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json`
- 优先使用实时 GitHub 镜像：`gh-proxy.com` → `shturl.cc/s` → `ghproxy.net` → `fastly.jsdelivr.net` → `gcore.jsdelivr.net`
- 下载依赖车机自带 `curl`（无则回退 `wget`），解压依赖 `tar`
- 控制台页面“检查更新”→“立即更新”：下载 Release 包、校验 sha256、解压替换 `/var/wany/fakecloud`（保留 `payload.json` 配置），再执行 `fakecloud_start.sh` 重启
- 接口：`GET /api/update/check`、`POST /api/update/apply`

## 安装 / 卸载

```sh
sh fakecloud/install.sh
sh fakecloud/install.sh --no-start
sh fakecloud/uninstall.sh
```

## 发新版本

1. 更新 `VERSION` 与对应版本的预编译 `fakecloud` 二进制（同步更新工作流中的 URL 与 sha256）；
2. push 到 `main`，Actions 自动同步源码、组装发布并更新 `latest.json`；
3. 车机控制台点“检查更新”即可看到新版本。

## 作者

<p align="left">
  <a href="https://github.com/4328483">
    <img src="https://avatars.githubusercontent.com/u/44668957?v=4" width="88" alt="4328483">
  </a>
</p>

**4328483** · [GitHub](https://github.com/4328483)

专注特斯拉车机本地化工具开发，主要作品：

- **fakecloud**：特斯拉车机本地假云端 + 本地 Web 控制台，支持在线更新
- **patch-manager**：特斯拉 MCU（AMD）原生车机补丁管理器

欢迎 Star、提交 Issue 或 PR 交流反馈。
