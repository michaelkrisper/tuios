// claude-usage: Claude limits for the swaybar, run every 5 min by
// claude-usage.timer.
//
// Asks the account-wide usage endpoint (so usage on other machines counts too),
// logs every reading and writes $XDG_RUNTIME_DIR/claude-bar/limits as Pango:
// the 5-hour window (percent and projected percent at its reset) if the plan
// has one, else the weekly gauge, percent, and the projected percent at the
// weekly reset. The weekly value is logged either way.
// The token is the one Claude Code keeps fresh; it is never refreshed here,
// because refresh tokens rotate and that would log Claude Code out. Expired
// token -> no update, the bar keeps the last value.
//
// Projection: used + rate * time left. The rate blends this week's pace
// (used / elapsed) with the history prior (median final usage of past logged
// weeks / 7 days); this week's weight is elapsed / (elapsed + 1 day), so on the
// first day, when the daily rhythm still dominates the pace, the prior carries
// it. Without logged weeks the pace alone is used from 1 h on, marked "?" below
// one day.
// The 5-hour projection (from 10 min into the window on) blends two rates: the
// live slope, a weighted least-squares fit over the last 45 min of this
// window's readings (half-life 15 min; window start counts as 0 %), and the
// prior, the median average rate of past logged windows. The live weight is its
// covered time (up to 45 min), the prior's starts at 20 min and fades to 0 at
// 45 min. Without logged windows the live slope alone is used, marked "?" below
// 1 h. A projection of 100 % or more shows the time the window fills up instead.
//
// Talks TLS through OpenSSL directly. CPU per run, nearly all of it the
// handshake: 11 ms; 18 ms with the CA bundle instead of the hashed directory,
// 22 ms through libcurl, 48 ms as the shell script with curl, jq and awk that
// this replaces.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define HOST "api.anthropic.com"
#define DAY 86400L
#define WEEK (7 * DAY)
#define WIN5 (5 * 3600L)
#define LOOK 2700L                  // live slope: how far back it looks
#define HALFLIFE 900.
#define RED "#f38ba8"

__attribute__((noreturn, format(printf, 1, 2)))
static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fputs("claude-usage: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

// ---- JSON: just enough to walk to a key; input is NUL-terminated ----

static const char *ws(const char *p) { return p + strspn(p, " \t\r\n"); }

// p at the opening quote -> behind the closing one
static const char *str_end(const char *p) {
    for (p++; *p && *p != '"'; p++)
        if (*p == '\\' && !*++p) return NULL;
    return *p ? p + 1 : NULL;
}

// p at a value -> behind it; NULL if the text ends first
static const char *skip(const char *p) {
    if (*p == '"') return str_end(p);
    if (*p != '{' && *p != '[') {
        size_t n = strcspn(p, ",]} \t\r\n");
        return n ? p + n : NULL;
    }
    int depth = 0;
    do {
        if (*p == '"') {
            if (!(p = str_end(p))) return NULL;
            continue;
        }
        if (!*p) return NULL;
        if (*p == '{' || *p == '[') depth++;
        if (*p == '}' || *p == ']') depth--;
        p++;
    } while (depth);
    return p;
}

// value of key in the object at p; NULL if there is none or it is null
static const char *get(const char *p, const char *key) {
    size_t n = strlen(key);
    if (!p || *(p = ws(p)) != '{') return NULL;
    p = ws(p + 1);
    while (*p == '"') {
        const char *k = p + 1;
        if (!(p = str_end(p))) return NULL;
        int hit = (size_t)(p - 1 - k) == n && !memcmp(k, key, n);
        if (*(p = ws(p)) != ':') return NULL;
        p = ws(p + 1);
        if (hit) return strncmp(p, "null", 4) ? p : NULL;
        if (!(p = skip(p)) || *(p = ws(p)) != ',') return NULL;
        p = ws(p + 1);
    }
    return NULL;
}

// "2026-12-26T22:00:00.123456+00:00", rounded to the minute because the API
// jitters by fractions of a second; -1 if malformed
static long timestamp(const char *p) {
    struct tm t = {0};
    int n = 0;
    if (sscanf(p, "\"%4d-%2d-%2dT%2d:%2d:%2d%n", &t.tm_year, &t.tm_mon, &t.tm_mday,
               &t.tm_hour, &t.tm_min, &t.tm_sec, &n) != 6) return -1;
    p += n;
    if (*p == '.') p += 1 + strspn(p + 1, "0123456789");
    if (strncmp(p, "+00:00\"", 7) && strncmp(p, "Z\"", 2)) return -1;
    t.tm_year -= 1900;
    t.tm_mon--;
    return (timegm(&t) + 30) / 60 * 60;
}

typedef struct {
    double used;                    // percent
    long reset;                     // 0: no window running
    char text[24];                  // used as the API wrote it, for the log
} Limit;

// 1: read, 0: the plan has no such limit, -1: malformed
static int limit(const char *json, const char *key, Limit *l) {
    // only the short window needs decimals; the weekly log always had the plain value
    const char *o = get(json, key), *r,
               *u = strcmp(key, "five_hour") ? NULL : get(o, "utilization_precise");
    if (!u && !(u = get(o, "utilization"))) return 0;
    size_t n = strspn(u, "0123456789.eE+-");
    if (!n || n >= sizeof l->text) return -1;
    memcpy(l->text, u, n);
    l->text[n] = 0;
    l->used = strtod(l->text, NULL);
    if (!(l->used >= 0 && l->used < 10000)) return -1;
    l->reset = (r = get(o, "resets_at")) ? timestamp(r) : 0;
    return l->reset < 0 ? -1 : 1;
}

// ---- history: lines "time percent reset" ----

typedef struct { long t; double used; long reset; } Row;

static Row *rows(const char *s, long now, int *n) {
    int cap = 1;
    for (const char *p = s; (p = strchr(p, '\n')); p++) cap++;
    Row *r = malloc((size_t)cap * sizeof *r);
    if (!r) die("kein Speicher");
    *n = 0;
    for (; *s; s += strcspn(s, "\n"), s += *s == '\n') {
        char *e;
        Row x;
        x.t = strtol(s, &e, 10);
        x.used = strtod(e, &e);
        x.reset = strtol(e, &e, 10);
        if (*e == '\n' && x.t <= now && x.used >= 0 && x.used < 10000) r[(*n)++] = x;
    }
    return r;
}

static int by_value(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// Median final usage of the windows before the current one, counting only those
// whose last reading is at most gap seconds before their reset; -1 without any.
static double prior(const Row *r, int n, long reset, long gap) {
    Row *w = malloc((size_t)(n + 1) * sizeof *w);
    double *v = malloc((size_t)(n + 1) * sizeof *v), m = -1;
    if (!w || !v) die("kein Speicher");
    int windows = 0, k = 0;
    for (int i = 0; i < n; i++) {
        if (r[i].reset >= reset) continue;
        int j = windows;            // nearly always the newest one
        while (j > 0 && w[j - 1].reset != r[i].reset) j--;
        if (!j) j = ++windows;
        w[j - 1] = r[i];
    }
    for (int i = 0; i < windows; i++)
        if (w[i].reset - w[i].t <= gap) v[k++] = w[i].used;
    if (k) {
        qsort(v, (size_t)k, sizeof *v, by_value);
        m = k % 2 ? v[k / 2] : (v[k / 2 - 1] + v[k / 2]) / 2;
    }
    free(w);
    free(v);
    return m;
}

// ---- rendering ----

static char out[512];
static size_t olen;

__attribute__((format(printf, 1, 2)))
static void put(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out + olen, sizeof out - olen, fmt, ap);
    va_end(ap);
    olen += (size_t)n < sizeof out - olen ? (size_t)n : sizeof out - olen - 1;
}

static void gauge(double used) {
    static const char *const pie[] = {"○", "◔", "◑", "◕", "●"};
    int n = (int)(used + .5), p = n > 100 ? 100 : n;
    put("<span foreground='%s'>%s</span> %d%%",
        p >= 85 ? RED : p >= 60 ? "#f9e2af" : "#a6e3a1", pie[(int)(p / 25. + .5)], n);
}

static void arrow(double proj, const char *mark) {
    put(proj >= 100 ? " → <span foreground='" RED "'>%.0f%%</span>%s" : " → %.0f%%%s", proj, mark);
}

static void week(const Limit *l, long now, const char *hist) {
    gauge(l->used);
    double e = (double)(now - (l->reset - WEEK)), left = (double)(l->reset - now), rate;
    if (!l->reset || e <= 0 || left <= 0) return;
    int n;
    Row *r = rows(hist, now, &n);
    double p = prior(r, n, l->reset, 6 * 3600);
    free(r);
    if (p >= 0) {
        double w = e / (e + DAY);
        rate = w * l->used / e + (1 - w) * p / WEEK;
    } else if (e >= 3600) {
        rate = l->used / e;
    } else {
        return;
    }
    arrow(floor(l->used + rate * left + .5), p < 0 && e < DAY ? "?" : "");
}

// %/s over the last LOOK seconds, or the window's average if they cover too little
static double slope(const Row *r, int n, const Limit *l, long now) {
    long start = l->reset - WIN5, first = 0, last = 0;
    double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    int k = 0;
    for (int i = -1; i < n; i++) {  // -1: the window start at 0 %
        Row p = i < 0 ? (Row){start, 0, l->reset} : r[i];
        if (p.reset != l->reset || p.t < now - LOOK) continue;
        double x = (double)(p.t - now), w = exp2(x / HALFLIFE);
        if (!k++) first = p.t;
        last = p.t;
        sw += w; sx += w * x; sy += w * p.used; sxx += w * x * x; sxy += w * x * p.used;
    }
    double d = sw * sxx - sx * sx;
    double v = last - first >= 300 && d > 0 ? (sw * sxy - sx * sy) / d
                                            : l->used / (double)(now - start);
    return v > 0 ? v : 0;
}

static void five_hour(const Limit *l, long now, const char *hist) {
    gauge(l->used);
    long e = now - (l->reset - WIN5), left = l->reset - now;
    if (!l->reset || e < 600 || left <= 0) return;
    int n;
    Row *r = rows(hist, now, &n);
    double p = prior(r, n, l->reset, 1800), rate = slope(r, n, l, now);
    free(r);
    if (p >= 0 && e < LOOK) {
        double wp = 1200 * (1 - (double)e / LOOK);
        rate = ((double)e * rate + wp * p / WIN5) / ((double)e + wp);
    }
    const char *mark = p < 0 && e < 3600 ? "?" : "";
    double proj = floor(l->used + rate * (double)left + .5);
    if (proj < 100) {
        arrow(proj, mark);
    } else if (l->used < 100) {
        // 99.5 % and up rounds to 100 without filling up: show the reset then
        double eta = l->used + rate * (double)left > 100 ? (100 - l->used) / rate : (double)left;
        time_t full = now + (long)eta;
        struct tm t;
        char hm[8];
        strftime(hm, sizeof hm, "%H:%M", localtime_r(&full, &t));
        put(" → <span foreground='" RED "'>%s</span>%s", hm, mark);
    }
}

// ---- files ----

__attribute__((format(printf, 1, 2)))
static char *path(const char *fmt, ...) {
    va_list ap;
    char *s;
    va_start(ap, fmt);
    if (vasprintf(&s, fmt, ap) < 0) die("kein Speicher");
    va_end(ap);
    return s;
}

static void mkdirs(char *p) {
    for (char *s = p + 1; (s = strchr(s, '/')); *s++ = '/') {
        *s = 0;
        mkdir(p, 0777);
    }
    if (mkdir(p, 0777) && errno != EEXIST) die("%s: %m", p);
}

// whole file plus room for extra bytes and the NUL
static char *slurp(int fd, const char *name, size_t extra, size_t *len) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) die("%s: %m", name);
    char *b = malloc((size_t)st.st_size + extra + 1);
    if (!b) die("kein Speicher");
    ssize_t n;
    for (*len = 0; *len < (size_t)st.st_size; *len += (size_t)n)
        if ((n = read(fd, b + *len, (size_t)st.st_size - *len)) <= 0) break;
    b[*len] = 0;
    return b;
}

static void replace(const char *name, const char *s, size_t n) {
    char *tmp = path("%s.tmp", name);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0 || write(fd, s, n) != (ssize_t)n || close(fd) || rename(tmp, name))
        die("%s: %m", tmp);
    free(tmp);
}

// Appends a reading and returns the readings of the last keep seconds. Older
// ones leave the file once a day, not on every run: that rewrites all of it.
static char *record(const char *name, const Limit *l, long now, long keep) {
    char line[80];
    size_t len, n = (size_t)snprintf(line, sizeof line, "%ld %s %ld\n", now, l->text, l->reset);
    int fd = open(name, O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    char *b = slurp(fd, name, n, &len);
    if (write(fd, line, n) != (ssize_t)n) die("%s: %m", name);
    close(fd);
    memcpy(b + len, line, n + 1);
    len += n;
    long oldest = strtol(b, NULL, 10);
    const char *s = b;
    while (strtol(s, NULL, 10) < now - keep) s = strchr(s, '\n') + 1;
    len -= (size_t)(s - b);
    if (oldest < now - keep - DAY) replace(name, s, len);
    return memmove(b, s, len + 1);
}

// ---- HTTPS ----

// undoes chunked transfer coding in place; NULL if malformed or cut off
static char *dechunk(char *b) {
    char *in = b, *o = b, *end = b + strlen(b), *e;
    for (;;) {
        unsigned long n = strtoul(in, &e, 16);
        if (e == in || !(in = strstr(e, "\r\n"))) return NULL;
        in += 2;
        if (!n) break;
        if (n > (size_t)(end - in)) return NULL;
        memmove(o, in, n);
        o += n;
        in += n;
        if (strncmp(in, "\r\n", 2)) return NULL;
        in += 2;
    }
    *o = 0;
    return b;
}

// body of a complete 200 response holding a JSON object; else NULL and *status
static char *body(char *resp, int *status) {
    *status = 0;
    char *b = strstr(resp, "\r\n\r\n");
    if (sscanf(resp, "HTTP/1.%*1d %3d", status) != 1 || *status != 200 || !b) return NULL;
    b[2] = 0;
    int chunked = strcasestr(resp, "\r\nTransfer-Encoding: chunked\r\n") != NULL;
    b += 4;
    if (chunked && !(b = dechunk(b))) return NULL;
    b += strspn(b, " \t\r\n");
    return *b == '{' && skip(b) ? b : NULL;
}

static int dial(void) {
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM}, *list;
    int err = getaddrinfo(HOST, "443", &hints, &list), fd = -1;
    if (err) die("%s: %s", HOST, gai_strerror(err));
    struct timeval tv = {.tv_sec = 5};  // per address, so a dead IPv6 route is survivable
    for (struct addrinfo *a = list; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        if (!connect(fd, a->ai_addr, a->ai_addrlen)) break;
        close(fd);
        fd = -1;
    }
    if (fd < 0) die("%s: %m", HOST);
    freeaddrinfo(list);
    return fd;
}

static void tls_die(const char *what, SSL *s) {
    long v = s ? SSL_get_verify_result(s) : X509_V_OK;
    unsigned long e = ERR_get_error();
    die("%s: %s", what, v != X509_V_OK ? X509_verify_cert_error_string(v)
                      : e ? ERR_reason_error_string(e) : "Verbindung abgebrochen");
}

static char *fetch(const char *token, size_t tokenlen) {
    static char resp[65536];
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    // The hashed directory instead of the bundle: opens the one CA it needs
    // instead of parsing all of them.
    if (!ctx || !SSL_CTX_set_default_verify_dir(ctx) ||
        !SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION)) tls_die("TLS", NULL);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    SSL *s = SSL_new(ctx);
    // not SSL_set1_host: deprecated since OpenSSL 4.0
    if (!s || !SSL_set_tlsext_host_name(s, HOST) ||
        !X509_VERIFY_PARAM_set1_host(SSL_get0_param(s), HOST, 0) ||
        !SSL_set_fd(s, dial()) || SSL_connect(s) != 1) tls_die("TLS", s);
    char *req = path("GET /api/oauth/usage HTTP/1.1\r\nHost: " HOST "\r\n"
                     "User-Agent: claude-usage\r\nAccept: application/json\r\n"
                     "Authorization: Bearer %.*s\r\nanthropic-beta: oauth-2025-04-20\r\n"
                     "Connection: close\r\n\r\n", (int)tokenlen, token);
    if (SSL_write(s, req, (int)strlen(req)) <= 0) tls_die("Anfrage", s);
    int n, len = 0, status;
    while (len < (int)sizeof resp - 1 && (n = SSL_read(s, resp + len, (int)sizeof resp - 1 - len)) > 0)
        len += n;
    resp[len] = 0;
    char *b = body(resp, &status);
    if (!b) die("unbrauchbare Antwort (HTTP %d, %d Bytes)", status, len);
    return b;
}

int main(void) {
    const char *home = getenv("HOME"), *run = getenv("XDG_RUNTIME_DIR"),
               *xstate = getenv("XDG_STATE_HOME");
    if (!home || !run) die("HOME oder XDG_RUNTIME_DIR fehlt");
    char *state = xstate && *xstate ? path("%s/claude-usage", xstate)
                                    : path("%s/.local/state/claude-usage", home);
    char *bar = path("%s/claude-bar", run);
    mkdirs(state);
    mkdirs(bar);

    alarm(20);                      // covers the whole network part, DNS included
    char *cred = path("%s/.claude/.credentials.json", home);
    size_t len;
    int fd = open(cred, O_RDONLY | O_CLOEXEC);
    const char *tok = get(get(slurp(fd, cred, 0, &len), "claudeAiOauth"), "accessToken");
    close(fd);
    // printable ASCII without escapes, so it can go into a header as it is
    size_t n = 0;
    if (tok && *tok == '"')
        for (tok++; tok[n] > ' ' && tok[n] < 127 && tok[n] != '"' && tok[n] != '\\'; n++);
    if (!n || tok[n] != '"') die("kein Token in %s", cred);
    const char *json = fetch(tok, n);
    alarm(0);

    Limit wk, h5;
    int has5 = limit(json, "five_hour", &h5);
    if (limit(json, "seven_day", &wk) != 1 || has5 < 0) die("unerwartete Antwort der API");

    long now = time(NULL);
    const char *hist = "", *hist5 = "";
    if (wk.reset) hist = record(path("%s/history.tsv", state), &wk, now, 10 * WEEK);
    if (has5 && h5.reset) hist5 = record(path("%s/five_hour.tsv", state), &h5, now, 2 * WEEK);

    put("<b>");
    if (has5) five_hour(&h5, now, hist5); else week(&wk, now, hist);
    put("</b>\n");
    replace(path("%s/limits", bar), out, olen);
    _exit(0);                       // skips OpenSSL's teardown
}
