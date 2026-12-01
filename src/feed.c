/* Small RSS 2.0 reader: just what a podcast player needs. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "app.h"

#define DESC_MAX 1500

static size_t put_utf8(char *o, unsigned long c)
{
    if (c < 0x80) { o[0] = c; return 1; }
    if (c < 0x800) { o[0] = 0xc0 | (c >> 6); o[1] = 0x80 | (c & 63); return 2; }
    if (c < 0x10000) {
        o[0] = 0xe0 | (c >> 12); o[1] = 0x80 | ((c >> 6) & 63); o[2] = 0x80 | (c & 63);
        return 3;
    }
    if (c > 0x10ffff) return 0;
    o[0] = 0xf0 | (c >> 18); o[1] = 0x80 | ((c >> 12) & 63);
    o[2] = 0x80 | ((c >> 6) & 63); o[3] = 0x80 | (c & 63);
    return 4;
}

/* Decode entities in place (output is never longer than input). */
static void decode_entities(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '&') {
            char *semi = memchr(s, ';', strnlen(s, 12));
            if (semi) {
                unsigned long c = 0;
                if (s[1] == '#')
                    c = (s[2] == 'x' || s[2] == 'X') ? strtoul(s + 3, NULL, 16) : strtoul(s + 2, NULL, 10);
                else if (!strncmp(s, "&amp;", 5)) c = '&';
                else if (!strncmp(s, "&lt;", 4)) c = '<';
                else if (!strncmp(s, "&gt;", 4)) c = '>';
                else if (!strncmp(s, "&quot;", 6)) c = '"';
                else if (!strncmp(s, "&apos;", 6)) c = '\'';
                else if (!strncmp(s, "&nbsp;", 6)) c = ' ';
                if (c) {
                    o += put_utf8(o, c);
                    s = semi + 1;
                    continue;
                }
            }
        }
        *o++ = *s++;
    }
    *o = 0;
}

/* Strip HTML tags and collapse whitespace; keeps paragraph breaks as spaces. */
static void plain_text(char *s)
{
    char *o = s, *start = s;
    int tag = 0, space = 1;
    for (; *s; s++) {
        if (*s == '<' && (isalpha((unsigned char)s[1]) || s[1] == '/' || s[1] == '!')) tag = 1;
        else if (tag) { if (*s == '>') { tag = 0; if (!space) { *o++ = ' '; space = 1; } } }
        else if (isspace((unsigned char)*s)) { if (!space) { *o++ = ' '; space = 1; } }
        else { *o++ = *s; space = 0; }
    }
    while (o > start && o[-1] == ' ') o--;
    *o = 0;
}

static void truncate_utf8(char *s, size_t max)
{
    if (strlen(s) <= max) return;
    while (max && ((unsigned char)s[max] & 0xc0) == 0x80) max--;
    s[max] = 0;
}

/* Find the next "<name" tag in [p,end), skipping CDATA and comments. */
static const char *find_tag(const char *p, const char *end, const char *name)
{
    size_t n = strlen(name);
    while (p < end && (p = memchr(p, '<', end - p))) {
        if (!strncmp(p, "<![CDATA[", 9)) {
            p = strstr(p + 9, "]]>");
            if (!p) return NULL;
        } else if (!strncmp(p, "<!--", 4)) {
            p = strstr(p + 4, "-->");
            if (!p) return NULL;
        } else if ((size_t)(end - p) > n + 1 && !strncmp(p + 1, name, n) &&
                   (isspace((unsigned char)p[n + 1]) || p[n + 1] == '>' || p[n + 1] == '/')) {
            return p;
        }
        p++;
    }
    return NULL;
}

/* End of the start tag (points at '>'), respecting quoted attributes. */
static const char *tag_end(const char *p, const char *end)
{
    char q = 0;
    for (; p < end; p++) {
        if (q) { if (*p == q) q = 0; }
        else if (*p == '"' || *p == '\'') q = *p;
        else if (*p == '>') return p;
    }
    return NULL;
}

/* Text content of the first <name> element, malloc'd; NULL if absent. */
static char *element_text(const char *p, const char *end, const char *name)
{
    p = find_tag(p, end, name);
    if (!p) return NULL;
    const char *gt = tag_end(p, end);
    if (!gt || gt[-1] == '/') return NULL;
    const char *s = gt + 1, *q = s;
    char *out = malloc(end - s + 1), *o = out;
    size_t nl = strlen(name);
    while (q < end) {
        if (!strncmp(q, "<![CDATA[", 9)) {
            const char *c = strstr(q + 9, "]]>");
            if (!c || c > end) break;
            memcpy(o, q + 9, c - q - 9);
            o += c - q - 9;
            q = c + 3;
            continue;
        }
        if (q[0] == '<' && q[1] == '/' && !strncmp(q + 2, name, nl)) break;
        /* decode entities for each non-CDATA run */
        const char *r = q + 1;
        while (r < end && *r != '<') r++;
        char *seg = o;
        memcpy(o, q, r - q);
        o[r - q] = 0;
        decode_entities(seg);
        o = seg + strlen(seg);
        q = r;
    }
    *o = 0;
    char *a = out;
    while (isspace((unsigned char)*a)) a++;
    while (o > a && isspace((unsigned char)o[-1])) *--o = 0;
    memmove(out, a, strlen(a) + 1);
    return out;
}

static char *attribute(const char *tag, const char *end, const char *name)
{
    const char *gt = tag_end(tag, end);
    size_t n = strlen(name);
    if (!gt) return NULL;
    for (const char *p = tag + 1; p + n < gt; p++) {
        if (isspace((unsigned char)p[-1]) && !strncmp(p, name, n)) {
            const char *q = p + n;
            while (isspace((unsigned char)*q)) q++;
            if (*q++ != '=') continue;
            while (isspace((unsigned char)*q)) q++;
            char quote = *q++;
            if (quote != '"' && quote != '\'') continue;
            const char *e = memchr(q, quote, gt - q);
            if (!e) return NULL;
            char *v = strndup(q, e - q);
            decode_entities(v);
            return v;
        }
    }
    return NULL;
}

static int parse_duration(const char *s)
{
    if (!s) return 0;
    double a = 0, b = 0, c = 0;
    int n = sscanf(s, "%lf:%lf:%lf", &a, &b, &c);
    double t = n == 3 ? a * 3600 + b * 60 + c : n == 2 ? a * 60 + b : n == 1 ? a : 0;
    return t > 0 && t < 1e6 ? (int)t : 0;
}

static int by_date(const void *a, const void *b)
{
    const Episode *x = *(Episode *const *)a, *y = *(Episode *const *)b;
    return x->pub < y->pub ? 1 : x->pub > y->pub ? -1 : 0;
}

/* Merge a freshly downloaded feed into f (caller holds G.lock).
 * Returns the number of audio items, or -1 if this is not an RSS feed. */
int feed_parse(Feed *f, const char *xml)
{
    const char *end = xml + strlen(xml);
    const char *channel = find_tag(xml, end, "channel");
    if (!channel) return -1;
    const char *first = find_tag(channel, end, "item");
    char *title = element_text(channel, first ? first : end, "title");
    if (title && *title) replace_str(&f->title, title);
    free(title);

    for (int i = 0; i < f->n; i++) f->eps[i]->seen = false;
    int count = 0;
    for (const char *p = first; p;) {
        const char *close = p;
        /* locate </item> outside CDATA */
        while ((close = strchr(close, '<'))) {
            if (!strncmp(close, "<![CDATA[", 9)) {
                close = strstr(close + 9, "]]>");
                if (!close) break;
            } else if (!strncmp(close, "</item>", 7)) break;
            close++;
        }
        if (!close) break;
        const char *enc = find_tag(p, close, "enclosure");
        char *url = enc ? attribute(enc, close, "url") : NULL;
        if (url && (!strncasecmp(url, "http://", 7) || !strncasecmp(url, "https://", 8))) {
            char *guid = element_text(p, close, "guid");
            char norm[URL_LEN], uid[UID_LEN];
            url_normalize(url, norm, sizeof norm);
            make_uid(uid, f->url, guid && *guid ? guid : norm);

            Episode *e = NULL;
            for (int i = 0; i < f->n && !e; i++)
                if (!strcmp(f->eps[i]->uid, uid)) e = f->eps[i];
            /* guid scheme changed upstream: match by audio file instead */
            for (int i = 0; i < f->n && !e; i++) {
                char other[URL_LEN];
                url_normalize(f->eps[i]->url, other, sizeof other);
                if (!f->eps[i]->seen && !strcmp(other, norm)) e = f->eps[i];
            }
            /* past the limit, only refresh episodes in the Archive */
            if (count >= G.cfg.max_episodes && !(e && e->fav)) {
                free(guid);
                free(url);
                p = find_tag(close + 7, end, "item");
                continue;
            }
            if (!e) {
                e = feed_add_episode(f);
                copy_str(e->uid, sizeof e->uid, uid);
            }
            if (!e->seen) {
                e->seen = true;
                count++;
                char *t = element_text(p, close, "title");
                char *d = element_text(p, close, "description");
                if (!d) d = element_text(p, close, "itunes:summary");
                char *date = element_text(p, close, "pubDate");
                char *dur = element_text(p, close, "itunes:duration");
                if (t) { plain_text(t); decode_entities(t); }
                if (d) { plain_text(d); decode_entities(d); truncate_utf8(d, DESC_MAX); }
                replace_str(&e->title, t && *t ? t : "(untitled)");
                replace_str(&e->desc, d);
                replace_str(&e->url, url);
                replace_str(&e->guid, guid);
                e->pub = parse_date(date);
                if (parse_duration(dur)) e->duration = parse_duration(dur);
                free(t); free(d); free(date); free(dur);
            }
            free(guid);
        }
        free(url);
        p = find_tag(close + 7, end, "item");
    }

    /* Drop episodes gone from the feed unless the user still has them. */
    int k = 0;
    for (int i = 0; i < f->n; i++) {
        Episode *e = f->eps[i];
        if (!e->seen && e->dl == DL_NONE && !e->fav_ts && strcmp(e->uid, G.last_uid))
            episode_free(e);
        else f->eps[k++] = e;
    }
    f->n = k;
    if (f->n) qsort(f->eps, f->n, sizeof *f->eps, by_date);
    return count;
}
