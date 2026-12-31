// fakecloud_ui (C 版): 车机本地假云端控制台（HTTP 127.0.0.1:18888）
// 编译：musl-gcc -static -Os -s -o fakecloud_ui fakecloud_ui.c
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <ctype.h>
#include <signal.h>
#include <time.h>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "hash.h"
#include "index_html.h"

#define VERSION "0.1.9"

static const char *cfg_listen = "127.0.0.1:18888";
static const char *cfg_base = "/var/wany/fakecloud";
static const char *cfg_run = "/run/tesla/fakecloud";
static const char *cfg_start = "/var/wany/fakecloud/fakecloud_start.sh";
static const char *cfg_unix = "";
static int cfg_uiport = 18888;
static const char *cfg_update_url = "https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json";
static const char *cfg_update_mirror = "https://cdn.jsdelivr.net/gh/4328483/fakecloud@main/latest.json";

/* ---------------- string builder ---------------- */
typedef struct { char *p; size_t len, cap; } sb_t;
static void sb_init(sb_t *b) { b->p = malloc(256); b->len = 0; b->cap = 256; if (b->p) b->p[0] = 0; }
static void sb_free(sb_t *b) { free(b->p); b->p = NULL; b->len = b->cap = 0; }
static void sb_reserve(sb_t *b, size_t extra) {
    if (b->len + extra + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->len + extra + 1) nc *= 2;
        char *np = realloc(b->p, nc);
        if (!np) return;
        b->p = np; b->cap = nc;
    }
}
static void sb_add(sb_t *b, const char *s, size_t n) {
    sb_reserve(b, n); if (!b->p) return;
    memcpy(b->p + b->len, s, n); b->len += n; b->p[b->len] = 0;
}
static void sb_adds(sb_t *b, const char *s) { sb_add(b, s, strlen(s)); }
static void sb_addc(sb_t *b, char c) { sb_add(b, &c, 1); }
static void sb_addf(sb_t *b, const char *fmt, ...) {
    char tmp[2048]; va_list ap; va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap); va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) { sb_add(b, tmp, (size_t)n); return; }
    char *buf = malloc((size_t)n + 1);
    if (!buf) return;
    va_start(ap, fmt); vsnprintf(buf, (size_t)n + 1, fmt, ap); va_end(ap);
    sb_add(b, buf, (size_t)n); free(buf);
}
static void sb_json_str(sb_t *b, const char *s) {
    sb_addc(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++) {
        unsigned char c = *p;
        if (c == '"' || c == '\\') { sb_addc(b, '\\'); sb_addc(b, (char)c); }
        else if (c == '\n') sb_adds(b, "\\n");
        else if (c == '\r') sb_adds(b, "\\r");
        else if (c == '\t') sb_adds(b, "\\t");
        else if (c < 0x20) sb_addf(b, "\\u%04x", c);
        else sb_addc(b, (char)c);
    }
    sb_addc(b, '"');
}
static void sb_json_kv_str(sb_t *b, const char *k, const char *v) {
    sb_addc(b, '"'); sb_adds(b, k); sb_adds(b, "\":"); sb_json_str(b, v ? v : "");
}

/* ---------------- file helpers ---------------- */
static char *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = 0;
    if (out_len) *out_len = n;
    return buf;
}
static int write_file(const char *path, const void *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    const char *p = data; size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0) { if (errno == EINTR) continue; close(fd); return -1; }
        off += (size_t)w;
    }
    close(fd);
    chmod(path, mode);
    return 0;
}
static int path_exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
static int is_dir(const char *p) { struct stat st; return stat(p, &st) == 0 && S_ISDIR(st.st_mode); }
static int same_file(const char *a, const char *b) {
    struct stat sa, sb;
    if (stat(a, &sa) != 0 || stat(b, &sb) != 0) return 0;
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}
static void mkdir_p(const char *path) {
    char tmp[1024]; snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    }
    mkdir(tmp, 0755);
}
static void rmtree(const char *path) {
    if (!path_exists(path)) return;
    pid_t pid = fork();
    if (pid == 0) { execlp("rm", "rm", "-rf", path, (char *)NULL); _exit(127); }
    if (pid > 0) { int st; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {} }
}
static int copy_file_atomic(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    char dir[1024]; snprintf(dir, sizeof(dir), "%s", dst);
    char *slash = strrchr(dir, '/');
    if (slash) { *slash = 0; if (dir[0]) mkdir_p(dir); }
    char tmp[1200]; snprintf(tmp, sizeof(tmp), "%s.upd", dst);
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out < 0) { close(in); return -1; }
    char buf[65536]; ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w < 0) { if (errno == EINTR) continue; close(in); close(out); unlink(tmp); return -1; }
            off += w;
        }
    }
    fsync(out); close(out); close(in);
    chmod(tmp, mode);
    if (rename(tmp, dst) != 0) { unlink(tmp); return -1; }
    return 0;
}

static void fmt_time_local(time_t t, char *out, size_t n) {
    struct tm tm; localtime_r(&t, &tm);
    strftime(out, n, "%Y-%m-%d %H:%M:%S", &tm);
}
/* 把 "YYYY/MM/DD HH:MM:SS"(本地时区) 转成北京时间，输出格式 fmt_out (strftime) */
static int local_to_bj(const char *ts, const char *fmt_out, char *out, size_t n) {
    struct tm tm; memset(&tm, 0, sizeof(tm));
    int y, mo, d, h, mi, s;
    if (sscanf(ts, "%d/%d/%d %d:%d:%d", &y, &mo, &d, &h, &mi, &s) != 6) return 0;
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
    tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = s; tm.tm_isdst = -1;
    time_t t = mktime(&tm);
    if (t == (time_t)-1) return 0;
    t += 8 * 3600;
    struct tm bt; gmtime_r(&t, &bt);
    strftime(out, n, fmt_out, &bt);
    return 1;
}

/* ---------------- process helpers ---------------- */
static int pid_alive_fakecloud(int pid) {
    if (pid <= 0) return 0;
    if (kill(pid, 0) != 0) return 0;
    char path[64]; snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    size_t len = 0; char *b = read_file(path, &len);
    if (!b) return 0;
    for (size_t i = 0; i < len; i++) if (b[i] == 0) b[i] = ' ';
    int ok = strstr(b, "fakecloud") != NULL;
    free(b);
    return ok;
}
static int read_pid_file(const char *name) {
    char path[512]; snprintf(path, sizeof(path), "%s/%s", cfg_run, name);
    size_t len = 0; char *b = read_file(path, &len);
    if (!b) return 0;
    char *p = b; while (*p && isspace((unsigned char)*p)) p++;
    int ok = 0, pid = 0;
    for (; *p; p++) {
        if (!isdigit((unsigned char)*p)) { ok = 0; break; }
        ok = 1; pid = pid * 10 + (*p - '0');
        if (pid > 2000000000) break;
    }
    free(b);
    return ok ? pid : 0;
}
static int port_listening_443(void) {
    size_t len = 0; char *b = read_file("/proc/net/tcp", &len);
    if (!b) return 0;
    int found = 0;
    char *save = NULL;
    for (char *line = strtok_r(b, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (strstr(line, "0100007F:01BB") || strstr(line, "0100007F:01bb")) {
            /* 第 4 列 state */
            char *p = line; int col = 0;
            while (*p) {
                while (*p == ' ') p++;
                if (!*p) break;
                col++;
                char *e = p; while (*e && *e != ' ' && *e != '\n') e++;
                if (col == 2 && e - p == 13 && strncmp(p, "0100007F:01BB", 13) == 0) {
                    /* 下一列 state */
                    char *q = e; while (*q == ' ') q++;
                    if (q[0] == '0' && (q[1] == 'A' || q[1] == 'a')) found = 1;
                }
                p = e;
            }
        }
    }
    free(b);
    return found;
}
/* fork+exec 捕获输出（stdout+stderr），超时毫秒 */
static int run_capture(char *const argv[], int timeout_ms, sb_t *out) {
    int pfd[2]; if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        dup2(pfd[1], 1); dup2(pfd[1], 2);
        close(pfd[0]); close(pfd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pfd[1]);
    fcntl(pfd[0], F_SETFL, O_NONBLOCK);
    long long start = (long long)time(NULL) * 1000;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    long long start_ms = (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    int status = 0, done = 0, timedout = 0;
    char buf[4096];
    for (;;) {
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        long long now_ms = (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
        long long rem = timeout_ms - (now_ms - start_ms);
        if (rem <= 0) { timedout = 1; break; }
        struct pollfd pf = { pfd[0], POLLIN, 0 };
        int pr = poll(&pf, 1, (int)(rem > 200 ? 200 : rem));
        if (pr > 0) {
            ssize_t n;
            while ((n = read(pfd[0], buf, sizeof(buf))) > 0) sb_add(out, buf, (size_t)n);
        }
        if (!done) {
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid) done = 1;
        }
        if (done) {
            /* drain */
            ssize_t n;
            for (;;) { n = read(pfd[0], buf, sizeof(buf)); if (n <= 0) break; sb_add(out, buf, (size_t)n); }
            break;
        }
    }
    close(pfd[0]);
    if (timedout) {
        kill(-pid, SIGKILL); kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
        sb_adds(out, "\n(timeout)");
        return -2;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}
/* 启动一个完全脱离的 /bin/sh start-script */
static void spawn_start_script(void) {
    pid_t pid = fork();
    if (pid != 0) return;
    setsid();
    usleep(1200 * 1000);
    char logpath[512]; snprintf(logpath, sizeof(logpath), "%s/fakecloud_update.log", cfg_run);
    int fd = open(logpath, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); } else { int dn = open("/dev/null", O_WRONLY); if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); close(dn); } }
    char msg[512]; int mlen = snprintf(msg, sizeof(msg), "[update] %s restarting via %s\n", time(NULL) > 0 ? "" : "", cfg_start);
    (void)mlen;
    execl("/bin/sh", "sh", cfg_start, (char *)NULL);
    _exit(127);
}

/* ---------------- JSON 校验 ---------------- */
typedef struct { const char *s; size_t i, n; int depth; } jp_t;
static void jp_ws(jp_t *p) { while (p->i < p->n && (p->s[p->i] == ' ' || p->s[p->i] == '\t' || p->s[p->i] == '\n' || p->s[p->i] == '\r')) p->i++; }
static int jp_value(jp_t *p);
static int jp_string(jp_t *p) {
    if (p->i >= p->n || p->s[p->i] != '"') return 0;
    p->i++;
    while (p->i < p->n) {
        unsigned char c = (unsigned char)p->s[p->i++];
        if (c == '"') return 1;
        if (c < 0x20) return 0;
        if (c == '\\') {
            if (p->i >= p->n) return 0;
            char e = p->s[p->i++];
            if (e == 'u') {
                for (int k = 0; k < 4; k++) {
                    if (p->i >= p->n || !isxdigit((unsigned char)p->s[p->i])) return 0;
                    p->i++;
                }
            } else if (!strchr("\"\\/bfnrt", e)) return 0;
        }
    }
    return 0;
}
static int jp_number(jp_t *p) {
    if (p->i < p->n && p->s[p->i] == '-') p->i++;
    if (p->i >= p->n || !isdigit((unsigned char)p->s[p->i])) return 0;
    if (p->s[p->i] == '0') p->i++;
    else while (p->i < p->n && isdigit((unsigned char)p->s[p->i])) p->i++;
    if (p->i < p->n && p->s[p->i] == '.') {
        p->i++;
        if (p->i >= p->n || !isdigit((unsigned char)p->s[p->i])) return 0;
        while (p->i < p->n && isdigit((unsigned char)p->s[p->i])) p->i++;
    }
    if (p->i < p->n && (p->s[p->i] == 'e' || p->s[p->i] == 'E')) {
        p->i++;
        if (p->i < p->n && (p->s[p->i] == '+' || p->s[p->i] == '-')) p->i++;
        if (p->i >= p->n || !isdigit((unsigned char)p->s[p->i])) return 0;
        while (p->i < p->n && isdigit((unsigned char)p->s[p->i])) p->i++;
    }
    return 1;
}
static int jp_value(jp_t *p) {
    if (++p->depth > 64) return 0;
    jp_ws(p);
    int ok = 0;
    if (p->i >= p->n) { p->depth--; return 0; }
    char c = p->s[p->i];
    if (c == '"') ok = jp_string(p);
    else if (c == '{') {
        p->i++; jp_ws(p);
        if (p->i < p->n && p->s[p->i] == '}') { p->i++; ok = 1; }
        else for (;;) {
            jp_ws(p);
            if (!jp_string(p)) { ok = 0; break; }
            jp_ws(p);
            if (p->i >= p->n || p->s[p->i] != ':') { ok = 0; break; }
            p->i++;
            if (!jp_value(p)) { ok = 0; break; }
            jp_ws(p);
            if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
            if (p->i < p->n && p->s[p->i] == '}') { p->i++; ok = 1; }
            break;
        }
    } else if (c == '[') {
        p->i++; jp_ws(p);
        if (p->i < p->n && p->s[p->i] == ']') { p->i++; ok = 1; }
        else for (;;) {
            if (!jp_value(p)) { ok = 0; break; }
            jp_ws(p);
            if (p->i < p->n && p->s[p->i] == ',') { p->i++; continue; }
            if (p->i < p->n && p->s[p->i] == ']') { p->i++; ok = 1; }
            break;
        }
    } else if (c == 't' && p->i + 4 <= p->n && !strncmp(p->s + p->i, "true", 4)) { p->i += 4; ok = 1; }
    else if (c == 'f' && p->i + 5 <= p->n && !strncmp(p->s + p->i, "false", 5)) { p->i += 5; ok = 1; }
    else if (c == 'n' && p->i + 4 <= p->n && !strncmp(p->s + p->i, "null", 4)) { p->i += 4; ok = 1; }
    else if (c == '-' || isdigit((unsigned char)c)) ok = jp_number(p);
    p->depth--;
    return ok;
}
/* 校验 JSON 顶层为非空对象；返回顶层 key 数，-1 表示非法 */
static int json_obj_keys(const char *s, size_t n) {
    jp_t p = { s, 0, n, 0 };
    jp_ws(&p);
    if (p.i >= p.n || p.s[p.i] != '{') return -1;
    p.i++; jp_ws(&p);
    if (p.i < p.n && p.s[p.i] == '}') return -1; /* 空对象 */
    int keys = 0;
    for (;;) {
        jp_ws(&p);
        if (!jp_string(&p)) return -1;
        keys++;
        jp_ws(&p);
        if (p.i >= p.n || p.s[p.i] != ':') return -1;
        p.i++;
        if (!jp_value(&p)) return -1;
        jp_ws(&p);
        if (p.i < p.n && p.s[p.i] == ',') { p.i++; continue; }
        if (p.i < p.n && p.s[p.i] == '}') { p.i++; break; }
        return -1;
    }
    jp_ws(&p);
    return p.i == p.n ? keys : -1;
}
/* 从 JSON 对象中提取字符串字段（简单实现，支持常见转义） */
static int json_get_str(const char *json, const char *key, char *out, size_t outsz) {
    char pat[128]; snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + strlen(pat);
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != ':') { p += strlen(pat); continue; }
        q++;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q != '"') { p = q; continue; }
        q++;
        size_t o = 0;
        while (*q && *q != '"') {
            if (*q == '\\' && q[1]) {
                q++;
                char c = *q++;
                if (c == 'n') c = '\n'; else if (c == 't') c = '\t'; else if (c == 'r') c = '\r';
                else if (c == 'u') { /* skip 4 hex */ for (int k = 0; k < 4 && *q; k++) q++; c = '?'; }
                if (o + 1 < outsz) out[o++] = c;
            } else {
                if (o + 1 < outsz) out[o++] = *q;
                q++;
            }
        }
        out[o] = 0;
        return 1;
    }
    return 0;
}
static long long json_get_int(const char *json, const char *key, long long defv) {
    char pat[128]; snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return defv;
    p += strlen(pat);
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != ':') return defv;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!isdigit((unsigned char)*p)) return defv;
    return strtoll(p, NULL, 10);
}

/* ---------------- 状态 ---------------- */
static int hosts_mounted(void) {
    char p[512]; snprintf(p, sizeof(p), "%s/fakecloud_hosts", cfg_run);
    return same_file("/etc/hosts", p);
}
static int ca_mounted(void) {
    char p[512]; snprintf(p, sizeof(p), "%s/fakecloud_ca.crt", cfg_run);
    return same_file("/etc/ssl/certs/ca-certificates.crt", p);
}
static int var_exec(void) {
    size_t len = 0; char *b = read_file("/proc/mounts", &len);
    if (!b) return 1;
    int exec = 1;
    char *save = NULL;
    for (char *line = strtok_r(b, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char dev[512], mnt[512], fs[128], opts[1024];
        if (sscanf(line, "%511s %511s %127s %1023s", dev, mnt, fs, opts) == 4) {
            if (strcmp(mnt, "/var") == 0) {
                exec = 1;
                char o[1024]; snprintf(o, sizeof(o), ",%s,", opts);
                if (strstr(o, ",noexec,")) exec = 0;
            }
        }
    }
    free(b);
    return exec;
}
static void tail_lines(const char *path, int n, sb_t *out) {
    size_t len = 0; char *b = read_file(path, &len);
    if (!b) return;
    /* 去掉末尾换行 */
    while (len > 0 && (b[len-1] == '\n' || b[len-1] == '\r')) b[--len] = 0;
    int cnt = 0;
    char *start = b;
    for (char *p = b; *p; p++) if (*p == '\n') cnt++;
    int skip = cnt + 1 - n;
    if (skip > 0) {
        int seen = 0;
        for (char *p = b; *p; p++) {
            if (*p == '\n') { seen++; if (seen == skip) { start = p + 1; break; } }
        }
    }
    sb_adds(out, start);
    free(b);
}
static void build_status_json(sb_t *b) {
    int pid = read_pid_file("fakecloud_srv.pid");
    int running = pid_alive_fakecloud(pid);
    int listening = port_listening_443();
    char pj[512]; snprintf(pj, sizeof(pj), "%s/payload.json", cfg_base);
    long long pbytes = 0; char pmd5[33] = "", psha[65] = "", pmtime[32] = "";
    size_t plen = 0; char *pb = read_file(pj, &plen);
    if (pb) {
        pbytes = (long long)plen;
        md5_hex(pb, plen, pmd5);
        sha256_hex(pb, plen, psha);
        struct stat st; if (stat(pj, &st) == 0) fmt_time_local(st.st_mtime, pmtime, sizeof(pmtime));
        free(pb);
    }
    char now[32]; fmt_time_local(time(NULL), now, sizeof(now));
    sb_adds(b, "{\"ok\":true,\"version\":\"" VERSION "\",\"time\":"); sb_json_str(b, now);
    sb_addf(b, ",\"service\":{\"running\":%s,\"pid\":%d,\"listening\":%s,\"port\":443,\"payload_md5\":", running ? "true" : "false", pid, listening ? "true" : "false");
    sb_json_str(b, pmd5);
    sb_adds(b, "},\"hosts\":{\"mounted\":"); sb_adds(b, hosts_mounted() ? "true" : "false");
    int mapped = 0;
    sb_t hlines; sb_init(&hlines); sb_adds(&hlines, "[");
    int first = 1;
    size_t hlen = 0; char *hb = read_file("/etc/hosts", &hlen);
    if (hb) {
        char *save = NULL;
        for (char *line = strtok_r(hb, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char *l = line; while (*l && isspace((unsigned char)*l)) l++;
            char *e = l + strlen(l); while (e > l && isspace((unsigned char)e[-1])) *--e = 0;
            if (strstr(l, "api-prd.vn.cloud.tesla.cn")) {
                if (!first) sb_addc(&hlines, ',');
                sb_json_str(&hlines, l); first = 0;
                if (!strncmp(l, "127.0.0.1 ", 10)) mapped = 1;
            }
        }
        free(hb);
    }
    sb_adds(&hlines, "]");
    sb_adds(b, ",\"mapped\":"); sb_adds(b, mapped ? "true" : "false");
    sb_adds(b, ",\"lines\":"); sb_adds(b, hlines.p ? hlines.p : "[]"); sb_adds(b, "}");
    sb_free(&hlines);
    sb_adds(b, ",\"ca\":{\"mounted\":"); sb_adds(b, ca_mounted() ? "true" : "false");
    long long certs = 0;
    size_t clen = 0; char *cb = read_file("/etc/ssl/certs/ca-certificates.crt", &clen);
    if (cb) {
        for (size_t i = 0; i + 17 <= clen; i++) {
            if (!memcmp(cb + i, "BEGIN CERTIFICATE", 17)) certs++;
        }
        free(cb);
    }
    sb_addf(b, ",\"cert_count\":%lld},\"payload\":{\"bytes\":%lld,\"md5\":", certs, pbytes);
    sb_json_str(b, pmd5);
    sb_adds(b, ",\"sha256\":"); sb_json_str(b, psha);
    sb_adds(b, ",\"mtime\":"); sb_json_str(b, pmtime);
    sb_adds(b, "},\"var_exec\":"); sb_adds(b, var_exec() ? "true" : "false");
    char lpath[512]; snprintf(lpath, sizeof(lpath), "%s/fakecloud_srv.log", cfg_run);
    sb_adds(b, ",\"log_path\":"); sb_json_str(b, lpath);
    sb_addf(b, ",\"ui_port\":%d,\"start_script\":", cfg_uiport);
    sb_json_str(b, cfg_start);
    sb_adds(b, ",\"base_path\":"); sb_json_str(b, cfg_base);
    sb_adds(b, "}");
}

/* ---------------- hits ---------------- */
static void url_host_path(const char *url, char *host, size_t hn, char *path, size_t pn) {
    host[0] = 0; path[0] = 0;
    const char *p = strstr(url, "://");
    p = p ? p + 3 : url;
    const char *slash = strchr(p, '/');
    size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
    if (hlen >= hn) hlen = hn - 1;
    memcpy(host, p, hlen); host[hlen] = 0;
    size_t hostlen = hlen;
    if (hostlen > 4 && !strcmp(host + hostlen - 4, ":443")) { host[hostlen - 4] = 0; hostlen -= 4; }
    if (slash) snprintf(path, pn, "%s%s", host, slash);
    else snprintf(path, pn, "%s", host);
}
static void handle_hits_json(sb_t *b) {
    char logpath[512]; snprintf(logpath, sizeof(logpath), "%s/fakecloud_srv.log", cfg_run);
    struct stat st;
    long long mtime = 0, lsize = 0;
    if (stat(logpath, &st) == 0) { mtime = (long long)st.st_mtime; lsize = (long long)st.st_size; }
    int hits = 0; int have_latest = 0;
    char ltime[32] = "", ltag[32] = "", lmethod[32] = "", lurl[1024] = "", lhost[256] = "", lpath[1024] = "", lstatus[32] = "", lsize_s[32] = "", lline[2048] = "";
    size_t len = 0; char *data = read_file(logpath, &len);
    if (data) {
        char *save = NULL;
        for (char *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            size_t ll = strlen(line);
            while (ll > 0 && line[ll-1] == '\r') line[--ll] = 0;
            if (!strstr(line, " [HIT] ")) continue;
            if (ll < 24 || line[19] != ' ' || line[20] != '[') continue;
            char fullts[32]; memcpy(fullts, line, 19); fullts[19] = 0;
            const char *rb = strchr(line + 21, ']');
            if (!rb) continue;
            char tag[32]; size_t tl = (size_t)(rb - (line + 21)); if (tl >= sizeof(tag)) continue;
            memcpy(tag, line + 21, tl); tag[tl] = 0;
            if (strcmp(tag, "HIT") != 0) continue;
            /* 与 Go 版正则一致：tag 后 3 列，第 1 列忽略，第 2 列 method，第 3 列 url */
            const char *p = rb + 1;
            const char *tok[3]; size_t toklen[3]; int nt = 0;
            while (nt < 3) {
                while (*p == ' ') p++;
                if (!*p) break;
                tok[nt] = p;
                while (*p && *p != ' ') p++;
                toklen[nt] = (size_t)(p - tok[nt]);
                nt++;
            }
            if (nt < 3) continue;
            char method[64]; size_t ml = toklen[1] < sizeof(method) - 1 ? toklen[1] : sizeof(method) - 1;
            memcpy(method, tok[1], ml); method[ml] = 0;
            char url[1024]; size_t ul = toklen[2] < sizeof(url) - 1 ? toklen[2] : sizeof(url) - 1;
            memcpy(url, tok[2], ul); url[ul] = 0;
            const char *arrow = strstr(p, "->");
            lstatus[0] = 0; lsize_s[0] = 0;
            if (arrow) {
                const char *a2 = arrow + 2;
                while (*a2 == ' ') a2++;
                const char *e2 = a2; while (*e2 && *e2 != ' ') e2++;
                size_t sl = (size_t)(e2 - a2); if (sl >= sizeof(lstatus)) sl = sizeof(lstatus) - 1;
                memcpy(lstatus, a2, sl); lstatus[sl] = 0;
                const char *s2 = e2; while (*s2 == ' ') s2++;
                const char *e3 = s2; while (*e3 && *e3 != ' ') e3++;
                size_t zl = (size_t)(e3 - s2); if (zl >= sizeof(lsize_s)) zl = sizeof(lsize_s) - 1;
                memcpy(lsize_s, s2, zl); lsize_s[zl] = 0;
            }
            char bj[32] = "";
            if (!local_to_bj(fullts, "%m-%d %H:%M:%S", bj, sizeof(bj))) {
                snprintf(bj, sizeof(bj), "%.14s", fullts + 5);
            }
            hits++;
            have_latest = 1;
            snprintf(ltime, sizeof(ltime), "%s", bj);
            snprintf(ltag, sizeof(ltag), "%s", tag);
            snprintf(lmethod, sizeof(lmethod), "%s", method);
            snprintf(lurl, sizeof(lurl), "%s", url);
            url_host_path(lurl, lhost, sizeof(lhost), lpath, sizeof(lpath));
            snprintf(lline, sizeof(lline), "%s", line);
        }
        free(data);
    }
    sb_addf(b, "{\"ok\":true,\"hits\":%d,\"count\":%d,\"latest\":", hits, hits);
    if (have_latest) {
        sb_adds(b, "{\"time\":"); sb_json_str(b, ltime);
        sb_adds(b, ",\"tag\":"); sb_json_str(b, ltag);
        sb_adds(b, ",\"method\":"); sb_json_str(b, lmethod);
        sb_adds(b, ",\"url\":"); sb_json_str(b, lurl);
        sb_adds(b, ",\"host\":"); sb_json_str(b, lhost);
        sb_adds(b, ",\"path\":"); sb_json_str(b, lpath);
        sb_adds(b, ",\"status\":"); sb_json_str(b, lstatus);
        sb_adds(b, ",\"size\":"); sb_json_str(b, lsize_s);
        sb_adds(b, ",\"line\":"); sb_json_str(b, lline);
        sb_adds(b, "}");
    } else sb_adds(b, "null");
    sb_addf(b, ",\"log_mtime\":%lld,\"log_size\":%lld}", mtime, lsize);
}

/* ---------------- 更新 ---------------- */
typedef struct {
    char version[64], url[1024], sha256[128], notes[1024], published_at[64], source[512];
    long long size;
} manifest_t;

static int fetch_url(const char *url, const char *out, int max_sec) {
    char tbuf[16]; snprintf(tbuf, sizeof(tbuf), "%d", max_sec);
    char t2[24]; snprintf(t2, sizeof(t2), "%d", max_sec > 20 ? max_sec : 20);
    /* 优先 curl，其次 wget */
    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 2); close(dn); }
        execlp("curl", "curl", "-fsSL", "--retry", "2", "--connect-timeout", "10", "-m", tbuf, "-o", out, url, (char *)NULL);
        _exit(127);
    }
    int st = 0; waitpid(pid, &st, 0);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 0;
    pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 2); close(dn); }
        execlp("wget", "wget", "-q", "-T", t2, "-O", out, url, (char *)NULL);
        _exit(127);
    }
    st = 0; waitpid(pid, &st, 0);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return 0;
    return -1;
}
static void parse_ver(const char *s, int v[3]) {
    v[0] = v[1] = v[2] = 0;
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == 'v' || *s == 'V') s++;
    for (int i = 0; i < 3 && *s; i++) {
        int n = 0;
        while (*s && isdigit((unsigned char)*s)) { n = n * 10 + (*s - '0'); s++; }
        v[i] = n;
        if (*s != '.') break;
        s++;
    }
}
static int ver_less(const char *a, const char *b) {
    int va[3], vb[3]; parse_ver(a, va); parse_ver(b, vb);
    for (int i = 0; i < 3; i++) if (va[i] != vb[i]) return va[i] < vb[i];
    return 0;
}
static int fetch_manifest(manifest_t *m, char *err, size_t errsz) {
    memset(m, 0, sizeof(*m));
    const char *urls[2]; int nu = 0;
    urls[nu++] = cfg_update_url;
    if (cfg_update_mirror[0] && strcmp(cfg_update_mirror, cfg_update_url) != 0) urls[nu++] = cfg_update_mirror;
    char tmppath[512]; snprintf(tmppath, sizeof(tmppath), "%s/.upd_manifest.json", cfg_run);
    if (!is_dir(cfg_run)) mkdir_p(cfg_run);
    char lasterr[512] = "无法获取更新清单";
    for (int i = 0; i < nu; i++) {
        unlink(tmppath);
        if (fetch_url(urls[i], tmppath, 20) != 0) {
            snprintf(lasterr, sizeof(lasterr), "获取失败 %s（需要车机有 curl 或 wget，且能访问 GitHub）", urls[i]);
            continue;
        }
        size_t len = 0; char *j = read_file(tmppath, &len);
        if (!j) { snprintf(lasterr, sizeof(lasterr), "读取清单失败"); continue; }
        manifest_t t; memset(&t, 0, sizeof(t));
        int ok = json_get_str(j, "version", t.version, sizeof(t.version)) && json_get_str(j, "url", t.url, sizeof(t.url));
        if (ok) {
            json_get_str(j, "sha256", t.sha256, sizeof(t.sha256));
            json_get_str(j, "notes", t.notes, sizeof(t.notes));
            json_get_str(j, "published_at", t.published_at, sizeof(t.published_at));
            t.size = json_get_int(j, "size", 0);
            snprintf(t.source, sizeof(t.source), "%s", urls[i]);
            *m = t;
            free(j); unlink(tmppath);
            return 0;
        }
        free(j);
        snprintf(lasterr, sizeof(lasterr), "latest.json 缺少 version/url");
    }
    unlink(tmppath);
    snprintf(err, errsz, "%s", lasterr);
    return -1;
}
static void build_update_json(sb_t *b, manifest_t *m, int ok, const char *err) {
    if (ok) {
        int has = ver_less(VERSION, m->version);
        sb_adds(b, "{\"ok\":true,\"current\":\"" VERSION "\",\"latest\":"); sb_json_str(b, m->version);
        sb_addf(b, ",\"has_update\":%s,\"url\":", has ? "true" : "false"); sb_json_str(b, m->url);
        sb_adds(b, ",\"sha256\":"); sb_json_str(b, m->sha256);
        sb_addf(b, ",\"size\":%lld,\"notes\":", m->size); sb_json_str(b, m->notes);
        sb_adds(b, ",\"published_at\":"); sb_json_str(b, m->published_at);
        sb_adds(b, ",\"source\":"); sb_json_str(b, m->source);
        sb_adds(b, "}");
    } else {
        sb_adds(b, "{\"ok\":false,\"current\":\"" VERSION "\",\"has_update\":false,\"error\":");
        sb_json_str(b, err ? err : "未知错误");
        sb_adds(b, "}");
    }
}
static int sha256_file_hex(const char *path, char out[65]) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    sha256_ctx c; sha256_init(&c);
    char buf[65536]; ssize_t n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) sha256_update(&c, buf, (size_t)n);
    close(fd);
    if (n < 0) return -1;
    unsigned char d[32]; sha256_final(&c, d);
    static const char *hx = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out[2*i] = hx[d[i] >> 4]; out[2*i+1] = hx[d[i] & 15]; }
    out[64] = 0;
    return 0;
}
static int strcaseeq(const char *a, const char *b) { return strcasecmp(a, b) == 0; }

static int is_exec_rel(const char *rel) {
    return !strcmp(rel, "fakecloud") || !strcmp(rel, "fakecloud_ui") || !strcmp(rel, "fakecloud_start.sh")
        || !strcmp(rel, "register_app.sh") || !strcmp(rel, "webapp/tesla.fakecloud/config");
}
static int apply_tree(const char *srcroot, const char *relprefix, int *applied) {
    char dirpath[1024];
    if (relprefix[0]) snprintf(dirpath, sizeof(dirpath), "%s/%s", srcroot, relprefix);
    else snprintf(dirpath, sizeof(dirpath), "%s", srcroot);
    DIR *d = opendir(dirpath);
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char rel[1024];
        if (relprefix[0]) snprintf(rel, sizeof(rel), "%s/%s", relprefix, de->d_name);
        else snprintf(rel, sizeof(rel), "%s", de->d_name);
        char full[1200]; snprintf(full, sizeof(full), "%s/%s", srcroot, rel);
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) { if (apply_tree(srcroot, rel, applied) != 0) { closedir(d); return -1; } continue; }
        if (!S_ISREG(st.st_mode)) continue;
        if (!strcmp(rel, "sha256.txt")) continue;
        char dst[1200]; snprintf(dst, sizeof(dst), "%s/%s", cfg_base, rel);
        if (!strcmp(rel, "payload.json") && path_exists(dst)) continue; /* 保留用户配置 */
        mode_t mode = is_exec_rel(rel) ? 0755 : 0644;
        if (copy_file_atomic(full, dst, mode) != 0) { closedir(d); return -1; }
        (*applied)++;
    }
    closedir(d);
    return 0;
}
static int run_prog(char *const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, 2); close(dn); }
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0; waitpid(pid, &st, 0);
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

/* ---------------- HTTP ---------------- */
typedef struct {
    char method[16];
    char path[1024];
    char query[1024];
    char *body;
    size_t body_len;
} req_t;

static void send_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; }
        off += (size_t)w;
    }
}
static void respond(int fd, int code, const char *ctype, const char *body, size_t blen) {
    const char *st = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 405 ? "Method Not Allowed" : code == 404 ? "Not Found" : "Internal Server Error";
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nCache-Control: no-store\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        code, st, ctype, blen);
    send_all(fd, hdr, (size_t)n);
    if (body && blen) send_all(fd, body, blen);
}
static void respond_json(int fd, int code, sb_t *b) { respond(fd, code, "application/json; charset=utf-8", b->p ? b->p : "{}", b->len); }
static void respond_json_err(int fd, int code, const char *msg) {
    sb_t b; sb_init(&b); sb_adds(&b, "{\"ok\":false,\"error\":"); sb_json_str(&b, msg); sb_adds(&b, "}");
    respond_json(fd, code, &b); sb_free(&b);
}
static void respond_json_ok(int fd, const char *extra_kv) {
    sb_t b; sb_init(&b); sb_adds(&b, "{\"ok\":true"); if (extra_kv && *extra_kv) { sb_addc(&b, ','); sb_adds(&b, extra_kv); } sb_adds(&b, "}");
    respond_json(fd, 200, &b); sb_free(&b);
}

static int run_script_capture(int timeout_ms, sb_t *out) {
    char *argv[] = { "/bin/sh", (char *)cfg_start, NULL };
    return run_capture(argv, timeout_ms, out);
}
static void handle_start(int fd, int is_post) {
    if (!is_post) { respond_json_err(fd, 405, "method not allowed"); return; }
    sb_t out; sb_init(&out);
    int rc = run_script_capture(30000, &out);
    int ok = rc == 0;
    sb_t b; sb_init(&b);
    sb_addf(&b, "{\"ok\":%s,\"error\":", ok ? "true" : "false");
    if (ok) sb_adds(&b, "\"\""); else sb_json_str(&b, rc == -2 ? "timeout" : "exit error");
    sb_adds(&b, ",\"output\":"); sb_json_str(&b, out.p ? out.p : "");
    sb_adds(&b, ",\"status\":"); build_status_json(&b); sb_adds(&b, "}");
    respond_json(fd, 200, &b);
    sb_free(&b); sb_free(&out);
}
static void handle_stop(int fd, int is_post) {
    if (!is_post) { respond_json_err(fd, 405, "method not allowed"); return; }
    sb_t out; sb_init(&out);
    int pid = read_pid_file("fakecloud_srv.pid");
    if (pid_alive_fakecloud(pid)) {
        kill(pid, SIGTERM);
        for (int i = 0; i < 20; i++) { usleep(100 * 1000); if (!pid_alive_fakecloud(pid)) break; }
        if (pid_alive_fakecloud(pid)) kill(pid, SIGKILL);
        sb_addf(&out, "[ui] killed pid %d\n", pid);
    } else sb_adds(&out, "[ui] fakecloud not running\n");
    const char *targets[2] = { "/etc/hosts", "/etc/ssl/certs/ca-certificates.crt" };
    int ours[2] = { hosts_mounted(), ca_mounted() };
    for (int i = 0; i < 2; i++) {
        if (ours[i]) {
            sb_t o2; sb_init(&o2);
            char *av[] = { "umount", (char *)targets[i], NULL };
            int rc = run_capture(av, 5000, &o2);
            sb_addf(&out, "[ui] umount %s rc=%d %s\n", targets[i], rc, o2.p ? o2.p : "");
            sb_free(&o2);
        } else sb_addf(&out, "[ui] %s not mounted by fakecloud\n", targets[i]);
    }
    if (!var_exec()) {
        char *av[] = { "mount", "-o", "remount,noexec,nosuid,nodev", "/var", NULL };
        run_prog(av);
    }
    int rp = read_pid_file("fakecloud_ui_relay.pid");
    if (rp > 0) sb_addf(&out, "[ui] chromium relay kept alive pid %d\n", rp);
    sb_t b; sb_init(&b);
    sb_adds(&b, "{\"ok\":true,\"output\":"); sb_json_str(&b, out.p ? out.p : "");
    sb_adds(&b, ",\"status\":"); build_status_json(&b); sb_adds(&b, "}");
    respond_json(fd, 200, &b);
    sb_free(&b); sb_free(&out);
}
static void handle_payload(int fd, const char *method, const char *body, size_t blen) {
    char pj[512]; snprintf(pj, sizeof(pj), "%s/payload.json", cfg_base);
    if (!strcmp(method, "GET")) {
        size_t len = 0; char *b = read_file(pj, &len);
        if (!b) { respond_json_err(fd, 500, strerror(errno)); return; }
        respond(fd, 200, "application/json; charset=utf-8", b, len);
        free(b);
    } else if (!strcmp(method, "POST")) {
        if (!body || blen == 0) { respond_json_err(fd, 400, "不是合法 JSON"); return; }
        /* trim */
        while (blen > 0 && isspace((unsigned char)body[0])) { body++; blen--; }
        while (blen > 0 && isspace((unsigned char)body[blen-1])) blen--;
        if (blen == 0) { respond_json_err(fd, 400, "不是合法 JSON"); return; }
        int keys = json_obj_keys(body, blen);
        if (keys < 0) {
            /* 区分是否顶层是合法 JSON 但非对象 */
            jp_t p = { body, 0, blen, 0 };
            if (jp_value(&p)) respond_json_err(fd, 400, "顶层必须是 JSON 对象且不能为空");
            else respond_json_err(fd, 400, "不是合法 JSON");
            return;
        }
        size_t oldlen = 0; char *old = read_file(pj, &oldlen);
        if (!old) { respond_json_err(fd, 500, strerror(errno)); return; }
        char bak[600]; snprintf(bak, sizeof(bak), "%s.bak", pj);
        if (write_file(bak, old, oldlen, 0644) != 0) {
            free(old);
            char msg[256]; snprintf(msg, sizeof(msg), "备份失败: %s", strerror(errno));
            respond_json_err(fd, 500, msg);
            return;
        }
        free(old);
        char tmp[600]; snprintf(tmp, sizeof(tmp), "%s.tmp", pj);
        if (write_file(tmp, body, blen, 0644) != 0) { respond_json_err(fd, 500, strerror(errno)); return; }
        if (rename(tmp, pj) != 0) { unlink(tmp); respond_json_err(fd, 500, strerror(errno)); return; }
        char md5[33]; md5_hex(body, blen, md5);
        sb_t r; sb_init(&r);
        sb_addf(&r, "{\"ok\":true,\"bytes\":%zu,\"md5\":", blen); sb_json_str(&r, md5);
        sb_addf(&r, ",\"keys\":%d}", keys);
        respond_json(fd, 200, &r); sb_free(&r);
    } else respond_json_err(fd, 405, "method not allowed");
}
static void handle_log(int fd, int lines) {
    char logpath[512]; snprintf(logpath, sizeof(logpath), "%s/fakecloud_srv.log", cfg_run);
    sb_t raw; sb_init(&raw);
    tail_lines(logpath, lines, &raw);
    sb_t out; sb_init(&out);
    char *s = raw.p ? raw.p : "";
    int at_line_start = 1;
    for (char *line = s; ; ) {
        char *nl = strchr(line, '\n');
        size_t ll = nl ? (size_t)(nl - line) : strlen(line);
        char tmp[4096]; size_t cp = ll < sizeof(tmp) - 1 ? ll : sizeof(tmp) - 1;
        memcpy(tmp, line, cp); tmp[cp] = 0;
        if (ll >= 20 && tmp[19] == ' ' && isdigit((unsigned char)tmp[0]) && tmp[4] == '/' && tmp[7] == '/') {
            char ts[20]; memcpy(ts, tmp, 19); ts[19] = 0;
            char bj[32];
            if (local_to_bj(ts, "%Y/%m/%d %H:%M:%S", bj, sizeof(bj))) {
                sb_adds(&out, bj); sb_adds(&out, tmp + 19);
            } else sb_adds(&out, tmp);
        } else sb_adds(&out, tmp);
        if (!nl) break;
        sb_addc(&out, '\n');
        line = nl + 1;
    }
    respond(fd, 200, "text/plain; charset=utf-8", out.p ? out.p : "", out.len);
    sb_free(&out); sb_free(&raw);
    (void)at_line_start;
}
static void handle_update_check(int fd) {
    manifest_t m; char err[512] = "";
    int ok = fetch_manifest(&m, err, sizeof(err)) == 0;
    sb_t b; sb_init(&b); build_update_json(&b, &m, ok, err);
    respond_json(fd, 200, &b); sb_free(&b);
}
static void handle_update_apply(int fd, int is_post, const char *query) {
    if (!is_post) { respond_json_err(fd, 405, "method not allowed"); return; }
    manifest_t m; char err[512] = "";
    if (fetch_manifest(&m, err, sizeof(err)) != 0) {
        sb_t b; sb_init(&b);
        sb_adds(&b, "{\"ok\":false,\"error\":"); sb_json_str(&b, err);
        sb_adds(&b, ",\"current\":\"" VERSION "\"}");
        respond_json(fd, 500, &b); sb_free(&b); return;
    }
    int has = ver_less(VERSION, m.version);
    int force = query && strstr(query, "force=1");
    if (!has && !force) {
        sb_t b; sb_init(&b);
        sb_adds(&b, "{\"ok\":true,\"up_to_date\":true,\"current\":\"" VERSION "\",\"latest\":"); sb_json_str(&b, m.version);
        sb_adds(&b, "}"); respond_json(fd, 200, &b); sb_free(&b); return;
    }
    if (!is_dir(cfg_run)) mkdir_p(cfg_run);
    char tmpTar[512], tmpDir[512];
    snprintf(tmpTar, sizeof(tmpTar), "%s/fakecloud_update.tar.gz", cfg_run);
    snprintf(tmpDir, sizeof(tmpDir), "%s/fakecloud_update_new", cfg_run);
    rmtree(tmpDir); mkdir_p(tmpDir);
    sb_t dummy; sb_init(&dummy);
    if (fetch_url(m.url, tmpTar, 180) != 0) {
        char msg[512]; snprintf(msg, sizeof(msg), "下载失败：%s", m.url);
        respond_json_err(fd, 500, msg); sb_free(&dummy); return;
    }
    if (m.sha256[0]) {
        char got[65];
        if (sha256_file_hex(tmpTar, got) != 0) { respond_json_err(fd, 500, "无法读取下载包"); sb_free(&dummy); return; }
        if (!strcaseeq(got, m.sha256)) {
            char msg[256]; snprintf(msg, sizeof(msg), "sha256 校验失败：期望 %s，实际 %s", m.sha256, got);
            respond_json_err(fd, 500, msg); sb_free(&dummy); return;
        }
    }
    char *tarargv[] = { "tar", "-xzf", tmpTar, "-C", tmpDir, NULL };
    if (run_prog(tarargv) != 0) {
        respond_json_err(fd, 500, "解压失败（需要 tar）"); sb_free(&dummy); return;
    }
    char srcroot[600]; snprintf(srcroot, sizeof(srcroot), "%s/fakecloud", tmpDir);
    if (!is_dir(srcroot)) snprintf(srcroot, sizeof(srcroot), "%s", tmpDir);
    const char *reqs[] = { "fakecloud", "fakecloud_ui", "fakecloud_start.sh", "register_app.sh", "webapp/tesla.fakecloud/webapp.json" };
    for (int i = 0; i < 5; i++) {
        char fp[1200]; snprintf(fp, sizeof(fp), "%s/%s", srcroot, reqs[i]);
        struct stat st;
        if (stat(fp, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0) {
            char msg[256]; snprintf(msg, sizeof(msg), "安装包缺少文件: %s", reqs[i]);
            respond_json_err(fd, 500, msg); sb_free(&dummy); return;
        }
    }
    int applied = 0;
    if (apply_tree(srcroot, "", &applied) != 0) {
        char msg[256]; snprintf(msg, sizeof(msg), "写入失败: %s", strerror(errno));
        respond_json_err(fd, 500, msg); sb_free(&dummy); return;
    }
    const char *exes[4] = { "fakecloud", "fakecloud_ui", "fakecloud_start.sh", "register_app.sh" };
    for (int i = 0; i < 4; i++) {
        char fp[1200]; snprintf(fp, sizeof(fp), "%s/%s", cfg_base, exes[i]);
        chmod(fp, 0755);
    }
    unlink(tmpTar); rmtree(tmpDir);
    spawn_start_script();
    sb_t b; sb_init(&b);
    sb_adds(&b, "{\"ok\":true,\"updated_to\":"); sb_json_str(&b, m.version);
    sb_addf(&b, ",\"files\":%d,\"bytes\":%lld,\"restarting\":true,\"message\":", applied, m.size);
    char msg[128]; snprintf(msg, sizeof(msg), "已更新 %d 个文件，控制台即将重启", applied);
    sb_json_str(&b, msg); sb_adds(&b, "}");
    respond_json(fd, 200, &b); sb_free(&b); sb_free(&dummy);
}

static void handle_conn(int fd) {
    /* 读请求头 */
    char hdr[65536]; size_t hlen = 0;
    struct timeval tv = { 10, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    while (hlen + 1 < sizeof(hdr)) {
        ssize_t n = recv(fd, hdr + hlen, sizeof(hdr) - 1 - hlen, 0);
        if (n <= 0) break;
        hlen += (size_t)n; hdr[hlen] = 0;
        if (strstr(hdr, "\r\n\r\n")) break;
    }
    if (hlen == 0) { close(fd); return; }
    char *hend = strstr(hdr, "\r\n\r\n");
    if (!hend) { close(fd); return; }
    size_t headlen = (size_t)(hend - hdr) + 4;
    req_t req; memset(&req, 0, sizeof(req));
    char method[16] = "", target[2048] = "";
    sscanf(hdr, "%15s %2047s", method, target);
    snprintf(req.method, sizeof(req.method), "%s", method);
    char *q = strchr(target, '?');
    if (q) { snprintf(req.query, sizeof(req.query), "%s", q + 1); *q = 0; }
    snprintf(req.path, sizeof(req.path), "%s", target);
    size_t clen = 0;
    char *cl = strcasestr(hdr, "Content-Length:");
    if (cl) clen = (size_t)strtoull(cl + 15, NULL, 10);
    if (clen > (1u << 20)) clen = 1u << 20;
    size_t have = hlen > headlen ? hlen - headlen : 0;
    size_t need = clen > have ? clen - have : 0;
    char *body = malloc(clen + 1);
    req.body = body; req.body_len = 0;
    if (body) {
        if (have > clen) have = clen;
        if (have) memcpy(body, hdr + headlen, have);
        req.body_len = have;
        while (req.body_len < clen && need > 0) {
            ssize_t n = recv(fd, body + req.body_len, clen - req.body_len, 0);
            if (n <= 0) break;
            req.body_len += (size_t)n;
        }
        body[req.body_len] = 0;
    }
    const char *m = req.method;
    int is_get = !strcmp(m, "GET");
    int is_post = !strcmp(m, "POST");
    (void)is_get;
    if (!strcmp(req.path, "/") || !strcmp(req.path, "/index.html")) {
        respond(fd, 200, "text/html; charset=utf-8", (const char *)index_html, index_html_len);
    } else if (!strcmp(req.path, "/api/status")) {
        sb_t b; sb_init(&b); build_status_json(&b); respond_json(fd, 200, &b); sb_free(&b);
    } else if (!strcmp(req.path, "/api/payload")) {
        handle_payload(fd, m, req.body, req.body_len);
    } else if (!strcmp(req.path, "/api/start") || !strcmp(req.path, "/api/restart")) {
        handle_start(fd, is_post);
    } else if (!strcmp(req.path, "/api/stop")) {
        handle_stop(fd, is_post);
    } else if (!strcmp(req.path, "/api/log")) {
        int lines = 40;
        if (req.query[0]) {
            char *p = strstr(req.query, "lines=");
            if (p) { int v = atoi(p + 6); if (v > 0 && v <= 500) lines = v; }
        }
        handle_log(fd, lines);
    } else if (!strcmp(req.path, "/api/hits")) {
        sb_t b; sb_init(&b); handle_hits_json(&b); respond_json(fd, 200, &b); sb_free(&b);
    } else if (!strcmp(req.path, "/api/update/check")) {
        handle_update_check(fd);
    } else if (!strcmp(req.path, "/api/update/apply")) {
        handle_update_apply(fd, is_post, req.query);
    } else {
        respond(fd, 404, "text/plain; charset=utf-8", "404 page not found\n", 19);
    }
    free(req.body);
    close(fd);
}

static void parse_args(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        char *a = argv[i];
        char *val = NULL;
        char name[64];
        char *eq = strchr(a, '=');
        if (eq) {
            size_t nl = (size_t)(eq - a); if (nl >= sizeof(name)) nl = sizeof(name) - 1;
            memcpy(name, a, nl); name[nl] = 0; val = eq + 1;
        } else snprintf(name, sizeof(name), "%s", a);
        if (!val && i + 1 < argc) val = argv[i + 1];
        if (!strcmp(name, "-listen") || !strcmp(name, "--listen")) { if (val) cfg_listen = val; if (!eq) i++; }
        else if (!strcmp(name, "-base")) { if (val) cfg_base = val; if (!eq) i++; }
        else if (!strcmp(name, "-run")) { if (val) cfg_run = val; if (!eq) i++; }
        else if (!strcmp(name, "-start-script")) { if (val) cfg_start = val; if (!eq) i++; }
        else if (!strcmp(name, "-ui-port")) { if (val) cfg_uiport = atoi(val); if (!eq) i++; }
        else if (!strcmp(name, "-unix")) { if (val) cfg_unix = val; if (!eq) i++; }
        else if (!strcmp(name, "-update-manifest")) { if (val) cfg_update_url = val; if (!eq) i++; }
        else if (!strcmp(name, "-update-mirror")) { if (val) cfg_update_mirror = val; if (!eq) i++; }
        else if (!strcmp(name, "-h") || !strcmp(name, "--help")) {
            printf("fakecloud_ui %s\n", VERSION);
            printf("  -listen ip:port  -base dir  -run dir  -start-script path  -ui-port n  -unix path\n");
            printf("  -update-manifest url  -update-mirror url\n");
            exit(0);
        }
    }
}

static void logf_file(const char *fmt, ...) {
    char buf[1024]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    char now[32]; fmt_time_local(time(NULL), now, sizeof(now));
    fprintf(stderr, "%s %s\n", now, buf);
    fflush(stderr);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    parse_args(argc, argv);
    int tcp4 = socket(AF_INET, SOCK_STREAM, 0);
    if (tcp4 < 0) { perror("socket"); return 1; }
    int one = 1; setsockopt(tcp4, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    char host[64] = "127.0.0.1", port[16] = "18888";
    char *colon = strrchr(cfg_listen, ':');
    if (colon) {
        size_t hl = (size_t)(colon - cfg_listen); if (hl >= sizeof(host)) hl = sizeof(host) - 1;
        memcpy(host, cfg_listen, hl); host[hl] = 0;
        snprintf(port, sizeof(port), "%s", colon + 1);
    }
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (inet_addr(host) != INADDR_NONE) sa.sin_addr.s_addr = inet_addr(host);
    sa.sin_port = htons((uint16_t)atoi(port));
    if (bind(tcp4, (struct sockaddr *)&sa, sizeof(sa)) != 0) { perror("bind"); return 1; }
    if (listen(tcp4, 32) != 0) { perror("listen"); return 1; }

    int unixfd = -1;
    if (cfg_unix[0]) {
        unlink(cfg_unix);
        unixfd = socket(AF_UNIX, SOCK_STREAM, 0);
        struct sockaddr_un un; memset(&un, 0, sizeof(un));
        un.sun_family = AF_UNIX;
        snprintf(un.sun_path, sizeof(un.sun_path), "%s", cfg_unix);
        if (bind(unixfd, (struct sockaddr *)&un, sizeof(un)) == 0 && listen(unixfd, 32) == 0) {
            chmod(cfg_unix, 0666);
            logf_file("[fakecloud_ui] unix %s", cfg_unix);
        } else { close(unixfd); unixfd = -1; }
    }
    logf_file("[fakecloud_ui] %s listening %s base=%s run=%s", VERSION, cfg_listen, cfg_base, cfg_run);
    for (;;) {
        struct pollfd pf[2]; int nf = 1;
        pf[0].fd = tcp4; pf[0].events = POLLIN;
        if (unixfd >= 0) { pf[1].fd = unixfd; pf[1].events = POLLIN; nf = 2; }
        int pr = poll(pf, nf, -1);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        for (int i = 0; i < nf; i++) {
            if (!(pf[i].revents & POLLIN)) continue;
            int c = accept(pf[i].fd, NULL, NULL);
            if (c < 0) continue;
            pid_t pid = fork();
            if (pid == 0) {
                close(tcp4); if (unixfd >= 0) close(unixfd);
                handle_conn(c);
                _exit(0);
            }
            close(c);
            /* 回收僵尸子进程 */
            while (waitpid(-1, NULL, WNOHANG) > 0) {}
        }
    }
    return 0;
}
