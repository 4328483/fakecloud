// fakecloud_ui (C 版): 车机本地假云端控制台（127.0.0.1:18888）
// 主服务（443 HTTPS）为独立的 Go 原版 fakecloud，原生支持 HTTP/2。
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/md5.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "embedded.h"

#define DEFAULT_LISTEN   "127.0.0.1:443"
#define DEFAULT_PAYLOAD  "/home/tesla/fakecloud/payload.json"
#define BODY_LIMIT       (1UL << 20)
#define GO_ZERO_TIME_SEC (-62135596800LL)

/* ---------- logging (Go log.Printf default format) ---------- */
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;

static void log_msg(const char *fmt, ...) {
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char ts[64];
    strftime(ts, sizeof(ts), "%Y/%m/%d %H:%M:%S", &tm);
    va_list ap;
    va_start(ap, fmt);
    pthread_mutex_lock(&g_log_mu);
    fprintf(stderr, "%s ", ts);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    pthread_mutex_unlock(&g_log_mu);
    va_end(ap);
}

static void server_md5_hex(const unsigned char *data, size_t len, char out[33]) {
    unsigned char digest[MD5_DIGEST_LENGTH];
    MD5(data, len, digest);
    static const char hexdigits[] = "0123456789abcdef";
    for (int i = 0; i < MD5_DIGEST_LENGTH; i++) {
        out[i * 2] = hexdigits[digest[i] >> 4];
        out[i * 2 + 1] = hexdigits[digest[i] & 0x0f];
    }
    out[32] = '\0';
}

/* ---------- payload store (hot reload by mtime) ---------- */
typedef struct {
    pthread_rwlock_t lock;
    unsigned char *data;
    size_t len;
    char *path;
    long long mod_sec;
    long mod_nsec;
} payload_store;

static payload_store g_store;

static int is_ascii_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

/* ---------- minimal JSON validator (Go json.Unmarshal into map[string]interface{}) ---------- */
typedef struct {
    const char *p;
    const char *end;
    int depth;
} json_cursor;

static void json_ws(json_cursor *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r'))
        c->p++;
}

static int json_hexval(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static int json_string(json_cursor *c) {
    if (c->p >= c->end || *c->p != '"') return 0;
    c->p++;
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch == '"') return 1;
        if (ch < 0x20) return 0;
        if (ch == '\\') {
            if (c->p >= c->end) return 0;
            char esc = *c->p++;
            switch (esc) {
                case '"': case '\\': case '/': case 'b': case 'f': case 'n': case 'r': case 't':
                    break;
                case 'u': {
                    if (c->end - c->p < 4) return 0;
                    for (int i = 0; i < 4; i++) {
                        if (json_hexval(c->p[i]) < 0) return 0;
                    }
                    c->p += 4;
                    break;
                }
                default:
                    return 0;
            }
        }
    }
    return 0;
}

static int json_number(json_cursor *c) {
    if (c->p < c->end && *c->p == '-') c->p++;
    if (c->p >= c->end) return 0;
    if (*c->p == '0') {
        c->p++;
    } else if (*c->p >= '1' && *c->p <= '9') {
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    } else {
        return 0;
    }
    if (c->p < c->end && *c->p == '.') {
        c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') return 0;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        c->p++;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') return 0;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    }
    return 1;
}

static int json_value(json_cursor *c);

static int json_object(json_cursor *c) {
    c->p++; /* { */
    json_ws(c);
    if (c->p < c->end && *c->p == '}') { c->p++; return 1; }
    for (;;) {
        json_ws(c);
        if (!json_string(c)) return 0;
        json_ws(c);
        if (c->p >= c->end || *c->p != ':') return 0;
        c->p++;
        json_ws(c);
        if (!json_value(c)) return 0;
        json_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == ',') { c->p++; continue; }
        if (*c->p == '}') { c->p++; return 1; }
        return 0;
    }
}

static int json_array(json_cursor *c) {
    c->p++; /* [ */
    json_ws(c);
    if (c->p < c->end && *c->p == ']') { c->p++; return 1; }
    for (;;) {
        json_ws(c);
        if (!json_value(c)) return 0;
        json_ws(c);
        if (c->p >= c->end) return 0;
        if (*c->p == ',') { c->p++; continue; }
        if (*c->p == ']') { c->p++; return 1; }
        return 0;
    }
}

static int json_value(json_cursor *c) {
    if (c->depth++ > 512) return 0;
    json_ws(c);
    int ok = 0;
    if (c->p >= c->end) {
        ok = 0;
    } else if (*c->p == '{') {
        ok = json_object(c);
    } else if (*c->p == '[') {
        ok = json_array(c);
    } else if (*c->p == '"') {
        ok = json_string(c);
    } else if (*c->p == '-' || (*c->p >= '0' && *c->p <= '9')) {
        ok = json_number(c);
    } else if ((size_t)(c->end - c->p) >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4; ok = 1;
    } else if ((size_t)(c->end - c->p) >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5; ok = 1;
    } else if ((size_t)(c->end - c->p) >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4; ok = 1;
    }
    c->depth--;
    return ok;
}

static int json_is_valid_payload(const unsigned char *data, size_t len) {
    json_cursor c = { (const char *)data, (const char *)data + len, 0 };
    json_ws(&c);
    if (c.p >= c.end) return 0;
    if (*c.p == '{') {
        if (!json_value(&c)) return 0;
    } else if ((size_t)(c.end - c.p) >= 4 && memcmp(c.p, "null", 4) == 0) {
        c.p += 4;
    } else {
        return 0;
    }
    json_ws(&c);
    return c.p == c.end;
}

/* returns malloc'ed trimmed payload, NULL on error; err_no=0 means invalid JSON */
static unsigned char *read_valid_payload(const char *path, size_t *out_len, int *err_no, char *errbuf, size_t errsz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        *err_no = errno;
        snprintf(errbuf, errsz, "%s", strerror(errno));
        return NULL;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        *err_no = errno;
        snprintf(errbuf, errsz, "%s", strerror(errno));
        close(fd);
        return NULL;
    }
    if (S_ISDIR(st.st_mode)) {
        *err_no = EISDIR;
        snprintf(errbuf, errsz, "is a directory");
        close(fd);
        return NULL;
    }
    size_t cap = 4096, len = 0;
    if (st.st_size > 0) cap = (size_t)st.st_size + 1;
    unsigned char *buf = malloc(cap + 1);
    if (!buf) {
        *err_no = ENOMEM;
        snprintf(errbuf, errsz, "out of memory");
        close(fd);
        return NULL;
    }
    for (;;) {
        if (len == cap) {
            cap *= 2;
            unsigned char *nb = realloc(buf, cap + 1);
            if (!nb) {
                free(buf); close(fd);
                *err_no = ENOMEM;
                snprintf(errbuf, errsz, "out of memory");
                return NULL;
            }
            buf = nb;
        }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0) {
            if (errno == EINTR) continue;
            *err_no = errno;
            snprintf(errbuf, errsz, "%s", strerror(errno));
            free(buf); close(fd);
            return NULL;
        }
        if (n == 0) break;
        len += (size_t)n;
    }
    close(fd);
    size_t start = 0, end = len;
    while (start < end && is_ascii_space(buf[start])) start++;
    while (end > start && is_ascii_space(buf[end - 1])) end--;
    size_t tlen = end - start;
    if (start > 0) memmove(buf, buf + start, tlen);
    buf[tlen] = '\0';
    if (!json_is_valid_payload(buf, tlen)) {
        free(buf);
        *err_no = 0;
        snprintf(errbuf, errsz, "invalid json payload");
        return NULL;
    }
    *out_len = tlen;
    *err_no = 0;
    return buf;
}

static void store_init(const unsigned char *embedded, size_t embedded_len, const char *path) {
    pthread_rwlock_init(&g_store.lock, NULL);
    g_store.data = malloc(embedded_len ? embedded_len : 1);
    memcpy(g_store.data, embedded, embedded_len);
    g_store.len = embedded_len;
    g_store.path = strdup(path ? path : "");
    g_store.mod_sec = GO_ZERO_TIME_SEC;
    g_store.mod_nsec = 0;

    if (!g_store.path || g_store.path[0] == '\0') return;

    size_t len = 0;
    int err_no = 0;
    char errbuf[256];
    unsigned char *data = read_valid_payload(g_store.path, &len, &err_no, errbuf, sizeof(errbuf));
    if (!data) {
        if (err_no != ENOENT) {
            log_msg("[payload] WARN initial external load failed, using embedded: %s", errbuf);
        }
        return;
    }
    free(g_store.data);
    g_store.data = data;
    g_store.len = len;
    struct stat st;
    if (stat(g_store.path, &st) == 0) {
        g_store.mod_sec = (long long)st.st_mtim.tv_sec;
        g_store.mod_nsec = st.st_mtim.tv_nsec;
    }
    char md5[33];
    server_md5_hex(g_store.data, g_store.len, md5);
    log_msg("[payload] loaded %s bytes=%zu md5=%s", g_store.path, g_store.len, md5);
}

static unsigned char *store_get(size_t *out_len) {
    unsigned char *copy = NULL;
    if (!g_store.path || g_store.path[0] == '\0') {
        pthread_rwlock_rdlock(&g_store.lock);
        copy = malloc(g_store.len ? g_store.len : 1);
        if (copy) { memcpy(copy, g_store.data, g_store.len); *out_len = g_store.len; }
        pthread_rwlock_unlock(&g_store.lock);
        return copy;
    }
    struct stat st;
    if (stat(g_store.path, &st) != 0) {
        pthread_rwlock_rdlock(&g_store.lock);
        copy = malloc(g_store.len ? g_store.len : 1);
        if (copy) { memcpy(copy, g_store.data, g_store.len); *out_len = g_store.len; }
        pthread_rwlock_unlock(&g_store.lock);
        return copy;
    }
    long long sec = (long long)st.st_mtim.tv_sec;
    long nsec = st.st_mtim.tv_nsec;
    pthread_rwlock_rdlock(&g_store.lock);
    int same = (sec == g_store.mod_sec && nsec == g_store.mod_nsec);
    if (same) {
        copy = malloc(g_store.len ? g_store.len : 1);
        if (copy) { memcpy(copy, g_store.data, g_store.len); *out_len = g_store.len; }
        pthread_rwlock_unlock(&g_store.lock);
        return copy;
    }
    pthread_rwlock_unlock(&g_store.lock);

    size_t len = 0;
    int err_no = 0;
    char errbuf[256];
    unsigned char *fresh = read_valid_payload(g_store.path, &len, &err_no, errbuf, sizeof(errbuf));
    if (!fresh) {
        log_msg("[payload] WARN reload failed, keeping previous: %s", errbuf);
        pthread_rwlock_rdlock(&g_store.lock);
        copy = malloc(g_store.len ? g_store.len : 1);
        if (copy) { memcpy(copy, g_store.data, g_store.len); *out_len = g_store.len; }
        pthread_rwlock_unlock(&g_store.lock);
        return copy;
    }
    pthread_rwlock_wrlock(&g_store.lock);
    free(g_store.data);
    g_store.data = fresh;
    g_store.len = len;
    g_store.mod_sec = sec;
    g_store.mod_nsec = nsec;
    char md5buf[33];
    server_md5_hex(fresh, len, md5buf);
    copy = malloc(len ? len : 1);
    if (copy) memcpy(copy, fresh, len);
    pthread_rwlock_unlock(&g_store.lock);
    log_msg("[payload] reloaded %s bytes=%zu md5=%s", g_store.path, len, md5buf);
    *out_len = len;
    return copy;
}

/* ---------- host / path matching helpers ---------- */
static void trim_ws_copy(const char *in, char *out, size_t cap) {
    if (!in) in = "";
    while (*in && is_ascii_space((unsigned char)*in)) in++;
    size_t len = strlen(in);
    while (len > 0 && is_ascii_space((unsigned char)in[len - 1])) len--;
    if (len >= cap) len = cap - 1;
    memmove(out, in, len);
    out[len] = '\0';
}

static void ascii_lower(char *s) {
    for (; *s; s++) {
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
    }
}

static int atoi_full(const char *s) {
    if (!s || !*s) return 0;
    const char *p = s;
    if (*p == '+' || *p == '-') p++;
    if (!*p) return 0;
    for (const char *q = p; *q; q++) {
        if (*q < '0' || *q > '9') return 0;
    }
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') return 0;
    (void)v;
    return 1;
}

/* returns 1 on success, host without brackets written to out */
static int split_host_port(const char *s, char *host, size_t hostcap) {
    if (s[0] == '[') {
        const char *rb = strchr(s, ']');
        if (!rb) return 0;
        if (rb[1] != ':') return 0;
        size_t len = (size_t)(rb - s - 1);
        if (len >= hostcap) len = hostcap - 1;
        memcpy(host, s + 1, len);
        host[len] = '\0';
        return 1;
    }
    int colons = 0;
    const char *last = NULL;
    for (const char *p = s; *p; p++) {
        if (*p == ':') { colons++; last = p; }
    }
    if (colons != 1) return 0;
    size_t len = (size_t)(last - s);
    if (len >= hostcap) len = hostcap - 1;
    memcpy(host, s, len);
    host[len] = '\0';
    return 1;
}

static void host_only(const char *in, char *out, size_t cap) {
    char buf[1024];
    trim_ws_copy(in, buf, sizeof(buf));
    char *at = strchr(buf, '@');
    if (at) memmove(buf, at + 1, strlen(at + 1) + 1);
    char host[1024];
    if (split_host_port(buf, host, sizeof(host))) {
        snprintf(buf, sizeof(buf), "%s", host);
    } else if (!strchr(buf, ']')) {
        char *c = strrchr(buf, ':');
        if (c && atoi_full(c + 1)) *c = '\0';
    }
    /* strings.Trim(s, "[]") */
    char *start = buf;
    while (*start == '[' || *start == ']') start++;
    size_t len = strlen(start);
    while (len > 0 && (start[len - 1] == '[' || start[len - 1] == ']')) len--;
    if (len >= cap) len = cap - 1;
    memcpy(out, start, len);
    out[len] = '\0';
    if (len > 0 && out[len - 1] == '.') out[len - 1] = '\0';
    ascii_lower(out);
}

static int is_ape_host(const char *host) {
    char buf[1024];
    trim_ws_copy(host, buf, sizeof(buf));
    size_t len = strlen(buf);
    if (len > 0 && buf[len - 1] == '.') buf[len - 1] = '\0';
    len = strlen(buf);
    ascii_lower(buf);
    if (len >= 18 && strcmp(buf + len - 18, ".ap.tesla.services") == 0) return 1;
    static const char *prefixes[] = {
        "hermes-", "apf-api.", "telemetry-", "apmv3.", "x1.", "s3.", "apigateway-", NULL
    };
    for (int i = 0; prefixes[i]; i++) {
        if (strncmp(buf, prefixes[i], strlen(prefixes[i])) == 0) return 1;
    }
    return strstr(buf, "api-ap-") != NULL;
}

static int ci_prefix(const char *s, const char *prefix) {
    for (; *prefix; s++, prefix++) {
        char a = *s;
        char b = *prefix;
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static int path_matches_feature(const char *path) {
    static const char needle[] = "/feature_configuration";
    size_t nlen = sizeof(needle) - 1;
    for (const char *p = path; *p; p++) {
        if (!ci_prefix(p, needle)) continue;
        const char *rest = p + nlen;
        if (*rest == '\0') return 1;
        if (rest[0] == '/' && rest[1] == '\0') return 1;
    }
    return 0;
}

static int path_matches_stub(const char *path) {
    for (const char *p = path; *p; p++) {
        if (*p != '/') continue;
        const char *q = p + 1;
        if (ci_prefix(q, "weather")) {
            const char *r = q + 7;
            if (*r == '\0' || *r == '/') return 1;
        }
        if (ci_prefix(q, "stations")) {
            const char *r = q + 8;
            if (*r == '\0' || *r == '/') return 1;
        }
        if (ci_prefix(q, "supercharger")) return 1;
        if (ci_prefix(q, "telemetry")) {
            const char *r = q + 9;
            if (*r == '\0' || *r == '/') return 1;
        }
        if (ci_prefix(q, "map")) {
            const char *r = q + 3;
            if (*r == 's') r++;
            if (*r == '\0' || *r == '/') return 1;
        }
    }
    return 0;
}

/* ---------- TLS / HTTP ---------- */
static SSL_CTX *g_ctx = NULL;

static void set_socket_timeout(int fd, int seconds) {
    struct timeval tv;
    tv.tv_sec = seconds;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static void format_sockaddr(const struct sockaddr *sa, socklen_t salen, char *out, size_t cap, int with_port) {
    char ip[INET6_ADDRSTRLEN] = "";
    unsigned port = 0;
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
        inet_ntop(AF_INET, &s4->sin_addr, ip, sizeof(ip));
        port = ntohs(s4->sin_port);
    } else if (sa->sa_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
        inet_ntop(AF_INET6, &s6->sin6_addr, ip, sizeof(ip));
        port = ntohs(s6->sin6_port);
    } else {
        snprintf(out, cap, "%s", "");
        return;
    }
    if (!with_port) {
        snprintf(out, cap, "%s", ip);
    } else if (sa->sa_family == AF_INET6) {
        snprintf(out, cap, "[%s]:%u", ip, port);
    } else {
        snprintf(out, cap, "%s:%u", ip, port);
    }
    (void)salen;
}

static int sni_callback(SSL *ssl, int *al, void *arg) {
    (void)arg;
    const char *name = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    if (!name) return SSL_TLSEXT_ERR_OK;
    char sni[512];
    trim_ws_copy(name, sni, sizeof(sni));
    size_t len = strlen(sni);
    if (len > 0 && sni[len - 1] == '.') sni[len - 1] = '\0';
    ascii_lower(sni);
    len = strlen(sni);
    if (len >= 7 && strncmp(sni, "api-ap-", 7) == 0) {
        char addr[128] = "";
        struct sockaddr_storage ss;
        socklen_t sl = sizeof(ss);
        int fd = SSL_get_fd(ssl);
        if (fd >= 0 && getpeername(fd, (struct sockaddr *)&ss, &sl) == 0) {
            format_sockaddr((struct sockaddr *)&ss, sl, addr, sizeof(addr), 1);
        }
        log_msg("[BLOCK-APE] %s sni=%s closed (real-cloud passthrough disabled)", addr, sni);
        if (al) *al = SSL_AD_INTERNAL_ERROR;
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    return SSL_TLSEXT_ERR_OK;
}

typedef struct {
    SSL *ssl;
    unsigned char buf[16384];
    size_t pos;
    size_t len;
} conn_t;

static int conn_fill(conn_t *c) {
    if (c->pos < c->len) return 1;
    int n = SSL_read(c->ssl, c->buf, sizeof(c->buf));
    if (n <= 0) return 0;
    c->pos = 0;
    c->len = (size_t)n;
    return 1;
}

/* read one line without trailing CR/LF; returns length >=0, -1 on EOF/error */
static int conn_read_line(conn_t *c, char *out, size_t cap) {
    size_t n = 0;
    for (;;) {
        if (!conn_fill(c)) return -1;
        unsigned char ch = c->buf[c->pos++];
        if (ch == '\n') {
            if (n > 0 && out[n - 1] == '\r') n--;
            out[n] = '\0';
            return (int)n;
        }
        if (n + 1 >= cap) return -1;
        out[n++] = (char)ch;
    }
}

static int conn_read_exact(conn_t *c, unsigned char *out, size_t n) {
    size_t got = 0;
    while (got < n) {
        if (!conn_fill(c)) return 0;
        size_t avail = c->len - c->pos;
        size_t take = n - got;
        if (take > avail) take = avail;
        if (out) memcpy(out + got, c->buf + c->pos, take);
        c->pos += take;
        got += take;
    }
    return 1;
}

static void ssl_write_all(SSL *ssl, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = SSL_write(ssl, buf + off, (int)(len - off));
        if (n <= 0) break;
        off += (size_t)n;
    }
}

static void send_response(SSL *ssl, const char *method, int status,
                          const unsigned char *body, size_t body_len,
                          const char *extra_name, const char *extra_val,
                          int close_conn) {
    const char *reason = (status == 200) ? "OK" : (status == 503) ? "Service Unavailable" : "Error";
    char date[64];
    time_t now = time(NULL);
    struct tm gmt;
    gmtime_r(&now, &gmt);
    strftime(date, sizeof(date), "%a, %d %b %Y %H:%M:%S GMT", &gmt);

    char head[2048];
    int n = snprintf(head, sizeof(head),
        "HTTP/1.1 %d %s\r\n"
        "Cache-Control: no-store\r\n"
        "Content-Length: %zu\r\n"
        "Content-Type: application/json\r\n"
        "%s%s%s\r\n"
        "Date: %s\r\n"
        "%s\r\n",
        status, reason, body_len,
        extra_name ? extra_name : "", extra_name ? ": " : "",
        extra_val ? extra_val : "", date,
        close_conn ? "Connection: close\r\n" : "");
    if (n > 0) ssl_write_all(ssl, head, (size_t)n);
    if (strcmp(method, "HEAD") != 0 && body_len > 0) {
        ssl_write_all(ssl, (const char *)body, body_len);
    }
}

static int parse_hex_chunk_size(const char *s, long long *out) {
    while (*s == ' ' || *s == '\t') s++;
    if (!isxdigit((unsigned char)*s)) return 0;
    errno = 0;
    char *end = NULL;
    long long v = strtoll(s, &end, 16);
    if (errno != 0 || end == s || v < 0) return 0;
    *out = v;
    return 1;
}

static void handle_http(SSL *ssl, int fd, const char *remote_host, const char *remote_full) {
    conn_t c;
    memset(&c, 0, sizeof(c));
    c.ssl = ssl;

    for (;;) {
        char line[16384];
        int ll = conn_read_line(&c, line, sizeof(line));
        if (ll < 0) break;
        while (ll == 0) { /* tolerate leading blank lines */
            ll = conn_read_line(&c, line, sizeof(line));
            if (ll < 0) break;
        }
        if (ll < 0) break;

        char method[64] = "";
        char target[8192] = "";
        char version[32] = "";
        char *sp1 = strchr(line, ' ');
        if (!sp1) break;
        *sp1 = '\0';
        snprintf(method, sizeof(method), "%.*s", (int)sizeof(method) - 1, line);
        char *rest = sp1 + 1;
        char *sp2 = strchr(rest, ' ');
        if (sp2) {
            *sp2 = '\0';
            snprintf(version, sizeof(version), "%s", sp2 + 1);
        } else {
            snprintf(version, sizeof(version), "HTTP/1.0");
        }
        snprintf(target, sizeof(target), "%.*s", (int)sizeof(target) - 1, rest);

        char host_hdr[1024] = "";
        long long content_length = -1;
        int chunked = 0;
        int close_conn = 0;
        int expect_continue = 0;
        int http10 = (strcmp(version, "HTTP/1.0") == 0);

        for (;;) {
            int hl = conn_read_line(&c, line, sizeof(line));
            if (hl < 0) goto done;
            if (hl == 0) break;
            char *colon = strchr(line, ':');
            if (!colon) continue;
            *colon = '\0';
            char *val = colon + 1;
            trim_ws_copy(line, line, sizeof(line));
            trim_ws_copy(val, val, strlen(val) + 1);
            if (strcasecmp(line, "Host") == 0) {
                snprintf(host_hdr, sizeof(host_hdr), "%s", val);
            } else if (strcasecmp(line, "Content-Length") == 0) {
                char *end = NULL;
                errno = 0;
                long long v = strtoll(val, &end, 10);
                if (errno == 0 && end != val && *end == '\0' && v >= 0) content_length = v;
            } else if (strcasecmp(line, "Transfer-Encoding") == 0) {
                if (strcasestr(val, "chunked")) chunked = 1;
            } else if (strcasecmp(line, "Connection") == 0) {
                if (strcasestr(val, "close")) close_conn = 1;
                else if (strcasestr(val, "keep-alive")) close_conn = 0;
                if (http10 && strcasestr(val, "keep-alive")) http10 = 0;
            } else if (strcasecmp(line, "Expect") == 0) {
                if (strcasestr(val, "100-continue")) expect_continue = 1;
            }
        }
        if (http10) close_conn = 1;

        /* parse path from request target */
        char pathbuf[8192];
        const char *t = target;
        if (strncasecmp(t, "http://", 7) == 0 || strncasecmp(t, "https://", 8) == 0) {
            const char *scheme_end = strstr(t, "://");
            const char *slash = scheme_end ? strchr(scheme_end + 3, '/') : NULL;
            t = slash ? slash : "/";
        }
        const char *qmark = strchr(t, '?');
        size_t plen = qmark ? (size_t)(qmark - t) : strlen(t);
        if (plen >= sizeof(pathbuf)) plen = sizeof(pathbuf) - 1;
        memcpy(pathbuf, t, plen);
        pathbuf[plen] = '\0';
        if (pathbuf[0] == '\0') snprintf(pathbuf, sizeof(pathbuf), "/");

        if (expect_continue) {
            ssl_write_all(ssl, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        }

        /* drain request body, count max 1 MiB (Go io.Copy(io.Discard, io.LimitReader(r.Body, 1<<20))) */
        unsigned long long req_bytes = 0;
        if (chunked) {
            for (;;) {
                int sl = conn_read_line(&c, line, sizeof(line));
                if (sl < 0) { close_conn = 1; break; }
                long long chunk = 0;
                if (!parse_hex_chunk_size(line, &chunk)) { close_conn = 1; break; }
                if (chunk == 0) {
                    /* trailers */
                    for (;;) {
                        int tl = conn_read_line(&c, line, sizeof(line));
                        if (tl <= 0) break;
                    }
                    break;
                }
                long long remain = chunk;
                unsigned char tmp[4096];
                while (remain > 0) {
                    size_t want = (remain > (long long)sizeof(tmp)) ? sizeof(tmp) : (size_t)remain;
                    if (!conn_read_exact(&c, tmp, want)) { close_conn = 1; break; }
                    if (req_bytes < BODY_LIMIT) {
                        unsigned long long can = BODY_LIMIT - req_bytes;
                        if ((unsigned long long)want > can) req_bytes += can;
                        else req_bytes += want;
                    }
                    remain -= (long long)want;
                }
                if (close_conn) break;
                char crlf[4];
                if (!conn_read_exact(&c, (unsigned char *)crlf, 2)) { close_conn = 1; break; }
            }
        } else if (content_length > 0) {
            long long remain = content_length;
            if (remain > (long long)BODY_LIMIT) {
                remain = (long long)BODY_LIMIT;
                close_conn = 1;
            }
            unsigned char tmp[4096];
            while (remain > 0) {
                size_t want = (remain > (long long)sizeof(tmp)) ? sizeof(tmp) : (size_t)remain;
                if (!conn_read_exact(&c, tmp, want)) { close_conn = 1; break; }
                req_bytes += want;
                remain -= (long long)want;
            }
        }

        char host_only_buf[1024];
        host_only(host_hdr, host_only_buf, sizeof(host_only_buf));

        size_t payload_len = 0;
        unsigned char *payload = store_get(&payload_len);
        if (!payload) { close_conn = 1; break; }
        char checksum[33];
        server_md5_hex(payload, payload_len, checksum);

        /* reqURL = "https://" + r.Host + path */
        size_t urlcap = strlen(host_hdr) + strlen(pathbuf) + 16;
        char *req_url = malloc(urlcap);
        if (!req_url) { free(payload); close_conn = 1; break; }
        snprintf(req_url, urlcap, "https://%s%s", host_hdr, pathbuf);

        if (path_matches_feature(pathbuf)) {
            log_msg("[HIT] %s %s %s req=%lluB -> 200 %zuB X-Checksum=%s",
                    remote_host, method, req_url, req_bytes, payload_len, checksum);
            send_response(ssl, method, 200, payload, payload_len, "X-Checksum", checksum, close_conn);
        } else if (is_ape_host(host_only_buf)) {
            static const unsigned char body[] = "{\"error\":\"ape_cloud_blocked\"}";
            log_msg("[APE_BLOCKED] %s %s %s", remote_host, method, req_url);
            send_response(ssl, method, 503, body, sizeof(body) - 1, "X-Fsd-Mitm", "ape-blocked", close_conn);
        } else if (path_matches_stub(pathbuf)) {
            static const unsigned char body[] = "{}";
            log_msg("[STUB] %s %s %s -> 200 {}", remote_host, method, req_url);
            send_response(ssl, method, 200, body, 2, "X-Fsd-Stub", "1", close_conn);
        } else {
            static const unsigned char body[] = "{}";
            log_msg("[STUB503] %s %s %s", remote_host, method, req_url);
            send_response(ssl, method, 503, body, 2, "X-Fsd-Stub", "503", close_conn);
        }
        free(req_url);
        free(payload);
        if (close_conn) break;
    }
done:
    return;
    (void)remote_full;
    (void)fd;
}

typedef struct {
    int fd;
    char remote_host[128];
    char remote_full[160];
} conn_arg;

static void *conn_thread(void *vp) {
    conn_arg *arg = (conn_arg *)vp;
    int fd = arg->fd;
    SSL *ssl = SSL_new(g_ctx);
    if (!ssl) { close(fd); free(arg); return NULL; }
    SSL_set_fd(ssl, fd);
    if (SSL_accept(ssl) <= 0) {
        SSL_free(ssl);
        close(fd);
        free(arg);
        return NULL;
    }
    SSL_set_mode(ssl, SSL_MODE_AUTO_RETRY);
    set_socket_timeout(fd, 300);
    handle_http(ssl, fd, arg->remote_host, arg->remote_full);
    SSL_shutdown(ssl);
    SSL_free(ssl);
    close(fd);
    free(arg);
    return NULL;
}

static int load_tls_context(void) {
    g_ctx = SSL_CTX_new(TLS_server_method());
    if (!g_ctx) return 0;
    SSL_CTX_set_min_proto_version(g_ctx, TLS1_2_VERSION);
    SSL_CTX_set_options(g_ctx, SSL_OP_NO_COMPRESSION);
    SSL_CTX_set_session_cache_mode(g_ctx, SSL_SESS_CACHE_OFF);

    BIO *cbio = BIO_new_mem_buf(embedded_fullchain, (int)embedded_fullchain_len);
    if (!cbio) return 0;
    X509 *leaf = PEM_read_bio_X509(cbio, NULL, NULL, NULL);
    if (!leaf) { BIO_free(cbio); return 0; }
    if (SSL_CTX_use_certificate(g_ctx, leaf) != 1) { X509_free(leaf); BIO_free(cbio); return 0; }
    X509_free(leaf);
    for (;;) {
        X509 *extra = PEM_read_bio_X509(cbio, NULL, NULL, NULL);
        if (!extra) { ERR_clear_error(); break; }
        if (SSL_CTX_add_extra_chain_cert(g_ctx, extra) != 1) { X509_free(extra); BIO_free(cbio); return 0; }
    }
    BIO_free(cbio);

    BIO *kbio = BIO_new_mem_buf(embedded_leafkey, (int)embedded_leafkey_len);
    if (!kbio) return 0;
    EVP_PKEY *pkey = PEM_read_bio_PrivateKey(kbio, NULL, NULL, NULL);
    BIO_free(kbio);
    if (!pkey) return 0;
    int ok = (SSL_CTX_use_PrivateKey(g_ctx, pkey) == 1);
    EVP_PKEY_free(pkey);
    if (!ok) return 0;
    if (SSL_CTX_check_private_key(g_ctx) != 1) return 0;

    SSL_CTX_set_tlsext_servername_callback(g_ctx, sni_callback);
    return 1;
}

static int g_listen_fd = -1;
static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
    if (g_listen_fd >= 0) {
        int fd = g_listen_fd;
        g_listen_fd = -1;
        close(fd);
    }
}

static int make_listener(const char *addr, char *errbuf, size_t errsz) {
    char host[256] = "";
    char port[32] = "";
    if (addr[0] == '[') {
        const char *rb = strchr(addr, ']');
        if (!rb || rb[1] != ':') {
            snprintf(errbuf, errsz, "missing port in address");
            return -1;
        }
        size_t hlen = (size_t)(rb - addr - 1);
        if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
        memcpy(host, addr + 1, hlen); host[hlen] = '\0';
        snprintf(port, sizeof(port), "%s", rb + 2);
    } else {
        const char *c = strrchr(addr, ':');
        if (!c) {
            snprintf(errbuf, errsz, "missing port in address");
            return -1;
        }
        size_t hlen = (size_t)(c - addr);
        if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
        memcpy(host, addr, hlen); host[hlen] = '\0';
        snprintf(port, sizeof(port), "%s", c + 1);
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo *res = NULL;
    int rc = getaddrinfo(host[0] ? host : NULL, port, &hints, &res);
    if (rc != 0) {
        snprintf(errbuf, errsz, "%s", gai_strerror(rc));
        return -1;
    }
    int lfd = -1;
    int saved_errno = 0;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) { saved_errno = errno; continue; }
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
            saved_errno = errno;
            close(fd);
            continue;
        }
        if (listen(fd, 128) != 0) {
            saved_errno = errno;
            close(fd);
            continue;
        }
        lfd = fd;
        break;
    }
    freeaddrinfo(res);
    if (lfd < 0) snprintf(errbuf, errsz, "%s", strerror(saved_errno));
    return lfd;
}

static int server_main(int argc, char **argv) {
    const char *listen_addr = DEFAULT_LISTEN;
    const char *payload_path = DEFAULT_PAYLOAD;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "-listen") == 0 || strcmp(a, "--listen") == 0) {
            if (i + 1 < argc) listen_addr = argv[++i];
        } else if (strncmp(a, "-listen=", 8) == 0) {
            listen_addr = a + 8;
        } else if (strncmp(a, "--listen=", 9) == 0) {
            listen_addr = a + 9;
        } else if (strcmp(a, "-payload") == 0 || strcmp(a, "--payload") == 0) {
            if (i + 1 < argc) payload_path = argv[++i];
        } else if (strncmp(a, "-payload=", 9) == 0) {
            payload_path = a + 9;
        } else if (strncmp(a, "--payload=", 10) == 0) {
            payload_path = a + 10;
        }
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    /* embedded payload trimmed like Go strings.TrimSpace */
    size_t ep_len = embedded_payload_len;
    const unsigned char *ep_start = embedded_payload;
    while (ep_len > 0 && is_ascii_space(*ep_start)) { ep_start++; ep_len--; }
    while (ep_len > 0 && is_ascii_space(ep_start[ep_len - 1])) ep_len--;

    store_init(ep_start, ep_len, payload_path);

    if (!load_tls_context()) {
        unsigned long err = ERR_get_error();
        char ebuf[256];
        if (err) ERR_error_string_n(err, ebuf, sizeof(ebuf));
        else snprintf(ebuf, sizeof(ebuf), "tls init failed");
        log_msg("[START-ERR] load cert/key failed: %s", ebuf);
        return 1;
    }

    char errbuf[256];
    int lfd = make_listener(listen_addr, errbuf, sizeof(errbuf));
    if (lfd < 0) {
        log_msg("[START-ERR] listen %s failed: %s", listen_addr, errbuf);
        return 1;
    }
    g_listen_fd = lfd;

    size_t cur_len = 0;
    unsigned char *cur = store_get(&cur_len);
    char md5[33];
    if (cur) {
        server_md5_hex(cur, cur_len, md5);
        free(cur);
    } else {
        md5[0] = '\0';
    }
    log_msg("[START] listening %s payload=%zuB md5=%s cert=embedded(fullchain.pem)", listen_addr, cur_len, md5);

    for (;;) {
        struct sockaddr_storage ss;
        socklen_t sl = sizeof(ss);
        int cfd = accept(lfd, (struct sockaddr *)&ss, &sl);
        if (cfd < 0) {
            if (errno == EINTR) {
                if (g_stop) break;
                continue;
            }
            if (g_stop) break;
            break;
        }
        set_socket_timeout(cfd, 15);
        conn_arg *arg = calloc(1, sizeof(*arg));
        if (!arg) { close(cfd); continue; }
        arg->fd = cfd;
        format_sockaddr((struct sockaddr *)&ss, sl, arg->remote_host, sizeof(arg->remote_host), 0);
        format_sockaddr((struct sockaddr *)&ss, sl, arg->remote_full, sizeof(arg->remote_full), 1);
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, conn_thread, arg) != 0) {
            close(cfd);
            free(arg);
        }
        pthread_attr_destroy(&attr);
    }
    if (g_listen_fd >= 0) close(g_listen_fd);
    return 0;
}

/* ================= merged fakecloud_ui ================= */
// fakecloud_ui (C 版): 车机本地假云端控制台（HTTP 127.0.0.1:18888）
// 编译：musl-gcc -static -Os -s -o fakecloud_ui fakecloud_ui.c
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

#define VERSION "0.1.21"

static const char *cfg_listen = "127.0.0.1:18888";
static const char *cfg_base = "/var/wany/fakecloud";
static const char *cfg_run = "/run/tesla/fakecloud";
static const char *cfg_start = "/var/wany/fakecloud/fakecloud_start.sh";
static const char *cfg_unix = "";
static int cfg_uiport = 18888;
static const char *cfg_update_url = "https://gh-proxy.com/https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json";
static const char *cfg_update_mirror = "https://shturl.cc/s/https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json";
static const char *cfg_update_fallback1 = "https://ghproxy.net/https://raw.githubusercontent.com/4328483/fakecloud/main/latest.json";
static const char *cfg_update_fallback2 = "https://fastly.jsdelivr.net/gh/4328483/fakecloud@main/latest.json";
static const char *cfg_update_fallback3 = "https://gcore.jsdelivr.net/gh/4328483/fakecloud@main/latest.json";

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
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    if (!buf) { fclose(f); return NULL; }
    for (;;) {
        if (len + 2 >= cap) {
            size_t ncap = cap * 2;
            char *nb = realloc(buf, ncap);
            if (!nb) { free(buf); fclose(f); return NULL; }
            buf = nb; cap = ncap;
        }
        size_t n = fread(buf + len, 1, cap - len - 1, f);
        len += n;
        if (n == 0) {
            if (ferror(f)) { free(buf); fclose(f); return NULL; }
            break;
        }
    }
    fclose(f);
    buf[len] = 0;
    if (out_len) *out_len = len;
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
    int digits = 0, pid = 0;
    while (isdigit((unsigned char)*p)) {
        digits = 1;
        pid = pid * 10 + (*p - '0');
        if (pid > 2000000000) break;
        p++;
    }
    while (*p && isspace((unsigned char)*p)) p++;
    int ok = digits && *p == 0;
    free(b);
    return ok ? pid : 0;
}
static int port_listening_443(void) {
    size_t len = 0; char *b = read_file("/proc/net/tcp", &len);
    if (!b) return 0;
    int found = 0;
    char *save = NULL;
    for (char *line = strtok_r(b, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        unsigned int la = 0, lp = 0, ra = 0, rp = 0, st = 0;
        if (sscanf(line, " %*s %8x:%4x %8x:%4x %x", &la, &lp, &ra, &rp, &st) == 5) {
            if (la == 0x0100007Fu && lp == 443 && st == 0x0A) { found = 1; break; }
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
        sb_adds(out, "\n（执行超时）");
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
static int ca_dir_mounted(void) {
    char p[512]; snprintf(p, sizeof(p), "%s/fakecloud_certs", cfg_run);
    return same_file("/etc/ssl/certs", p);
}
static int ca_file_mounted(void) {
    char p[512]; snprintf(p, sizeof(p), "%s/fakecloud_ca.crt", cfg_run);
    return same_file("/etc/ssl/certs/ca-certificates.crt", p);
}
static int ca_mounted(void) {
    return ca_dir_mounted() || ca_file_mounted();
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
            if (strstr(l, "api-prd.vn.cloud.tesla.cn") || strstr(l, "api-ap-prd.vn.cloud.tesla.cn")) {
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
static int fetch_update_url(const char *url, const char *out, int max_sec) {
    if (fetch_url(url, out, max_sec) == 0) return 0;
    if (!strncmp(url, "https://github.com/", 19) ||
        !strncmp(url, "https://raw.githubusercontent.com/", 34) ||
        !strncmp(url, "https://objects.githubusercontent.com/", 38)) {
        const char *proxies[3] = { "https://gh-proxy.com/", "https://shturl.cc/s/", "https://ghproxy.net/" };
        for (int i = 0; i < 3; i++) {
            char proxied[2048];
            int n = snprintf(proxied, sizeof(proxied), "%s%s", proxies[i], url);
            if (n > 0 && n < (int)sizeof(proxied)) {
                unlink(out);
                if (fetch_url(proxied, out, max_sec) == 0) return 0;
            }
        }
    }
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
    const char *cand[5] = { cfg_update_url, cfg_update_mirror, cfg_update_fallback1, cfg_update_fallback2, cfg_update_fallback3 };
    const char *urls[5]; int nu = 0;
    for (int i = 0; i < 5; i++) {
        if (!cand[i] || !cand[i][0]) continue;
        int dup = 0;
        for (int j = 0; j < nu; j++) if (!strcmp(urls[j], cand[i])) { dup = 1; break; }
        if (!dup) urls[nu++] = cand[i];
    }
    char tmppath[512]; snprintf(tmppath, sizeof(tmppath), "%s/.upd_manifest.json", cfg_run);
    if (!is_dir(cfg_run)) mkdir_p(cfg_run);
    char lasterr[512] = "无法获取更新清单";
    for (int i = 0; i < nu; i++) {
        unlink(tmppath);
        if (fetch_url(urls[i], tmppath, 20) != 0) {
            snprintf(lasterr, sizeof(lasterr), "获取更新清单失败：%s（已依次尝试所有可用线路，需要车机有 curl 或 wget 且网络可访问更新源）", urls[i]);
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
        || !strcmp(rel, "webapp/tesla.fakecloud/config");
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
        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nCache-Control: no-store, no-cache, must-revalidate, max-age=0\r\nPragma: no-cache\r\nExpires: 0\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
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
static void handle_start(int fd, int is_post, int is_restart) {
    if (!is_post) { respond_json_err(fd, 405, "不支持的请求方法"); return; }
    int curpid = read_pid_file("fakecloud_srv.pid");
    int running = pid_alive_fakecloud(curpid);
    if (!is_restart && running) {
        sb_t b; sb_init(&b);
        sb_adds(&b, "{\"ok\":false,\"error\":\"服务已在运行，无需重复启动\",\"output\":\"\",\"status\":");
        build_status_json(&b); sb_adds(&b, "}");
        respond_json(fd, 200, &b); sb_free(&b); return;
    }
    if (is_restart && !running) {
        sb_t b; sb_init(&b);
        sb_adds(&b, "{\"ok\":false,\"error\":\"服务当前未运行，无需重启\",\"output\":\"\",\"status\":");
        build_status_json(&b); sb_adds(&b, "}");
        respond_json(fd, 200, &b); sb_free(&b); return;
    }
    sb_t out; sb_init(&out);
    int rc = run_script_capture(30000, &out);
    int ok = rc == 0;
    sb_t b; sb_init(&b);
    sb_addf(&b, "{\"ok\":%s,\"error\":", ok ? "true" : "false");
    if (ok) sb_adds(&b, "\"\""); else sb_json_str(&b, rc == -2 ? "执行超时" : "脚本执行失败");
    sb_adds(&b, ",\"output\":"); sb_json_str(&b, out.p ? out.p : "");
    sb_adds(&b, ",\"status\":"); build_status_json(&b); sb_adds(&b, "}");
    respond_json(fd, 200, &b);
    sb_free(&b); sb_free(&out);
}
static void handle_stop(int fd, int is_post) {
    if (!is_post) { respond_json_err(fd, 405, "不支持的请求方法"); return; }
    sb_t out; sb_init(&out);
    int pid = read_pid_file("fakecloud_srv.pid");
    if (pid_alive_fakecloud(pid)) {
        kill(pid, SIGTERM);
        for (int i = 0; i < 20; i++) { usleep(100 * 1000); if (!pid_alive_fakecloud(pid)) break; }
        if (pid_alive_fakecloud(pid)) kill(pid, SIGKILL);
        sb_addf(&out, "[控制台] 已停止主服务进程 %d\n", pid);
    } else sb_adds(&out, "[控制台] 主服务未在运行\n");
    int wp = read_pid_file("fakecloud_dns_watch.pid");
    if (wp > 0 && pid_alive_fakecloud(wp)) {
        kill(wp, SIGTERM);
        for (int i = 0; i < 20; i++) { usleep(50 * 1000); if (kill(wp, 0) != 0) break; }
        if (kill(wp, 0) == 0) kill(wp, SIGKILL);
        sb_adds(&out, "[控制台] 已停止 dnsmasq 注入守护\n");
    }
    int hosts_was = hosts_mounted();
    if (hosts_was) {
        sb_t o2; sb_init(&o2);
        char *av[] = { "umount", "/etc/hosts", NULL };
        int rc = run_capture(av, 5000, &o2);
        if (rc == 0) sb_adds(&out, "[控制台] 已卸载 /etc/hosts 挂载\n");
        else sb_addf(&out, "[控制台] 卸载 /etc/hosts 挂载失败（rc=%d）%s\n", rc, o2.p ? o2.p : "");
        sb_free(&o2);
    } else sb_adds(&out, "[控制台] /etc/hosts 未被 fakecloud 挂载\n");
    if (ca_dir_mounted()) {
        sb_t o2; sb_init(&o2);
        char *av[] = { "umount", "/etc/ssl/certs", NULL };
        int rc = run_capture(av, 5000, &o2);
        if (rc == 0) sb_adds(&out, "[控制台] 已卸载系统 CA 目录挂载\n");
        else sb_addf(&out, "[控制台] 卸载系统 CA 目录挂载失败（rc=%d）%s\n", rc, o2.p ? o2.p : "");
        sb_free(&o2);
    } else if (ca_file_mounted()) {
        sb_t o2; sb_init(&o2);
        char *av[] = { "umount", "/etc/ssl/certs/ca-certificates.crt", NULL };
        int rc = run_capture(av, 5000, &o2);
        if (rc == 0) sb_adds(&out, "[控制台] 已卸载系统 CA 文件挂载\n");
        else sb_addf(&out, "[控制台] 卸载系统 CA 文件挂载失败（rc=%d）%s\n", rc, o2.p ? o2.p : "");
        sb_free(&o2);
    } else sb_adds(&out, "[控制台] 系统 CA 未被 fakecloud 挂载\n");
    {
        sb_t o3; sb_init(&o3);
        char *av3[] = { "/bin/sh", (char *)cfg_start, "--dns-restore", NULL };
        int rc3 = run_capture(av3, 5000, &o3);
        if (o3.p && *o3.p) sb_adds(&out, o3.p);
        else if (rc3 != 0) sb_addf(&out, "[控制台] 恢复车机 DNS 解析失败（rc=%d）\n", rc3);
        sb_free(&o3);
    }
    if (!var_exec()) {
        char *av[] = { "mount", "-o", "remount,noexec,nosuid,nodev", "/var", NULL };
        run_prog(av);
    }
    int rp = read_pid_file("fakecloud_ui_relay.pid");
    if (rp > 0) sb_addf(&out, "[控制台] 已保留 Chromium 转发中继 pid %d\n", rp);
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
    } else respond_json_err(fd, 405, "不支持的请求方法");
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
    if (!is_post) { respond_json_err(fd, 405, "不支持的请求方法"); return; }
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
    if (fetch_update_url(m.url, tmpTar, 180) != 0) {
        char msg[512]; snprintf(msg, sizeof(msg), "下载失败：%s（已尝试直连和镜像）", m.url);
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
    const char *reqs[] = { "fakecloud", "fakecloud_ui", "fakecloud_start.sh", "webapp/tesla.fakecloud/webapp.json" };
    for (int i = 0; i < 4; i++) {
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
    const char *exes[3] = { "fakecloud", "fakecloud_ui", "fakecloud_start.sh" };
    for (int i = 0; i < 3; i++) {
        char fp[1200]; snprintf(fp, sizeof(fp), "%s/%s", cfg_base, exes[i]);
        chmod(fp, 0755);
    }
    {
        char old_srv[1200]; snprintf(old_srv, sizeof(old_srv), "%s/fakecloud_srv", cfg_base);
        unlink(old_srv);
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
        handle_start(fd, is_post, !strcmp(req.path, "/api/restart"));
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

static int ui_main(int argc, char **argv) {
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

/* ---------------- unified entry ---------------- */
int main(int argc, char **argv) {
    const char *base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    if (strstr(base, "fakecloud_ui") != NULL)
        return ui_main(argc, argv);
    if (argc > 1 && (strcmp(argv[1], "ui") == 0 || strcmp(argv[1], "--ui") == 0))
        return ui_main(argc - 1, argv + 1);
    return server_main(argc, argv);
}
