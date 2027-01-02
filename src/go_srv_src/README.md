# fakecloud 主服务源码（按原二进制行为重写）

Go 标准库单文件实现，内嵌 `payload.json`、`fullchain.pem`、`leaf.key`。

## 构建

```sh
CGO_ENABLED=0 go build -trimpath -ldflags='-s -w' -o fakecloud .
```

## 启动参数

| 参数 | 默认值 | 说明 |
|---|---|---|
| `-listen` | `127.0.0.1:443` | 监听地址 |
| `-payload` | `/home/tesla/fakecloud/payload.json` | 外部 payload 文件；不存在/非法时回退内嵌 payload |

## 恢复的行为

| 场景 | 状态码 | 响应体 | 响应头 | 日志 |
|---|---|---|---|---|
| 路径匹配 `(?i)/feature_configuration/?$` | 200 | payload 原始字节 | `Content-Type: application/json`、`Cache-Control: no-store`、`X-Checksum: <md5>`、`Content-Length` | `[HIT] <ip> <method> https://<host><path> req=<n>B -> 200 <n>B X-Checksum=<md5>` |
| PAE/APE 域名且未命中 feature 路径 | 503 | `{"error":"ape_cloud_blocked"}` | 同上基础头 + `X-FSD-MITM: ape-blocked` | `[APE_BLOCKED] <ip> <method> https://<host><path>` |
| 路径匹配 `(?i)/(weather\|stations\|supercharger[^/]*\|telemetry\|maps?)(/\|$)` | 200 | `{}` | 基础头 + `X-FSD-Stub: 1` | `[STUB] <ip> <method> https://<host><path> -> 200 {}` |
| 其它路径 | 503 | `{}` | 基础头 + `X-FSD-Stub: 503` | `[STUB503] <ip> <method> https://<host><path>` |
| TLS SNI 以 `api-ap-` 开头（忽略大小写/首尾空白/末尾点） | 握手失败 | — | — | `[BLOCK-APE] <remote> sni=<sni> closed (real-cloud passthrough disabled)` |

其它细节：

- 请求体最多读取并丢弃 1 MiB，用于 `[HIT]` 的 `req=%dB`。
- `HEAD` 请求返回同样的头但不写响应体。
- 外部 `payload.json` 每次请求按 `mtime` 懒热加载；非法 JSON 保留旧数据并输出 `[payload] WARN reload failed, keeping previous: ...`；文件被删除时继续用旧数据。
- `http.Server` 的 `ErrorLog` 丢弃输出（与原二进制一致，不打印 TLS 握手错误行）。
- 嵌入证书域名：`api-prd.vn.cloud.tesla.cn`。
