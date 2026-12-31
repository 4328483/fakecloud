# fakecloud 在线更新仓库

Tesla 车机本地假云端 `fakecloud` + 控制台 `fakecloud_ui`（支持 GitHub 在线更新）。

## 结构

- `src/fakecloud_ui.c`：`fakecloud_ui` C 源码（控制台，musl 静态编译后约 110KB，版本号在文件顶部 `#define VERSION "0.1.9"`）
- `src/hash.h`、`src/hash_consts.h`：内置 MD5 / SHA256 实现（更新校验与 payload 摘要用）
- `src/index.html`：控制台页面（构建时内嵌进二进制）
- `src/main.go`、`src/go.mod`：旧版 Go 实现（0.1.8，仅保留参考，不再参与构建）
- `files/`：启动脚本 `fakecloud_start.sh`、磁贴注册 `register_app.sh`、`payload.json`、`root-emsign.pem`、WebApp 配置
- `.github/workflows/release.yml`：push 到 main 时自动用 musl 静态编译 `fakecloud_ui`、组装 `fakecloud-<版本>.tar.gz`、发布 Release（tag `v<版本>`）并回写 `latest.json`
- `latest.json`：车机端更新清单（版本、下载地址、sha256、大小、更新说明）

## 车机端在线更新

- 更新清单：`https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json`（备用镜像 jsDelivr）
- C 版下载依赖车机自带的 `curl`，没有则回退 `wget`；解压依赖 `tar`
- 控制台页面“检查更新”→“立即更新”：下载 Release 包、校验 sha256、解压替换 `/var/wany/fakecloud`（保留 `payload.json` 配置），再执行 `fakecloud_start.sh` 重启
- 接口：`GET /api/update/check`、`POST /api/update/apply`

## 发新版本

1. 修改 `src/fakecloud_ui.c` 顶部的 `#define VERSION "x.y.z"`；
2. push 到 `main`，Actions 自动构建发布并更新 `latest.json`；
3. 车机控制台点“检查更新”即可看到新版本。

主服务 `fakecloud` 为预编译二进制（不在仓库源码内），构建时按固定 sha256 校验拉取。
