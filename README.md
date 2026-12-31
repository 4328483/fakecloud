# fakecloud 在线更新仓库

Tesla 车机本地假云端 `fakecloud` + 控制台 `fakecloud_ui`（支持 GitHub 在线更新）。

## 结构

- `src/`：`fakecloud_ui` Go 源码（控制台，版本号在 `src/main.go` 的 `const version`）
- `files/`：启动脚本 `fakecloud_start.sh`、磁贴注册 `register_app.sh`、`payload.json`、`root-emsign.pem`、WebApp 配置
- `.github/workflows/release.yml`：push 到 main 时自动编译 `fakecloud_ui`、组装 `fakecloud-<版本>.tar.gz`、发布 Release（tag `v<版本>`）并回写 `latest.json`
- `latest.json`：车机端更新清单（版本、下载地址、sha256、大小、更新说明）

## 车机端在线更新

- 更新清单：`https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json`（备用镜像 jsDelivr）
- 控制台页面“检查更新”→“立即更新”：下载 Release 包、校验 sha256、解压替换 `/var/wany/fakecloud`（保留 `payload.json` 配置），再执行 `fakecloud_start.sh` 重启
- 接口：`GET /api/update/check`、`POST /api/update/apply`

## 发新版本

1. 本地修改 `src/main.go`（改 `const version`）或 `src/index.html` / `files/`；
2. push 到 `main`，Actions 自动构建发布并更新 `latest.json`；
3. 车机控制台点“检查更新”即可看到新版本。

主服务 `fakecloud` 为预编译二进制（不在仓库源码内），构建时按固定 sha256 校验拉取。
