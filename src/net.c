/* HTTP (libcurl) and the background download worker. */
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "app.h"

#define BODY_MAX (24 * 1024 * 1024)
#define MIN_FREE (100LL * 1024 * 1024)

static char ca_path[600];

void net_init(void)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
    snprintf(ca_path, sizeof ca_path, "%s/cacert.pem", G.root);
    if (access(ca_path, R_OK) != 0)
        ca_path[0] = 0;
}

static CURL *new_handle(const char *url)
{
    CURL *c = curl_easy_init();
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
    curl_easy_setopt(c, CURLOPT_USERAGENT, "MiyooPodcasts/1.0");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    if (ca_path[0])
        curl_easy_setopt(c, CURLOPT_CAINFO, ca_path);
    if (!G.cfg.verify_tls) {
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    return c;
}

typedef struct { char *p; size_t n; } Buf;

static size_t collect(char *data, size_t s, size_t n, void *ud)
{
    Buf *b = ud;
    size_t len = s * n;
    if (G.quit == 2 || b->n + len > BODY_MAX)
        return 0;
    char *p = realloc(b->p, b->n + len + 1);
    if (!p)
        return 0;
    b->p = p;
    memcpy(p + b->n, data, len);
    b->n += len;
    p[b->n] = 0;
    return len;
}

static int quitting(void *ud, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)ud; (void)a; (void)b; (void)c; (void)d;
    return G.quit == 2;
}

/* Learn the real time from the server: the Mini Plus has no clock battery. */
static size_t date_header(char *data, size_t s, size_t n, void *ud)
{
    size_t len = s * n;
    (void)ud;
    if (len > 6 && len < 100 && !strncasecmp(data, "Date:", 5)) {
        char v[100];
        memcpy(v, data + 5, len - 5);
        v[len - 5] = 0;
        time_t t = parse_date(v);
        if (t > 1700000000) {
            pthread_mutex_lock(&G.lock);
            long off = (long)(t - time(NULL));
            G.clock_offset = off > 5 || off < -5 ? off : 0;
            pthread_mutex_unlock(&G.lock);
        }
    }
    return len;
}

/* auth=true is only used for the sync server; it also sets the clock. */
Response http_request(const char *url, const char *post_json, bool auth, long timeout)
{
    Response r = {0};
    Buf b = {0};
    char err[CURL_ERROR_SIZE] = "";
    CURL *c = new_handle(url);
    struct curl_slist *hdr = NULL;
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, err);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, quitting);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    if (auth) {
        curl_easy_setopt(c, CURLOPT_HTTPAUTH, (long)CURLAUTH_BASIC);
        curl_easy_setopt(c, CURLOPT_USERNAME, G.cfg.username);
        curl_easy_setopt(c, CURLOPT_PASSWORD, G.cfg.password);
        curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, date_header);
    }
    if (post_json) {
        hdr = curl_slist_append(hdr, "Content-Type: application/json");
        hdr = curl_slist_append(hdr, "Expect:");
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, post_json);
    }
    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.code);
    if (rc != CURLE_OK) {
        copy_str(r.error, sizeof r.error, *err ? err : curl_easy_strerror(rc));
        r.code = 0;
    } else if (r.code >= 400) {
        snprintf(r.error, sizeof r.error, "HTTP %ld", r.code);
    }
    r.body = b.p ? b.p : xstrdup("");
    r.len = b.n;
    curl_slist_free_all(hdr);
    curl_easy_cleanup(c);
    return r;
}

void response_free(Response *r)
{
    free(r->body);
    r->body = NULL;
}

/* ---- downloads ---- */

static pthread_t dl_thread;
static char active_uid[UID_LEN], priority_uid[UID_LEN];
static volatile int abort_active;

typedef struct {
    CURL *c;
    FILE *f;
    long long offset, got, expected;
    long retry_after;
    bool checked, bad_type, disk_error;
} Transfer;

static size_t dl_header(char *data, size_t s, size_t n, void *ud)
{
    Transfer *t = ud;
    size_t len = s * n;
    if (len > 12 && !strncasecmp(data, "Retry-After:", 12))
        t->retry_after = strtol(data + 12, NULL, 10);
    return len;
}

static size_t dl_write(char *data, size_t s, size_t n, void *ud)
{
    Transfer *t = ud;
    size_t len = s * n;
    if (abort_active || G.quit)
        return 0;
    if (!t->checked) {
        long code = 0;
        char *type = NULL;
        curl_off_t cl = -1;
        curl_easy_getinfo(t->c, CURLINFO_RESPONSE_CODE, &code);
        if (code != 200 && code != 206)
            return len; /* error page: discard */
        curl_easy_getinfo(t->c, CURLINFO_CONTENT_TYPE, &type);
        if (type && !strncasecmp(type, "text/", 5)) {
            t->bad_type = true; /* login or captive-portal page */
            return 0;
        }
        if (code == 200 && t->offset) { /* server ignored the range */
            if (fflush(t->f) || ftruncate(fileno(t->f), 0)) {
                t->disk_error = true;
                return 0;
            }
            rewind(t->f);
            t->offset = 0;
        }
        curl_easy_getinfo(t->c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &cl);
        t->expected = cl >= 0 ? t->offset + cl : 0;
        t->checked = true;
    }
    /* flush per chunk so the player can read while we write */
    if (fwrite(data, 1, len, t->f) != len || fflush(t->f)) {
        t->disk_error = true;
        return 0;
    }
    t->got += len;
    pthread_mutex_lock(&G.lock);
    Episode *e = store_episode(active_uid, NULL);
    if (e) {
        e->have = t->offset + t->got;
        e->total = t->expected;
        e->note[0] = 0;
    }
    pthread_mutex_unlock(&G.lock);
    return len;
}

static int dl_progress(void *ud, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)ud; (void)a; (void)b; (void)c; (void)d;
    return abort_active || G.quit;
}

static long long free_space(void)
{
    struct statvfs v;
    if (statvfs(G.root, &v))
        return -1;
    return (long long)v.f_bavail * v.f_frsize;
}

static void run_download(const char *url, const char *part, const char *done)
{
    Transfer t = {0};
    struct stat st;
    char urlfile[720], saved[URL_LEN] = "";
    /* Resume only if the partial file came from this exact URL:
     * MinusPod changes the URL when it re-cuts an episode. */
    snprintf(urlfile, sizeof urlfile, "%s.url", part);
    FILE *u = fopen(urlfile, "r");
    if (u) {
        if (!fgets(saved, sizeof saved, u))
            saved[0] = 0;
        fclose(u);
    }
    if (stat(part, &st) == 0 && !strcmp(saved, url))
        t.offset = st.st_size;
    else
        unlink(part);
    u = fopen(urlfile, "w");
    if (u) {
        fputs(url, u);
        fclose(u);
    }

    long code = 0;
    CURLcode rc = CURLE_WRITE_ERROR;
    char err[CURL_ERROR_SIZE] = "";
    long long space = free_space();
    t.f = (space >= 0 && space < MIN_FREE) ? NULL : fopen(part, "ab");
    if (t.f) {
        t.c = new_handle(url);
        curl_easy_setopt(t.c, CURLOPT_WRITEFUNCTION, dl_write);
        curl_easy_setopt(t.c, CURLOPT_WRITEDATA, &t);
        curl_easy_setopt(t.c, CURLOPT_HEADERFUNCTION, dl_header);
        curl_easy_setopt(t.c, CURLOPT_HEADERDATA, &t);
        curl_easy_setopt(t.c, CURLOPT_XFERINFOFUNCTION, dl_progress);
        curl_easy_setopt(t.c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(t.c, CURLOPT_LOW_SPEED_LIMIT, 100L);
        curl_easy_setopt(t.c, CURLOPT_LOW_SPEED_TIME, 60L);
        curl_easy_setopt(t.c, CURLOPT_ERRORBUFFER, err);
        char range[32];
        if (t.offset) {
            snprintf(range, sizeof range, "%lld-", t.offset);
            curl_easy_setopt(t.c, CURLOPT_RANGE, range);
        }
        rc = curl_easy_perform(t.c);
        curl_easy_getinfo(t.c, CURLINFO_RESPONSE_CODE, &code);
        curl_easy_cleanup(t.c);
        if (fclose(t.f))
            t.disk_error = true;
    }

    bool complete = rc == CURLE_OK && (code == 200 || code == 206) && t.got > 0 &&
                    !t.disk_error && (!t.expected || t.offset + t.got >= t.expected);

    pthread_mutex_lock(&G.lock);
    Feed *f = NULL;
    Episode *e = store_episode(active_uid, &f);
    if (!e || e->dl != DL_ACTIVE) {
        /* cancelled or deleted while running */
        if (!e || e->dl == DL_NONE) {
            unlink(part);
            unlink(urlfile);
        }
    } else if (complete && rename(part, done) == 0) {
        unlink(urlfile);
        e->dl = DL_DONE;
        e->have = e->total = t.offset + t.got;
        e->note[0] = 0;
        queue_action(f, e, "download", 0);
    } else {
        e->dl = DL_QUEUED;
        int wait = 0;
        if (abort_active || G.quit) {
            wait = 0;
        } else if (!t.f || t.disk_error) {
            snprintf(e->note, sizeof e->note, "SD card full or not writable");
            e->dl = DL_NONE;
        } else if (code == 503 || code == 429) {
            /* MinusPod answers 503 while it is still removing ads */
            wait = t.retry_after > 0 && t.retry_after < 3600 ? (int)t.retry_after : 60;
            snprintf(e->note, sizeof e->note, "Server is preparing this episode");
        } else if (code == 416) {
            unlink(part);
            wait = 2;
            e->failures++;
        } else if (code >= 400 && code < 500) {
            snprintf(e->note, sizeof e->note, "Download refused (HTTP %ld)", code);
            e->dl = DL_NONE;
        } else {
            e->failures = t.got ? 1 : e->failures + 1;
            wait = 5 * e->failures;
            if (t.bad_type)
                snprintf(e->note, sizeof e->note, "Server sent a web page, not audio");
            else if (code >= 500)
                snprintf(e->note, sizeof e->note, "Server error (HTTP %ld)", code);
            else
                snprintf(e->note, sizeof e->note, "Network: %.80s", *err ? err : curl_easy_strerror(rc));
        }
        if (e->failures >= 6)
            e->dl = DL_NONE;
        e->retry_at = wait ? time(NULL) + wait : 0;
        if (*e->note)
            log_msg("download %s: %s", e->uid, e->note);
    }
    active_uid[0] = 0;
    G.dirty = 1;
    pthread_mutex_unlock(&G.lock);
}

static void *dl_main(void *arg)
{
    (void)arg;
    while (!G.quit) {
        char url[URL_LEN], part[700], done[700];
        bool have = false;
        pthread_mutex_lock(&G.lock);
        time_t now = time(NULL);
        Episode *pick = store_episode(priority_uid, NULL);
        if (pick && !(pick->dl == DL_QUEUED && pick->retry_at <= now))
            pick = NULL;
        for (int i = 0; i < G.nfeeds && !pick; i++)
            for (int j = 0; j < G.feeds[i]->n && !pick; j++) {
                Episode *e = G.feeds[i]->eps[j];
                if (e->dl == DL_QUEUED && e->retry_at <= now)
                    pick = e;
            }
        if (pick) {
            pick->dl = DL_ACTIVE;
            copy_str(active_uid, sizeof active_uid, pick->uid);
            copy_str(url, sizeof url, pick->url);
            episode_path(pick, true, part, sizeof part);
            episode_path(pick, false, done, sizeof done);
            abort_active = 0;
            have = true;
        }
        pthread_mutex_unlock(&G.lock);
        if (have)
            run_download(url, part, done);
        else
            usleep(300000);
    }
    return NULL;
}

void download_start_thread(void) { pthread_create(&dl_thread, NULL, dl_main, NULL); }
void download_join(void) { pthread_join(dl_thread, NULL); }

/* Caller holds G.lock. Move an episode to the front, pausing any other one. */
void download_prioritize(const char *uid)
{
    copy_str(priority_uid, sizeof priority_uid, uid);
    if (active_uid[0] && strcmp(active_uid, uid))
        abort_active = 1;
}

/* Caller holds G.lock. */
void download_cancel(const char *uid)
{
    if (!strcmp(active_uid, uid))
        abort_active = 1;
    Feed *f = NULL;
    Episode *e = store_episode(uid, &f);
    if (e && e->dl != DL_DONE) {
        char urlfile[720], part[700];
        episode_delete_file(f, e, false);
        episode_path(e, true, part, sizeof part);
        snprintf(urlfile, sizeof urlfile, "%s.url", part);
        unlink(urlfile);
    }
}
