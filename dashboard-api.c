/*
 * dashboard-api -- a tiny container-status API.
 *
 * Drop-in replacement for a Node.js (Express + dockerode) micro-service
 * that exposes exactly one route:
 *
 *     GET /api/containers
 *
 * It queries the Docker Engine API over the local unix socket
 * (GET /containers/json?all=1) and returns a trimmed JSON array:
 *
 *     [{"Id": ..., "Names": [...], "Status": ..., "Ports": [...],
 *       "Host": "<label>"}, ...]
 *
 * On any Docker-side failure it answers 500 {"error": "..."}.
 * Unknown routes get the same 404 page shape Express produces.
 *
 * Configuration is via environment variables only:
 *     PORT           listen port            (default 3010)
 *     DOCKER_SOCKET  docker unix socket     (default /var/run/docker.sock)
 *     HOST_LABEL     value of "Host" field  (default "local")
 *     WORKERS        pre-forked workers     (default 4)
 *
 * No dependencies beyond libc. Build: see Makefile.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* growable byte buffer                                                */

struct buf {
    char *data;
    size_t len;
    size_t cap;
};

static void buf_init(struct buf *b) { b->data = NULL; b->len = 0; b->cap = 0; }

static int buf_reserve(struct buf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return 0;
    size_t ncap = b->cap ? b->cap : 4096;
    while (ncap < b->len + extra + 1) ncap *= 2;
    char *nd = realloc(b->data, ncap);
    if (!nd) return -1;
    b->data = nd;
    b->cap = ncap;
    return 0;
}

static int buf_addn(struct buf *b, const char *s, size_t n) {
    if (buf_reserve(b, n) != 0) return -1;
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return 0;
}

static int buf_adds(struct buf *b, const char *s) { return buf_addn(b, s, strlen(s)); }

static int buf_addf(struct buf *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return -1;
    if ((size_t)n < sizeof tmp) return buf_addn(b, tmp, (size_t)n);
    char *big = malloc((size_t)n + 1);
    if (!big) return -1;
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    int rc = buf_addn(b, big, (size_t)n);
    free(big);
    return rc;
}

static void buf_free(struct buf *b) { free(b->data); buf_init(b); }

/* ------------------------------------------------------------------ */
/* config                                                              */

static int cfg_port = 3010;
static const char *cfg_socket = "/var/run/docker.sock";
static const char *cfg_label = "local";

static void load_config(void) {
    const char *p = getenv("PORT");
    if (p && *p) {
        int v = atoi(p);
        if (v > 0 && v < 65536) cfg_port = v;
    }
    const char *s = getenv("DOCKER_SOCKET");
    if (s && *s) cfg_socket = s;
    const char *h = getenv("HOST_LABEL");
    if (h && *h) cfg_label = h;
}

/* ------------------------------------------------------------------ */
/* minimal JSON scanning (span based; input is Docker's JSON output)   */

struct span { const char *ptr; size_t len; };

static const char *skip_ws(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

/* p points at the opening quote of a JSON string; returns pointer just
 * past the closing quote, or NULL if malformed. */
static const char *scan_string(const char *p, const char *end) {
    if (p >= end || *p != '"') return NULL;
    p++;
    while (p < end) {
        if (*p == '\\') { p += 2; continue; }
        if (*p == '"') return p + 1;
        p++;
    }
    return NULL;
}

/* p points at the start of any JSON value; returns pointer just past it. */
static const char *scan_value(const char *p, const char *end) {
    p = skip_ws(p, end);
    if (p >= end) return NULL;
    if (*p == '"') return scan_string(p, end);
    if (*p == '{' || *p == '[') {
        char open = *p, close = (*p == '{') ? '}' : ']';
        int depth = 0;
        while (p < end) {
            if (*p == '"') {
                p = scan_string(p, end);
                if (!p) return NULL;
                continue;
            }
            if (*p == open) depth++;
            else if (*p == close) {
                depth--;
                if (depth == 0) return p + 1;
            }
            p++;
        }
        return NULL;
    }
    /* literal: number / true / false / null */
    while (p < end && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    return p;
}

/* Compare a raw JSON string token (including its quotes) with a plain
 * key name. Keys of interest are plain ASCII without escapes. */
static bool key_equals(struct span tok, const char *name) {
    size_t nl = strlen(name);
    if (tok.len != nl + 2) return false;
    return memcmp(tok.ptr + 1, name, nl) == 0;
}

/* Extract the depth-1 fields of one container object. Any field not
 * found stays with len == SIZE_MAX (treated as absent, mirroring how
 * JSON.stringify drops undefined values). */
struct cfields {
    struct span id, names, status, ports;
};

/* Scan one container object starting at '{'; capture its depth-1
 * fields and return a pointer just past the matching '}', or NULL if
 * malformed. Single pass: keys and values are scanned exactly once. */
static const char *extract_fields(const char *obj, const char *end, struct cfields *f) {
    f->id.len = f->names.len = f->status.len = f->ports.len = SIZE_MAX;
    const char *p = skip_ws(obj, end);
    if (p >= end || *p != '{') return NULL;
    p++;
    while (1) {
        p = skip_ws(p, end);
        if (p >= end) return NULL;
        if (*p == '}') return p + 1;
        if (*p == ',') { p++; continue; }
        if (*p != '"') return NULL;
        const char *kend = scan_string(p, end);
        if (!kend) return NULL;
        struct span key = { p, (size_t)(kend - p) };
        p = skip_ws(kend, end);
        if (p >= end || *p != ':') return NULL;
        p = skip_ws(p + 1, end);
        const char *vend = scan_value(p, end);
        if (!vend) return NULL;
        struct span val = { p, (size_t)(vend - p) };
        if (key_equals(key, "Id") && f->id.len == SIZE_MAX) f->id = val;
        else if (key_equals(key, "Names") && f->names.len == SIZE_MAX) f->names = val;
        else if (key_equals(key, "Status") && f->status.len == SIZE_MAX) f->status = val;
        else if (key_equals(key, "Ports") && f->ports.len == SIZE_MAX) f->ports = val;
        p = vend;
    }
}

static int buf_add_escaped(struct buf *b, const char *s) {
    if (buf_adds(b, "\"") != 0) return -1;
    for (const char *p = s; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            char t[2] = { '\\', (char)c };
            if (buf_addn(b, t, 2) != 0) return -1;
        } else if (c < 0x20) {
            if (buf_addf(b, "\\u%04x", c) != 0) return -1;
        } else {
            if (buf_addn(b, (const char *)p, 1) != 0) return -1;
        }
    }
    return buf_adds(b, "\"");
}

/* Transform Docker's /containers/json body into the API's output. */
static int transform(const char *body, size_t blen, struct buf *out) {
    const char *p = body, *end = body + blen;
    p = skip_ws(p, end);
    if (p >= end || *p != '[') return -1;
    p++;
    if (buf_adds(out, "[") != 0) return -1;
    bool first = true;
    while (1) {
        p = skip_ws(p, end);
        if (p >= end) return -1;
        if (*p == ']') { p++; break; }
        if (*p == ',') { p++; continue; }
        struct cfields f;
        bool is_obj = (*p == '{');
        const char *vend;
        if (is_obj) {
            vend = extract_fields(p, end, &f);
            if (!vend) return -1;
        } else {
            vend = scan_value(p, end);
            if (!vend) return -1;
            f.id.len = f.names.len = f.status.len = f.ports.len = SIZE_MAX;
        }
        if (!first && buf_adds(out, ",") != 0) return -1;
        first = false;
        if (buf_adds(out, "{") != 0) return -1;
        bool wrote = false;
        if (is_obj) {
            const struct { const char *name; struct span v; } items[4] = {
                { "Id", f.id }, { "Names", f.names },
                { "Status", f.status }, { "Ports", f.ports }
            };
            for (int i = 0; i < 4; i++) {
                if (items[i].v.len == SIZE_MAX) continue;
                if (wrote && buf_adds(out, ",") != 0) return -1;
                if (buf_addf(out, "\"%s\":", items[i].name) != 0) return -1;
                if (buf_addn(out, items[i].v.ptr, items[i].v.len) != 0) return -1;
                wrote = true;
            }
        }
        if (wrote && buf_adds(out, ",") != 0) return -1;
        if (buf_adds(out, "\"Host\":") != 0) return -1;
        if (buf_add_escaped(out, cfg_label) != 0) return -1;
        if (buf_adds(out, "}") != 0) return -1;
        p = vend;
    }
    return buf_adds(out, "]");
}

/* ------------------------------------------------------------------ */
/* docker query over the unix socket                                   */

/* Fetch the body of GET /containers/json?all=1. Returns 0 on success,
 * -1 on failure with errbuf filled. */
static int docker_fetch(struct buf *body, char *errbuf, size_t errcap) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { snprintf(errbuf, errcap, "socket: %s", strerror(errno)); return -1; }
    struct timeval tv = { 10, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    struct sockaddr_un un;
    memset(&un, 0, sizeof un);
    un.sun_family = AF_UNIX;
    if (strlen(cfg_socket) >= sizeof un.sun_path) {
        snprintf(errbuf, errcap, "socket path too long");
        close(fd);
        return -1;
    }
    strcpy(un.sun_path, cfg_socket);
    if (connect(fd, (struct sockaddr *)&un, sizeof un) != 0) {
        snprintf(errbuf, errcap, "connect %s: %s", cfg_socket, strerror(errno));
        close(fd);
        return -1;
    }
    static const char req[] =
        "GET /containers/json?all=1 HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "User-Agent: dashboard-api\r\n"
        "Connection: close\r\n\r\n";
    if (send(fd, req, sizeof req - 1, 0) < 0) {
        snprintf(errbuf, errcap, "send: %s", strerror(errno));
        close(fd);
        return -1;
    }
    struct buf raw;
    buf_init(&raw);
    char chunk[16384];
    ssize_t n;
    bool ok = true;
    while ((n = recv(fd, chunk, sizeof chunk, 0)) > 0) {
        if (raw.len + (size_t)n > (64u << 20)) { ok = false; break; }
        if (buf_addn(&raw, chunk, (size_t)n) != 0) { ok = false; break; }
    }
    close(fd);
    if (!ok || !raw.data) {
        snprintf(errbuf, errcap, "reading docker response failed");
        buf_free(&raw);
        return -1;
    }
    /* split headers / body */
    char *hdr_end = strstr(raw.data, "\r\n\r\n");
    if (!hdr_end) {
        snprintf(errbuf, errcap, "malformed docker response");
        buf_free(&raw);
        return -1;
    }
    int status = 0;
    sscanf(raw.data, "HTTP/%*s %d", &status);
    const char *bdyp = hdr_end + 4;
    size_t rawbody_len = raw.len - (size_t)(bdyp - raw.data);
    /* header lookups (case-insensitive enough for docker's casing) */
    bool chunked = false;
    long content_length = -1;
    {
        size_t hlen = (size_t)(hdr_end - raw.data);
        char *hbuf = malloc(hlen + 1);
        if (hbuf) {
            for (size_t i = 0; i < hlen; i++)
                hbuf[i] = (char)tolower((unsigned char)raw.data[i]);
            hbuf[hlen] = '\0';
            const char *te = strstr(hbuf, "transfer-encoding:");
            if (te) {
                const char *eol = strstr(te, "\r\n");
                const char *ck = strstr(te, "chunked");
                if (ck && (!eol || ck < eol)) chunked = true;
            }
            const char *cl = strstr(hbuf, "content-length:");
            if (cl) content_length = strtol(cl + 15, NULL, 10);
            free(hbuf);
        }
    }
    if (status != 200) {
        snprintf(errbuf, errcap, "docker returned status %d", status);
        buf_free(&raw);
        return -1;
    }
    if (chunked) {
        const char *p = bdyp, *end = bdyp + rawbody_len;
        while (p < end) {
            char *nl = NULL;
            long sz = strtol(p, &nl, 16);
            if (!nl || *nl != '\r' || sz < 0) break;
            p = nl + 2;
            if (sz == 0) break;
            if (p + sz > end) { sz = end - p; }
            if (buf_addn(body, p, (size_t)sz) != 0) break;
            p += sz + 2; /* chunk + CRLF */
        }
    } else {
        size_t take = rawbody_len;
        if (content_length >= 0 && (size_t)content_length < take)
            take = (size_t)content_length;
        buf_addn(body, bdyp, take);
    }
    buf_free(&raw);
    if (body->len == 0) {
        snprintf(errbuf, errcap, "empty docker response");
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* HTTP responses                                                      */

static void send_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n <= 0) return;
        off += (size_t)n;
    }
}

static void respond(int fd, int status, const char *ctype,
                    const char *body, size_t blen, bool head_only) {
    const char *reason = status == 200 ? "OK" : status == 404 ? "Not Found"
                         : status == 500 ? "Internal Server Error" : "Error";
    char hdr[512];
    int hl = snprintf(hdr, sizeof hdr,
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      status, reason, ctype, blen);
    send_all(fd, hdr, (size_t)hl);
    if (!head_only) send_all(fd, body, blen);
}

static void respond_json_error(int fd, const char *msg) {
    struct buf b;
    buf_init(&b);
    buf_adds(&b, "{\"error\":");
    buf_add_escaped(&b, msg);
    buf_adds(&b, "}");
    respond(fd, 500, "application/json; charset=utf-8", b.data, b.len, false);
    buf_free(&b);
}

static void respond_404(int fd, const char *method, const char *path) {
    /* Mirror Express's default finalhandler page. */
    struct buf b;
    buf_init(&b);
    buf_adds(&b, "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n"
                 "<meta charset=\"utf-8\">\n<title>Error</title>\n</head>\n"
                 "<body>\n<pre>Cannot ");
    buf_adds(&b, method);
    buf_adds(&b, " ");
    /* minimal HTML escaping for the path */
    for (const char *p = path; *p; p++) {
        if (*p == '&') buf_adds(&b, "&amp;");
        else if (*p == '<') buf_adds(&b, "&lt;");
        else if (*p == '>') buf_adds(&b, "&gt;");
        else if (*p == '"') buf_adds(&b, "&quot;");
        else buf_addn(&b, p, 1);
    }
    buf_adds(&b, "</pre>\n</body>\n</html>\n");
    respond(fd, 404, "text/html; charset=utf-8", b.data, b.len, false);
    buf_free(&b);
}

/* ------------------------------------------------------------------ */
/* connection handling                                                 */

static void handle_conn(int fd) {
    struct timeval tv = { 5, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char req[16384];
    size_t used = 0;
    while (used < sizeof req - 1) {
        ssize_t n = recv(fd, req + used, sizeof req - 1 - used, 0);
        if (n <= 0) return;
        used += (size_t)n;
        req[used] = '\0';
        if (strstr(req, "\r\n\r\n")) break;
    }
    if (used == 0) return;
    char method[16] = {0}, path[4096] = {0};
    if (sscanf(req, "%15s %4095s", method, path) != 2) return;
    /* strip query string for route matching, like Express */
    char *q = strchr(path, '?');
    if (q) *q = '\0';

    bool is_get = strcmp(method, "GET") == 0;
    bool is_head = strcmp(method, "HEAD") == 0;
    if ((is_get || is_head) && strcmp(path, "/api/containers") == 0) {
        struct buf rawbody, out;
        buf_init(&rawbody);
        buf_init(&out);
        char errbuf[256] = {0};
        if (docker_fetch(&rawbody, errbuf, sizeof errbuf) != 0) {
            respond_json_error(fd, errbuf);
        } else if (transform(rawbody.data, rawbody.len, &out) != 0) {
            respond_json_error(fd, "failed to parse docker response");
        } else {
            respond(fd, 200, "application/json; charset=utf-8",
                    out.data, out.len, is_head);
        }
        buf_free(&rawbody);
        buf_free(&out);
        return;
    }
    respond_404(fd, method, path);
}

/* ------------------------------------------------------------------ */
/* main: a small pre-forked worker pool. Workers persist across
 * requests (no per-request fork cost); each loops on accept(). If a
 * worker dies, the parent respawns it. A stuck Docker call can only
 * block its own worker, mirroring the original's async behavior.     */

static int cfg_workers = 4;
static int listen_fd = -1;

static void worker_loop(void) {
    for (;;) {
        int cfd = accept(listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            struct timespec ts = { 0, 100 * 1000 * 1000 };
            nanosleep(&ts, NULL);
            continue;
        }
        handle_conn(cfd);
        close(cfd);
    }
}

static pid_t spawn_worker(void) {
    pid_t pid = fork();
    if (pid == 0) {
        worker_loop();
        _exit(0);
    }
    return pid;
}

int main(void) {
    load_config();
    const char *w = getenv("WORKERS");
    if (w && *w) {
        int v = atoi(w);
        if (v >= 1 && v <= 64) cfg_workers = v;
    }
    signal(SIGPIPE, SIG_IGN);

    int lfd = socket(AF_INET6, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int v6only = 0;
    setsockopt(lfd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof v6only);
    struct sockaddr_in6 addr;
    memset(&addr, 0, sizeof addr);
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_any;
    addr.sin6_port = htons((uint16_t)cfg_port);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        /* fall back to IPv4-only */
        close(lfd);
        lfd = socket(AF_INET, SOCK_STREAM, 0);
        if (lfd < 0) { perror("socket"); return 1; }
        setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a4;
        memset(&a4, 0, sizeof a4);
        a4.sin_family = AF_INET;
        a4.sin_addr.s_addr = INADDR_ANY;
        a4.sin_port = htons((uint16_t)cfg_port);
        if (bind(lfd, (struct sockaddr *)&a4, sizeof a4) != 0) {
            perror("bind");
            return 1;
        }
    }
    if (listen(lfd, 64) != 0) { perror("listen"); return 1; }
    listen_fd = lfd;
    fprintf(stderr, "API listening on http://localhost:%d\n", cfg_port);
    fflush(stderr);

    int alive = 0;
    while (alive < cfg_workers) {
        if (spawn_worker() > 0) alive++;
        else { fprintf(stderr, "fork failed\n"); return 1; }
    }
    /* parent: supervise and respawn */
    for (;;) {
        int status;
        pid_t pid = wait(&status);
        if (pid > 0) {
            spawn_worker();
        } else {
            struct timespec ts = { 0, 100 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    }
    return 0;
}
