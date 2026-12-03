#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "app.h"

void log_msg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[%ld] ", (long)time(NULL));
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    fflush(stderr);
    va_end(ap);
}

/* Callers must NOT hold G.lock. */
void set_status(const char *fmt, ...)
{
    char buf[sizeof G.status];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&G.lock);
    memcpy(G.status, buf, sizeof buf);
    pthread_mutex_unlock(&G.lock);
    log_msg("%s", buf);
}

char *xstrdup(const char *s)
{
    char *p = strdup(s ? s : "");
    if (!p)
        abort();
    return p;
}

void copy_str(char *dst, size_t n, const char *src)
{
    snprintf(dst, n, "%s", src ? src : "");
}

void replace_str(char **dst, const char *src)
{
    char *p = xstrdup(src);
    free(*dst);
    *dst = p;
}

/* FNV-1a over two strings */
void make_uid(char out[UID_LEN], const char *a, const char *b)
{
    uint64_t h = 1469598103934665603ULL;
    const char *parts[2] = {a, b};
    for (int i = 0; i < 2; i++) {
        for (const unsigned char *p = (const unsigned char *)parts[i]; *p; p++)
            h = (h ^ *p) * 1099511628211ULL;
        h = (h ^ '\n') * 1099511628211ULL;
    }
    snprintf(out, UID_LEN, "%016llx", (unsigned long long)h);
}

/* Strip the query string and MinusPod's "-vN" version suffix, so an episode
 * still matches after MinusPod re-cuts it or rotates its feed key. */
void url_normalize(const char *url, char *out, size_t n)
{
    copy_str(out, n, url);
    char *q = strpbrk(out, "?#");
    if (q)
        *q = 0;
    char *dot = strrchr(out, '.');
    if (!dot || strchr(dot, '/'))
        return;
    char *p = dot;
    while (p > out && isdigit((unsigned char)p[-1]))
        p--;
    if (p < dot && p - out >= 2 && p[-1] == 'v' && p[-2] == '-')
        memmove(p - 2, dot, strlen(dot) + 1);
}

time_t now_server(void) { return time(NULL) + G.clock_offset; }

time_t utc_epoch(int y, int mo, int d, int h, int mi, int s)
{
    y -= mo <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = era * 146097 + (long)doe - 719468;
    return (time_t)(days * 86400LL + h * 3600 + mi * 60 + s);
}

static int zone_offset(const char *z)
{
    while (*z == ' ')
        z++;
    if (*z == '+' || *z == '-') {
        int sign = *z == '-' ? -1 : 1, h = 0, m = 0;
        if (sscanf(z + 1, "%2d:%2d", &h, &m) < 2)
            sscanf(z + 1, "%2d%2d", &h, &m);
        return sign * (h * 3600 + m * 60);
    }
    static const struct { const char *n; int h; } zones[] = {
        {"EST", -5}, {"EDT", -4}, {"CST", -6}, {"CDT", -5},
        {"MST", -7}, {"MDT", -6}, {"PST", -8}, {"PDT", -7}};
    for (unsigned i = 0; i < sizeof zones / sizeof *zones; i++)
        if (!strncasecmp(z, zones[i].n, 3))
            return zones[i].h * 3600;
    return 0;
}

/* RFC 822 (RSS) or ISO 8601 (gpodder). Returns 0 if unparseable. */
time_t parse_date(const char *s)
{
    static const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    int y, mo, d, h = 0, mi = 0, sec = 0, used = 0;
    if (!s)
        return 0;
    while (isspace((unsigned char)*s))
        s++;
    if (sscanf(s, "%4d-%2d-%2d%n", &y, &mo, &d, &used) == 3 && y > 1900) {
        const char *p = s + used;
        if (*p == 'T' || *p == ' ') {
            p++;
            int u = 0;
            if (sscanf(p, "%2d:%2d:%2d%n", &h, &mi, &sec, &u) == 3)
                p += u;
            if (*p == '.')
                for (p++; isdigit((unsigned char)*p); p++)
                    ;
        }
        return utc_epoch(y, mo, d, h, mi, sec) - zone_offset(p);
    }
    const char *comma = strchr(s, ',');
    if (comma)
        s = comma + 1;
    char mon[4] = "";
    if (sscanf(s, " %d %3s %d %d:%d%n", &d, mon, &y, &h, &mi, &used) < 5)
        return 0;
    const char *p = s + used;
    int u = 0;
    if (sscanf(p, ":%d%n", &sec, &u) == 1)
        p += u;
    const char *m = strstr(months, mon);
    if (!m || strlen(mon) != 3)
        return 0;
    mo = (int)(m - months) / 3 + 1;
    if (y < 100)
        y += 2000;
    return utc_epoch(y, mo, d, h, mi, sec) - zone_offset(p);
}

void format_iso(time_t t, char *out, size_t n)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, n, "%Y-%m-%dT%H:%M:%S", &tm);
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = 0;
    return s;
}

void config_load(void)
{
    Config *c = &G.cfg;
    memset(c, 0, sizeof *c);
    copy_str(c->server, sizeof c->server, "https://gpodder.net");
    copy_str(c->device, sizeof c->device, "miyoo-mini-plus");
    c->skip_back = 10;
    c->skip_forward = 30;
    c->max_episodes = 100;
    c->sync_minutes = 15;
    c->auto_play_next = 1;
    c->verify_tls = 1;
    c->screen_off_mhz = 600;

    char path[600], line[600];
    snprintf(path, sizeof path, "%s/config.ini", G.root);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        if (!strncmp(s, "\xef\xbb\xbf", 3)) /* Notepad BOM */
            s += 3;
        s = trim(s);
        char *eq = strchr(s, '=');
        if (*s == '#' || *s == ';' || !eq)
            continue;
        *eq = 0;
        char *k = trim(s), *v = trim(eq + 1);
#define STR(name) else if (!strcmp(k, #name)) copy_str(c->name, sizeof c->name, v)
#define INT(name) else if (!strcmp(k, #name) && *v) c->name = atoi(v)
        if (0) {}
        STR(server); STR(username); STR(password); STR(device); STR(feed_filter);
        INT(skip_back); INT(skip_forward); INT(max_episodes); INT(sync_minutes);
        INT(auto_play_next); INT(auto_delete_played); INT(verify_tls); INT(rotate);
        INT(screen_off_mhz);
#undef STR
#undef INT
    }
    fclose(f);
    size_t n = strlen(c->server);
    while (n && c->server[n - 1] == '/')
        c->server[--n] = 0;
    if (!strstr(c->server, "://")) {
        char tmp[sizeof c->server];
        snprintf(tmp, sizeof tmp, "https://%.240s", c->server);
        copy_str(c->server, sizeof c->server, tmp);
    }
    if (c->max_episodes < 5)
        c->max_episodes = 5;
}
