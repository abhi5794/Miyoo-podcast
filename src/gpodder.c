/* gpodder.net API 2 client: subscriptions, feed refresh, episode actions. */
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "app.h"

static pthread_t thread;
static volatile int want_full, want_push, want_archive, busy;

/* Our key in the gpodder account settings; one list shared by all devices. */
#define ARCHIVE_KEY "miyoo_archive"

static void escape(const char *s, char *out, size_t n)
{
    char *e = curl_easy_escape(NULL, s, 0);
    copy_str(out, n, e);
    curl_free(e);
}

static void api_url(char *out, size_t n, const char *fmt_prefix, bool with_device, const char *suffix)
{
    char user[400], dev[200];
    escape(G.cfg.username, user, sizeof user);
    escape(G.cfg.device, dev, sizeof dev);
    if (with_device)
        snprintf(out, n, "%s%s%s/%s.json%s", G.cfg.server, fmt_prefix, user, dev, suffix);
    else
        snprintf(out, n, "%s%s%s.json%s", G.cfg.server, fmt_prefix, user, suffix);
}

static void describe(const Response *r, const char *what)
{
    if (r->code == 401)
        set_status("Sync: login rejected - check config.ini");
    else
        set_status("Sync: %s failed (%.90s)", what, *r->error ? r->error : "bad reply");
}

/* Upload queued actions. Returns false if the server did not accept them. */
static bool push_actions(long timeout)
{
    pthread_mutex_lock(&G.lock);
    int total = cJSON_GetArraySize(G.pending);
    int n = total > 100 ? 100 : total;
    cJSON *batch = cJSON_CreateArray();
    cJSON *a = G.pending->child;
    for (int i = 0; i < n; i++, a = a->next)
        cJSON_AddItemToArray(batch, cJSON_Duplicate(a, 1));
    pthread_mutex_unlock(&G.lock);
    if (!n) {
        cJSON_Delete(batch);
        return true;
    }
    char url[900];
    api_url(url, sizeof url, "/api/2/episodes/", false, "");
    char *body = cJSON_PrintUnformatted(batch);
    Response r = http_request(url, body, true, timeout);
    free(body);
    bool ok = r.code >= 200 && r.code < 300;
    if (r.code == 400) { /* a malformed batch would block the queue for good */
        log_msg("server rejected %d actions, dropping them: %.200s", n, r.body);
        ok = true;
    }
    if (ok) {
        /* delete exactly what was sent (the queue may have changed meanwhile) */
        pthread_mutex_lock(&G.lock);
        cJSON *sent;
        cJSON_ArrayForEach(sent, batch) {
            int i = 0;
            cJSON *q;
            cJSON_ArrayForEach(q, G.pending) {
                if (cJSON_Compare(q, sent, 1)) {
                    cJSON_DeleteItemFromArray(G.pending, i);
                    break;
                }
                i++;
            }
        }
        G.dirty = 1;
        bool more = cJSON_GetArraySize(G.pending) > 0;
        pthread_mutex_unlock(&G.lock);
        if (more && total > n)
            want_push = 1;
    } else {
        describe(&r, "upload");
    }
    response_free(&r);
    cJSON_Delete(batch);
    return ok;
}

/* Apply downloaded actions; the newest change wins. Caller holds G.lock. */
void sync_apply_actions(const cJSON *actions)
{
    const cJSON *a;
    cJSON_ArrayForEach(a, actions) {
        const char *kind = cJSON_GetStringValue(cJSON_GetObjectItem(a, "action"));
        const char *pod = cJSON_GetStringValue(cJSON_GetObjectItem(a, "podcast"));
        const char *ep = cJSON_GetStringValue(cJSON_GetObjectItem(a, "episode"));
        const char *guid = cJSON_GetStringValue(cJSON_GetObjectItem(a, "guid"));
        const cJSON *ts = cJSON_GetObjectItem(a, "timestamp");
        if (!kind || !ep)
            continue;
        bool play = !strcasecmp(kind, "play"), fresh = !strcasecmp(kind, "new");
        if (!play && !fresh)
            continue; /* downloads/deletes on other devices don't touch local files */
        Episode *e = store_match(pod ? pod : "", ep, guid);
        if (!e)
            continue;
        time_t when = cJSON_IsNumber(ts) ? (time_t)ts->valuedouble : parse_date(cJSON_GetStringValue(ts));
        if (when <= e->pos_ts)
            continue;
        if (fresh) {
            e->played = false;
            e->position = 0;
        } else {
            const cJSON *p = cJSON_GetObjectItem(a, "position");
            const cJSON *t = cJSON_GetObjectItem(a, "total");
            if (!cJSON_IsNumber(p) || p->valueint < 0)
                continue;
            int pos = p->valueint;
            int total = cJSON_IsNumber(t) && t->valueint > 0 ? t->valueint : e->duration;
            if (total > 0 && !e->duration)
                e->duration = total;
            bool done = total > 0 && (pos >= total - 30 || pos >= total * 0.98);
            if (done) {
                e->played = true;
                e->position = 0;
            } else {
                e->position = pos;
                if (pos > 0)
                    e->played = false;
            }
        }
        e->pos_ts = when;
        G.dirty = 1;
    }
}

static void add_url(cJSON *set, const cJSON *item)
{
    const char *u = cJSON_IsString(item) ? item->valuestring
                  : cJSON_GetStringValue(cJSON_GetObjectItem(item, "url"));
    if (!u || (strncasecmp(u, "http://", 7) && strncasecmp(u, "https://", 8)))
        return;
    if (*G.cfg.feed_filter && !strstr(u, G.cfg.feed_filter))
        return;
    cJSON *x;
    cJSON_ArrayForEach(x, set)
        if (!strcmp(x->valuestring, u))
            return;
    cJSON_AddItemToArray(set, cJSON_CreateString(u));
}

/* All subscriptions on the account; falls back to per-device lists for
 * servers without the account-wide endpoint. NULL on failure. */
static cJSON *fetch_subscriptions(void)
{
    char url[900];
    api_url(url, sizeof url, "/subscriptions/", false, "");
    Response r = http_request(url, NULL, true, 60);
    cJSON *j = r.code == 200 ? cJSON_Parse(r.body) : NULL;
    if (cJSON_IsArray(j)) {
        cJSON *set = cJSON_CreateArray(), *it;
        cJSON_ArrayForEach(it, j)
            add_url(set, it);
        cJSON_Delete(j);
        response_free(&r);
        return set;
    }
    cJSON_Delete(j);
    if (r.code != 404 && r.code != 405 && r.code != 501) {
        describe(&r, "subscription list");
        response_free(&r);
        return NULL;
    }
    response_free(&r);

    api_url(url, sizeof url, "/api/2/devices/", false, "");
    r = http_request(url, NULL, true, 60);
    j = r.code == 200 ? cJSON_Parse(r.body) : NULL;
    if (!cJSON_IsArray(j)) {
        describe(&r, "device list");
        cJSON_Delete(j);
        response_free(&r);
        return NULL;
    }
    response_free(&r);
    cJSON *set = cJSON_CreateArray(), *d;
    cJSON_ArrayForEach(d, j) {
        const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(d, "id"));
        if (!id)
            continue;
        char user[400], dev[300];
        escape(G.cfg.username, user, sizeof user);
        escape(id, dev, sizeof dev);
        snprintf(url, sizeof url, "%s/api/2/subscriptions/%s/%s.json?since=0", G.cfg.server, user, dev);
        r = http_request(url, NULL, true, 60);
        cJSON *c = r.code == 200 ? cJSON_Parse(r.body) : NULL, *it;
        if (!c) {
            describe(&r, "subscription list");
            response_free(&r);
            cJSON_Delete(set);
            cJSON_Delete(j);
            return NULL;
        }
        cJSON_ArrayForEach(it, cJSON_GetObjectItem(c, "add"))
            add_url(set, it);
        cJSON_Delete(c);
        response_free(&r);
    }
    cJSON_Delete(j);
    return set;
}

static void apply_subscriptions(const cJSON *set)
{
    pthread_mutex_lock(&G.lock);
    const cJSON *u;
    cJSON_ArrayForEach(u, set)
        store_feed(u->valuestring, true);
    for (int i = G.nfeeds - 1; i >= 0; i--) {
        Feed *f = G.feeds[i];
        bool keep = false;
        cJSON_ArrayForEach(u, set)
            if (!strcmp(u->valuestring, f->url))
                keep = true;
        /* keep an unsubscribed show while we still need its episodes */
        for (int j = 0; j < f->n; j++)
            if (f->eps[j]->dl != DL_NONE || f->eps[j]->fav ||
                !strcmp(f->eps[j]->uid, G.last_uid))
                keep = true;
        if (!keep)
            store_remove_feed(i);
    }
    G.dirty = 1;
    pthread_mutex_unlock(&G.lock);
}

static bool refresh_feeds(void)
{
    bool all = true;
    for (int i = 0; !G.quit; i++) {
        char url[URL_LEN];
        pthread_mutex_lock(&G.lock);
        int n = G.nfeeds;
        if (i < n)
            copy_str(url, sizeof url, G.feeds[i]->url);
        pthread_mutex_unlock(&G.lock);
        if (i >= n)
            break;
        set_status("Refreshing podcast %d of %d...", i + 1, n);
        Response r = http_request(url, NULL, false, 90);
        pthread_mutex_lock(&G.lock);
        Feed *f = store_feed(url, false);
        if (f && !G.quit) {
            if (r.code != 200 || feed_parse(f, r.body) < 0) {
                replace_str(&f->error, r.code == 200 ? "Not a podcast feed" : r.error);
                log_msg("feed %d failed: %s", i + 1, f->error);
                all = false;
            } else {
                replace_str(&f->error, "");
            }
            G.dirty = 1;
        }
        pthread_mutex_unlock(&G.lock);
        response_free(&r);
    }
    return all && !G.quit;
}

/* ---- Archive (favourites) ---- */

static const char *str_of(const cJSON *o, const char *k)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
    return s ? s : "";
}

static double num_of(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

/* Find the episode, or recreate it from the saved details so an archived
 * episode survives a fresh install or dropping out of its feed.
 * Caller holds G.lock. */
static Episode *adopt(const char *pod, const char *url, const char *guid,
                      const char *title, const char *podcast_title)
{
    Episode *e = store_match(pod, url, guid);
    if (e)
        return e;
    if (strncasecmp(pod, "http", 4) || strncasecmp(url, "http", 4))
        return NULL;
    char norm[URL_LEN], uid[UID_LEN];
    url_normalize(url, norm, sizeof norm);
    make_uid(uid, pod, *guid ? guid : norm);
    Feed *f = store_feed(pod, true);
    if (!*f->title)
        replace_str(&f->title, podcast_title);
    e = feed_add_episode(f);
    copy_str(e->uid, sizeof e->uid, uid);
    replace_str(&e->url, url);
    replace_str(&e->guid, guid);
    replace_str(&e->title, *title ? title : "(archived episode)");
    return e;
}

static cJSON *archive_entry(const Feed *f, const Episode *e)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "podcast", f->url);
    cJSON_AddStringToObject(o, "episode", e->url);
    cJSON_AddStringToObject(o, "guid", e->guid);
    cJSON_AddStringToObject(o, "title", e->title);
    cJSON_AddStringToObject(o, "podcast_title", f->title);
    cJSON_AddNumberToObject(o, "published", (double)e->pub);
    cJSON_AddNumberToObject(o, "duration", e->duration);
    cJSON_AddNumberToObject(o, "archived", e->fav);
    cJSON_AddNumberToObject(o, "changed", (double)e->fav_ts);
    return o;
}

static bool entry_is(const cJSON *x, const Feed *f, const Episode *e)
{
    const char *url = str_of(x, "episode"), *guid = str_of(x, "guid");
    if (!strcmp(url, e->url) ||
        (*guid && !strcmp(guid, e->guid) && !strcmp(str_of(x, "podcast"), f->url)))
        return true;
    char a[URL_LEN], b[URL_LEN];
    url_normalize(url, a, sizeof a);
    url_normalize(e->url, b, sizeof b);
    return !strcmp(a, b);
}

/* Merge the cloud list into the library (newest change wins) and return the
 * list to upload, or NULL if the cloud copy is already up to date.
 * Entries this device doesn't know about are passed through untouched.
 * Caller holds G.lock. */
static cJSON *merge_archive(const cJSON *remote)
{
    cJSON *out = cJSON_IsArray(remote) ? cJSON_Duplicate(remote, 1) : cJSON_CreateArray();
    bool changed = false;
    const cJSON *r;
    cJSON_ArrayForEach(r, remote) {
        const char *pod = str_of(r, "podcast"), *url = str_of(r, "episode"), *guid = str_of(r, "guid");
        bool on = num_of(r, "archived") > 0;
        time_t ts = (time_t)num_of(r, "changed");
        Episode *e = on ? adopt(pod, url, guid, str_of(r, "title"), str_of(r, "podcast_title"))
                        : store_match(pod, url, guid);
        if (!e || ts <= e->fav_ts)
            continue;
        e->fav = on;
        e->fav_ts = ts;
        if (!e->pub)
            e->pub = (time_t)num_of(r, "published");
        if (!e->duration)
            e->duration = (int)num_of(r, "duration");
        G.dirty = 1;
    }
    for (int i = 0; i < G.nfeeds; i++)
        for (int j = 0; j < G.feeds[i]->n; j++) {
            Episode *e = G.feeds[i]->eps[j];
            if (!e->fav_ts)
                continue;
            int k = 0, found = -1;
            const cJSON *x;
            cJSON_ArrayForEach(x, out) {
                if (entry_is(x, G.feeds[i], e)) {
                    found = k;
                    break;
                }
                k++;
            }
            if (found < 0)
                cJSON_AddItemToArray(out, archive_entry(G.feeds[i], e));
            else if ((time_t)num_of(cJSON_GetArrayItem(out, found), "changed") < e->fav_ts)
                cJSON_ReplaceItemInArray(out, found, archive_entry(G.feeds[i], e));
            else
                continue;
            changed = true;
        }
    if (!changed) {
        cJSON_Delete(out);
        return NULL;
    }
    return out;
}

/* Episodes starred on the gpodder.net website (read-only in its API). They are
 * only added if this app has never made a choice about them. */
static void import_web_favorites(void)
{
    char url[900];
    api_url(url, sizeof url, "/api/2/favorites/", false, "");
    Response r = http_request(url, NULL, true, 30);
    cJSON *j = r.code == 200 ? cJSON_Parse(r.body) : NULL, *it;
    pthread_mutex_lock(&G.lock);
    cJSON_ArrayForEach(it, j) {
        Episode *e = adopt(str_of(it, "podcast_url"), str_of(it, "url"), "",
                           str_of(it, "title"), str_of(it, "podcast_title"));
        if (e && !e->fav_ts) {
            e->fav = true;
            e->fav_ts = 1; /* older than any real choice */
            if (!e->pub)
                e->pub = parse_date(str_of(it, "released"));
            G.dirty = 1;
        }
    }
    pthread_mutex_unlock(&G.lock);
    cJSON_Delete(j);
    response_free(&r);
}

/* Two-way sync of the Archive through the account-scope Settings API.
 * Returns false (after reporting why) if the cloud copy is not up to date. */
static bool sync_archive(void)
{
    char url[900];
    api_url(url, sizeof url, "/api/2/settings/", false, "");
    /* .../settings/{user}.json -> .../settings/{user}/account.json */
    char *ext = strstr(url + strlen(url) - 5, ".json");
    if (ext)
        copy_str(ext, sizeof url - (ext - url), "/account.json");

    Response r = http_request(url, NULL, true, 30);
    cJSON *settings = r.code == 200 ? cJSON_Parse(r.body) : NULL;
    if (!cJSON_IsObject(settings)) {
        /* never upload over a list we could not read */
        if (r.code == 404 || r.code == 405 || r.code == 501 || r.code == 503)
            set_status("Archive kept on device only: no cloud storage (HTTP %ld)", r.code);
        else
            describe(&r, "Archive");
        cJSON_Delete(settings);
        response_free(&r);
        return false;
    }
    response_free(&r);

    pthread_mutex_lock(&G.lock);
    cJSON *upload = merge_archive(cJSON_GetObjectItem(settings, ARCHIVE_KEY));
    pthread_mutex_unlock(&G.lock);
    cJSON_Delete(settings);
    if (!upload)
        return true;

    cJSON *body = cJSON_CreateObject();
    cJSON *set = cJSON_AddObjectToObject(body, "set");
    cJSON_AddItemToObject(set, ARCHIVE_KEY, upload);
    cJSON_AddArrayToObject(body, "remove");
    char *txt = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    r = http_request(url, txt, true, 30);
    free(txt);
    bool ok = r.code >= 200 && r.code < 300;
    if (!ok)
        describe(&r, "Archive upload");
    response_free(&r);
    return ok;
}

static void full_sync(void)
{
    if (!*G.cfg.username || !*G.cfg.password) {
        set_status("Add your gpodder username and password to config.ini");
        return;
    }
    set_status("Syncing...");
    char url[900];
    if (!G.device_registered) {
        api_url(url, sizeof url, "/api/2/devices/", true, "");
        Response r = http_request(url, "{\"caption\":\"Miyoo Mini Plus\",\"type\":\"mobile\"}", true, 30);
        if (r.code >= 200 && r.code < 300)
            G.device_registered = true;
        else if (r.code == 0 || r.code == 401) {
            describe(&r, "connection");
            response_free(&r);
            return;
        }
        response_free(&r);
    }
    cJSON *subs = fetch_subscriptions();
    if (!subs)
        return;
    apply_subscriptions(subs);
    int nsubs = cJSON_GetArraySize(subs);
    cJSON_Delete(subs);

    bool pushed = push_actions(30);
    /* before refreshing, so feeds can fill in restored episodes */
    import_web_favorites();
    bool archive_ok = sync_archive();
    char archive_problem[sizeof G.status];
    pthread_mutex_lock(&G.lock);
    memcpy(archive_problem, G.status, sizeof archive_problem);
    pthread_mutex_unlock(&G.lock);
    bool feeds_ok = refresh_feeds();
    if (G.quit)
        return;

    char q[96];
    snprintf(q, sizeof q, "?since=%.0f&aggregated=true", G.since);
    api_url(url, sizeof url, "/api/2/episodes/", false, q);
    Response r = http_request(url, NULL, true, 90);
    cJSON *j = r.code == 200 ? cJSON_Parse(r.body) : NULL;
    cJSON *actions = cJSON_GetObjectItem(j, "actions");
    if (cJSON_IsArray(actions)) {
        const cJSON *ts = cJSON_GetObjectItem(j, "timestamp");
        pthread_mutex_lock(&G.lock);
        sync_apply_actions(actions);
        /* don't skip past actions for a feed that failed to load */
        if (feeds_ok && cJSON_IsNumber(ts))
            G.since = ts->valuedouble;
        G.dirty = 1;
        pthread_mutex_unlock(&G.lock);
        if (!nsubs)
            set_status(*G.cfg.feed_filter ? "No subscriptions match feed_filter"
                                          : "No subscriptions on this gpodder account");
        else if (!feeds_ok)
            set_status("Synced, but some feeds could not be loaded");
        else if (!archive_ok)
            set_status("%s", archive_problem);
        else if (pushed)
            set_status("Synced %d podcast%s", nsubs, nsubs == 1 ? "" : "s");
    } else {
        describe(&r, "progress download");
    }
    cJSON_Delete(j);
    response_free(&r);
}

static void *sync_main(void *arg)
{
    (void)arg;
    time_t last = 0, last_push = 0;
    while (!G.quit) {
        time_t now = time(NULL);
        pthread_mutex_lock(&G.lock);
        bool queued = cJSON_GetArraySize(G.pending) > 0;
        pthread_mutex_unlock(&G.lock);
        long interval = G.cfg.sync_minutes * 60L;
#ifdef TEST_HOOKS
        if (getenv("PP_SYNC_SECONDS"))
            interval = atol(getenv("PP_SYNC_SECONDS"));
#endif
        /* the automatic sync waits while the screen is off and audio is playing:
         * it keeps Wi-Fi busy for nothing, and runs as soon as that changes */
        if (want_full || (interval > 0 && last && now - last >= interval && !G.quiet)) {
            busy = 1;
            want_full = 0;
            full_sync();
            last = time(NULL);
            busy = 0;
            store_save();
        } else if (want_archive) {
            want_archive = 0;
            busy = 1;
            if (*G.cfg.username && *G.cfg.password && sync_archive())
                set_status("Archive saved to the cloud");
            busy = 0;
            store_save();
        } else if (want_push || (queued && now - last_push >= 60)) {
            want_push = 0;
            last_push = now;
            if (*G.cfg.username && *G.cfg.password)
                push_actions(30);
        }
        usleep(200000);
    }
    return NULL;
}

void sync_start_thread(void) { pthread_create(&thread, NULL, sync_main, NULL); }
void sync_join(void) { pthread_join(thread, NULL); }
bool sync_busy(void) { return busy || want_full; }

void sync_request(bool full)
{
    if (full)
        want_full = 1;
    else
        want_push = 1;
}

void sync_request_archive(void) { want_archive = 1; }

/* Last chance upload on exit, after the worker has stopped. */
void sync_flush_blocking(void)
{
    if (*G.cfg.username && *G.cfg.password)
        push_actions(6);
}
