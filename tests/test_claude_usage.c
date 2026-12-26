// Unit tests for src/claude-usage.c: JSON, HTTP body, history and projection.
// The source is included directly so its static functions are reachable.
#define main claude_usage_main
#include "../src/claude-usage.c"
#undef main
#include "check.h"

#define T0 1797111000L              // a reset time, 21:30 UTC

static const char *first(const char *p) {   // the string value at p
    static char b[64];
    b[0] = 0;
    if (p) sscanf(p, "\"%63[^\"]", b);
    return b;
}

static void test_json(void) {
    const char *j = " {\"mcp\": {\"a}\\\"\": [1, {\"tok\": \"wrong\"}], \"tok\": \"wrong\"},"
                    " \"n\": null, \"oauth\" : {\"x\": -1.5e3, \"tok\": \"right\"}}";
    CHECK_STR(first(get(get(j, "oauth"), "tok")), "right");
    CHECK(get(j, "tok") == NULL);           // only this level
    CHECK(get(j, "n") == NULL);
    CHECK(get(get(j, "missing"), "tok") == NULL);
    CHECK(get("[1]", "tok") == NULL);
    CHECK(get("{\"a\": {\"b\": 1", "c") == NULL);   // cut off
    CHECK(skip("{\"a\": \"}") == NULL);
    CHECK(skip("\"a\\") == NULL);
    CHECK_STR(skip("{\"a\": [\"]\", {}]} rest"), " rest");
}

static void test_timestamp(void) {
    CHECK_EQ(timestamp("\"2026-12-26T22:00:00.123456+00:00\""), 1798322400);
    CHECK_EQ(timestamp("\"2026-12-26T21:59:59.9+00:00\""), 1798322400);
    CHECK_EQ(timestamp("\"2026-12-26T22:00:00Z\""), 1798322400);
    CHECK_EQ(timestamp("\"2026-12-26T22:00:00+01:00\""), -1);
    CHECK_EQ(timestamp("\"soon\""), -1);
    CHECK_EQ(timestamp("17"), -1);
}

static void test_limit(void) {
    const char *j = "{\"five_hour\": {\"utilization\": 3.0, \"utilization_precise\": 2.6,"
                    " \"resets_at\": \"2026-12-26T22:00:00+00:00\"},"
                    " \"seven_day\": {\"utilization\": 9.0, \"utilization_precise\": 8.8,"
                    " \"resets_at\": null}, \"opus\": null, \"bad\": {\"utilization\": \"x\"},"
                    " \"neg\": {\"utilization\": -1}, \"odd\": {\"utilization\": 1, \"resets_at\": \"x\"}}";
    Limit l;
    CHECK_EQ(limit(j, "five_hour", &l), 1);
    CHECK_STR(l.text, "2.6");
    CHECK_EQ(l.reset, 1798322400);
    CHECK_EQ(limit(j, "seven_day", &l), 1);
    CHECK_STR(l.text, "9.0");
    CHECK_EQ(l.reset, 0);                   // no window running
    CHECK_EQ(limit(j, "opus", &l), 0);
    CHECK_EQ(limit(j, "bad", &l), -1);
    CHECK_EQ(limit(j, "neg", &l), -1);
    CHECK_EQ(limit(j, "odd", &l), -1);
}

static const char *parsed(const char *resp, int *status) {
    static char b[256];
    snprintf(b, sizeof b, "%s", resp);
    return body(b, status);
}

static void test_body(void) {
    int st;
    CHECK_STR(parsed("HTTP/1.1 200 OK\r\nX: y\r\n\r\n{\"a\": 1}", &st), "{\"a\": 1}");
    CHECK_STR(parsed("HTTP/1.1 200 OK\r\ntransfer-encoding: chunked\r\n\r\n"
                     "4\r\n{\"a\"\r\n5;x=y\r\n: 12}\r\n0\r\n\r\n", &st), "{\"a\": 12}");
    CHECK(parsed("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n4\r\n{\"a\"\r\n", &st) == NULL);
    CHECK(parsed("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\n{}", &st) == NULL);
    CHECK(parsed("HTTP/1.1 200 OK\r\n\r\n{\"a\": 1", &st) == NULL);
    CHECK(parsed("HTTP/1.1 429 Too Many Requests\r\n\r\n{}", &st) == NULL);
    CHECK_EQ(st, 429);
    CHECK(parsed("", &st) == NULL);
}

static const char *render(int five, double used, long reset, long now, const char *hist) {
    Limit l = {used, reset, ""};
    olen = 0;
    out[0] = 0;
    if (five) five_hour(&l, now, hist); else week(&l, now, hist);
    return out;
}

#define G(color, pie) "<span foreground='" color "'>" pie "</span> "
#define GREEN "#a6e3a1"

static void test_week(void) {
    char h[256];
    long start = T0 - WEEK;
    CHECK_STR(render(0, 40, 0, T0, ""), G(GREEN, "◑") "40%");
    CHECK_STR(render(0, 1, T0, start + 1800, ""), G(GREEN, "○") "1%");
    CHECK_STR(render(0, 1, T0, start + 7200, ""),
              G(GREEN, "○") "1% → 84%?");
    CHECK_STR(render(0, 30, T0, start + WEEK / 2, ""), G(GREEN, "◔") "30% → 60%");
    CHECK_STR(render(0, 86, T0, start + WEEK / 2, ""),
              G(RED, "◕") "86% → <span foreground='" RED "'>172%</span>");
    // at the start the median of past weeks decides; the second is no full week
    snprintf(h, sizeof h, "%ld 50 %ld\n%ld 5 %ld\n%ld 70.5 %ld\n",
             start - WEEK - 60, start - WEEK, start - DAY, start, start - 2 * WEEK - 60, start - 2 * WEEK);
    CHECK_STR(render(0, 0, T0, start + 1, h), G(GREEN, "○") "0% → 60%");
}

static void test_five_hour(void) {
    char h[512];
    long start = T0 - WIN5;
    CHECK_STR(render(1, 0, 0, T0, ""), G(GREEN, "○") "0%");
    CHECK_STR(render(1, 5, T0, start + 599, ""), G(GREEN, "○") "5%");
    // one reading, no history: the window's average, marked as a guess
    snprintf(h, sizeof h, "%ld 5 %ld\n", start + 1800, T0);
    CHECK_STR(render(1, 5, T0, start + 1800, h), G(GREEN, "○") "5% → 50%?");
    // the window start counts as 0 %: a straight line gives the same slope
    snprintf(h, sizeof h, "%ld 2.5 %ld\n%ld 5 %ld\n", start + 900, T0, start + 1800, T0);
    CHECK_STR(render(1, 5, T0, start + 1800, h), G(GREEN, "○") "5% → 50%?");
    // flat for longer than the look-back: stays where it is
    snprintf(h, sizeof h, "%ld 20 %ld\n%ld 20 %ld\n%ld 20 %ld\n",
             start + 7200, T0, start + 9000, T0, start + 9900, T0);
    CHECK_STR(render(1, 20, T0, start + 9900, h), G(GREEN, "◔") "20% → 20%");
    // past windows pull the projection down early on
    snprintf(h, sizeof h, "%ld 10 %ld\n%ld 5 %ld\n", start - 60, start, start + 1200, T0);
    CHECK_STR(render(1, 5, T0, start + 1200, h), G(GREEN, "○") "5% → 53%");
    // full before the reset: the time of day instead of a percentage
    snprintf(h, sizeof h, "%ld 50 %ld\n", start + 6000, T0);
    CHECK_STR(render(1, 50, T0, start + 6000, h),
              G(GREEN, "◑") "50% → <span foreground='" RED "'>19:50</span>");
    CHECK_STR(render(1, 100, T0, start + 6000, h), G(RED, "●") "100%");
    // rounds to 100 % without ever getting there
    snprintf(h, sizeof h, "%ld 99.6 %ld\n%ld 99.6 %ld\n", start + 9000, T0, start + 9900, T0);
    CHECK_STR(render(1, 99.6, T0, start + 9900, h),
              G(RED, "●") "100% → <span foreground='" RED "'>21:30</span>");
}

static void test_rows(void) {
    int n;
    Row *r = rows("10 1.5 100\nbroken\n20 nan 100\n30 2 100\n99 3 100\n40 4 100", 50, &n);
    CHECK_EQ(n, 2);                         // no garbage, future or half lines
    CHECK_EQ(r[1].t, 30);
    free(r);
}

static const char *content(const char *name) {
    static char b[256];
    int fd = open(name, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
    if (fd >= 0) close(fd);
    b[n > 0 ? n : 0] = 0;
    return b;
}

static const char *recorded(const char *name, const Limit *l, long now) {
    static char b[256];
    char *r = record(name, l, now, 1000);
    snprintf(b, sizeof b, "%s", r);
    free(r);
    return b;
}

static void test_record(void) {
    char dir[] = "/tmp/claude-usage-test-XXXXXX";
    if (!mkdtemp(dir)) die("mkdtemp: %m");
    char *deep = path("%s/a/b", dir), *f = path("%s/h.tsv", deep);
    mkdirs(deep);
    mkdirs(deep);                           // existing is fine
    Limit l = {1.5, 900, "1.5"};
    CHECK_STR(recorded(f, &l, 100), "100 1.5 900\n");
    CHECK_STR(recorded(f, &l, 1200), "1200 1.5 900\n");
    CHECK_STR(content(f), "100 1.5 900\n1200 1.5 900\n");   // within the day of grace
    CHECK_STR(recorded(f, &l, 101 + DAY + 1000), "87501 1.5 900\n");
    CHECK_STR(content(f), "87501 1.5 900\n");
    unlink(f);
    free(f);
    rmdir(deep);
    *strrchr(deep, '/') = 0;
    rmdir(deep);
    free(deep);
    rmdir(dir);
}

int main(void) {
    setenv("TZ", "UTC", 1);
    test_json();
    test_timestamp();
    test_limit();
    test_body();
    test_week();
    test_five_hour();
    test_rows();
    test_record();
    return report("claude-usage");
}
