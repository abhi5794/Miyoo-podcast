/* In-memory library and its JSON persistence. Callers hold G.lock. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app.h"

Feed *store_feed(const char *url, bool create)
{
    for (int i = 0; i < G.nfeeds; i++)
        if (!strcmp(G.feeds[i]->url, url))
            return G.feeds[i];
    if (!create)
        return NULL;
    G.feeds = realloc(G.feeds, (G.nfeeds + 1) * sizeof *G.feeds);
    Feed *f = calloc(1, sizeof *f);
    f->url = xstrdup(url);
    f->title = xstrdup("");
    f->error = xstrdup("");
    G.feeds[G.nfeeds++] = f;
    return f;
}

void episode_free(Episode *e)
{
    free(e->title);
    free(e->url);
    free(e->guid);
    free(e->desc);
    free(e);
}

void store_remove_feed(int index)
{
    Feed *f = G.feeds[index];
    for (int i = 0; i < f->n; i++)
        episode_free(f->eps[i]);
    free(f->eps);
    free(f->url);
    free(f->title);
    free(f->error);
    free(f);
    memmove(G.feeds + index, G.feeds + index + 1, (G.nfeeds - index - 1) * sizeof *G.feeds);
    G.nfeeds--;
}

Episode *feed_add_episode(Feed *f)
{
    if (f->n == f->cap) {
        f->cap = f->cap ? f->cap * 2 : 32;
        f->eps = realloc(f->eps, f->cap * sizeof *f->eps);
    }
    Episode *e = calloc(1, sizeof *e);
    e->title = xstrdup("");
    e->url = xstrdup("");
    e->guid = xstrdup("");
    e->desc = xstrdup("");
    f->eps[f->n++] = e;
    return e;
}

Episode *store_episode(const char *uid, Feed **feed_out)
{
    if (!uid || !*uid)
        return NULL;
    for (int i = 0; i < G.nfeeds; i++)
        for (int j = 0; j < G.feeds[i]->n; j++)
            if (!strcmp(G.feeds[i]->eps[j]->uid, uid)) {
                if (feed_out)
                    *feed_out = G.feeds[i];
                return G.feeds[i]->eps[j];
            }
    return NULL;
}

void episode_path(const Episode *e, bool part, char *out, size_t n)
{
    snprintf(out, n, "%s/downloads/%s.mp3%s", G.root, e->uid, part ? ".part" : "");
}

void queue_action(const Feed *f, const Episode *e, const char *action, int started)
{
    char ts[32];
    format_iso(now_server(), ts, sizeof ts);
    cJSON *a = cJSON_CreateObject();
    cJSON_AddStringToObject(a, "podcast", f->url);
    cJSON_AddStringToObject(a, "episode", e->url);
    if (*e->guid)
        cJSON_AddStringToObject(a, "guid", e->guid);
    cJSON_AddStringToObject(a, "device", G.cfg.device);
    cJSON_AddStringToObject(a, "action", action);
    cJSON_AddStringToObject(a, "timestamp", ts);
    if (!strcmp(action, "play")) {
        int pos = e->position, total = e->duration;
        cJSON_AddNumberToObject(a, "position", pos);
        /* gpodder wants started and total together with position */
        if (total > 0) {
            if (pos > total)
                total = pos;
            if (started < 0 || started > pos)
                started = pos;
            cJSON_AddNumberToObject(a, "started", started);
            cJSON_AddNumberToObject(a, "total", total);
        }
    }
    cJSON_AddItemToArray(G.pending, a);
    /* bound the queue if the server is unreachable for a very long time */
    while (cJSON_GetArraySize(G.pending) > 1000)
        cJSON_DeleteItemFromArray(G.pending, 0);
    G.dirty = 1;
}

void episode_download(Episode *e)
{
    if (e->dl == DL_DONE || e->dl == DL_ACTIVE)
        return;
    e->dl = DL_QUEUED;
    e->retry_at = 0;
    e->failures = 0;
    e->note[0] = 0;
    G.dirty = 1;
}

/* Removes a finished or partial download. Stop playback/transfer first
 * (download_cancel / player_stop); unlinking an open file is safe. */
void episode_delete_file(Feed *f, Episode *e, bool report)
{
    char path[700];
    bool had = e->dl == DL_DONE;
    episode_path(e, false, path, sizeof path);
    unlink(path);
    episode_path(e, true, path, sizeof path);
    unlink(path);
    e->dl = DL_NONE;
    e->have = e->total = 0;
    e->note[0] = 0;
    e->retry_at = 0;
    if (report && had)
        queue_action(f, e, "delete", 0);
    G.dirty = 1;
}

void episode_set_played(Feed *f, Episode *e, bool played)
{
    e->played = played;
    e->position = 0;
    e->pos_ts = now_server();
    if (played) {
        int d = e->duration > 0 ? e->duration : 1;
        e->position = d;
        queue_action(f, e, "play", d);
        e->position = 0;
    } else {
        queue_action(f, e, "new", 0);
    }
    G.dirty = 1;
}

void episode_set_archived(Episode *e, bool on)
{
    time_t now = now_server();
    e->fav = on;
    /* always move forward, so the newest choice wins when merging */
    e->fav_ts = now > e->fav_ts ? now : e->fav_ts + 1;
    G.dirty = 1;
}

/* Find an episode by the identifiers another device would use. */
Episode *store_match(const char *podcast, const char *episode, const char *guid)
{
    char want[URL_LEN], have[URL_LEN];
    url_normalize(episode, want, sizeof want);
    Feed *pref = store_feed(podcast, false);
    /* pass 0: the named feed; pass 1: anywhere, by audio URL only */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < G.nfeeds; i++) {
            Feed *f = G.feeds[i];
            if (pass == 0 && f != pref)
                continue;
            for (int j = 0; j < f->n; j++) {
                Episode *e = f->eps[j];
                if (!strcmp(e->url, episode))
                    return e;
                if (pass == 0 && guid && *guid && !strcmp(e->guid, guid))
                    return e;
                url_normalize(e->url, have, sizeof have);
                if (!strcmp(have, want))
                    return e;
            }
        }
    return NULL;
}

int delete_played_downloads(void)
{
    int n = 0;
    for (int i = 0; i < G.nfeeds; i++)
        for (int j = 0; j < G.feeds[i]->n; j++) {
            Episode *e = G.feeds[i]->eps[j];
            if (e->played && !e->fav && e->dl == DL_DONE) {
                episode_delete_file(G.feeds[i], e, true);
                n++;
            }
        }
    return n;
}

static const char *jstr(const cJSON *o, const char *k)
{
    const char *s = cJSON_GetStringValue(cJSON_GetObjectItem(o, k));
    return s ? s : "";
}

static double jnum(const cJSON *o, const char *k)
{
    const cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char *buf = n >= 0 ? malloc(n + 1) : NULL;
    if (buf) {
        n = (long)fread(buf, 1, n, f);
        buf[n] = 0;
    }
    fclose(f);
    return buf;
}

void store_load(void)
{
    char path[700];
    snprintf(path, sizeof path, "%s/data/state.json", G.root);
    char *txt = read_file(path);
    cJSON *root = txt ? cJSON_Parse(txt) : NULL;
    free(txt);
    if (!root) { /* power loss between writes: fall back to the backup */
        snprintf(path, sizeof path, "%s/data/state.bak", G.root);
        txt = read_file(path);
        root = txt ? cJSON_Parse(txt) : NULL;
        free(txt);
    }
    G.speed = 1.0f;
    G.pending = cJSON_CreateArray();
    if (!root)
        return;

    G.since = jnum(root, "since");
    G.clock_offset = (long)jnum(root, "clock_offset");
    if (jnum(root, "speed") >= 0.5)
        G.speed = (float)jnum(root, "speed");
    copy_str(G.last_uid, sizeof G.last_uid, jstr(root, "last"));
    /* cursor and device registration belong to one account */
    char account[600];
    snprintf(account, sizeof account, "%s|%s|%s", G.cfg.server, G.cfg.username, G.cfg.device);
    bool same = !strcmp(account, jstr(root, "account"));
    if (!same)
        G.since = 0;
    G.device_registered = same && jnum(root, "registered") > 0;

    cJSON *p = cJSON_DetachItemFromObject(root, "pending");
    if (same && cJSON_IsArray(p)) {
        cJSON_Delete(G.pending);
        G.pending = p;
    } else {
        cJSON_Delete(p);
    }

    cJSON *jf, *je;
    cJSON_ArrayForEach(jf, cJSON_GetObjectItem(root, "feeds")) {
        Feed *f = store_feed(jstr(jf, "url"), true);
        replace_str(&f->title, jstr(jf, "title"));
        cJSON_ArrayForEach(je, cJSON_GetObjectItem(jf, "episodes")) {
            Episode *e = feed_add_episode(f);
            copy_str(e->uid, sizeof e->uid, jstr(je, "uid"));
            replace_str(&e->title, jstr(je, "title"));
            replace_str(&e->url, jstr(je, "url"));
            replace_str(&e->guid, jstr(je, "guid"));
            replace_str(&e->desc, jstr(je, "desc"));
            e->pub = (time_t)jnum(je, "pub");
            e->duration = (int)jnum(je, "duration");
            e->position = (int)jnum(je, "position");
            e->pos_ts = (time_t)jnum(je, "pos_ts");
            e->played = jnum(je, "played") > 0;
            e->fav = jnum(je, "fav") > 0;
            e->fav_ts = (time_t)jnum(je, "fav_ts");
            e->dl = (DlState)(int)jnum(je, "dl");
            struct stat st;
            episode_path(e, false, path, sizeof path);
            if (stat(path, &st) == 0 && st.st_size > 0) {
                e->dl = DL_DONE;
                e->have = e->total = st.st_size;
            } else {
                if (e->dl == DL_DONE)
                    e->dl = DL_NONE;
                if (e->dl == DL_ACTIVE)
                    e->dl = DL_QUEUED;
                episode_path(e, true, path, sizeof path);
                if (stat(path, &st) == 0)
                    e->have = st.st_size;
            }
        }
    }
    cJSON_Delete(root);
}

void store_save(void)
{
    static pthread_mutex_t io = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&io); /* lock order: io, then G.lock */
    cJSON *root = cJSON_CreateObject();
    pthread_mutex_lock(&G.lock);
    char account[600];
    snprintf(account, sizeof account, "%s|%s|%s", G.cfg.server, G.cfg.username, G.cfg.device);
    cJSON_AddStringToObject(root, "account", account);
    cJSON_AddNumberToObject(root, "since", G.since);
    cJSON_AddNumberToObject(root, "clock_offset", G.clock_offset);
    cJSON_AddNumberToObject(root, "speed", G.speed);
    cJSON_AddNumberToObject(root, "registered", G.device_registered);
    cJSON_AddStringToObject(root, "last", G.last_uid);
    cJSON_AddItemToObject(root, "pending", cJSON_Duplicate(G.pending, 1));
    cJSON *feeds = cJSON_AddArrayToObject(root, "feeds");
    for (int i = 0; i < G.nfeeds; i++) {
        Feed *f = G.feeds[i];
        cJSON *jf = cJSON_CreateObject();
        cJSON_AddItemToArray(feeds, jf);
        cJSON_AddStringToObject(jf, "url", f->url);
        cJSON_AddStringToObject(jf, "title", f->title);
        cJSON *eps = cJSON_AddArrayToObject(jf, "episodes");
        for (int j = 0; j < f->n; j++) {
            Episode *e = f->eps[j];
            cJSON *je = cJSON_CreateObject();
            cJSON_AddItemToArray(eps, je);
            cJSON_AddStringToObject(je, "uid", e->uid);
            cJSON_AddStringToObject(je, "title", e->title);
            cJSON_AddStringToObject(je, "url", e->url);
            cJSON_AddStringToObject(je, "guid", e->guid);
            cJSON_AddStringToObject(je, "desc", e->desc);
            cJSON_AddNumberToObject(je, "pub", (double)e->pub);
            cJSON_AddNumberToObject(je, "duration", e->duration);
            cJSON_AddNumberToObject(je, "position", e->position);
            cJSON_AddNumberToObject(je, "pos_ts", (double)e->pos_ts);
            cJSON_AddNumberToObject(je, "played", e->played);
            cJSON_AddNumberToObject(je, "fav", e->fav);
            cJSON_AddNumberToObject(je, "fav_ts", (double)e->fav_ts);
            cJSON_AddNumberToObject(je, "dl", e->dl);
        }
    }
    G.dirty = 0;
    pthread_mutex_unlock(&G.lock);

    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    char path[700], tmp[700], bak[700];
    snprintf(path, sizeof path, "%s/data/state.json", G.root);
    snprintf(tmp, sizeof tmp, "%s/data/state.tmp", G.root);
    snprintf(bak, sizeof bak, "%s/data/state.bak", G.root);
    FILE *f = fopen(tmp, "wb");
    bool ok = false;
    if (f && txt) {
        ok = fputs(txt, f) >= 0 && fflush(f) == 0;
        fsync(fileno(f));
    }
    if (f && fclose(f) != 0)
        ok = false;
    if (ok) {
        rename(path, bak);
        rename(tmp, path);
    } else {
        log_msg("could not save state (SD card full?)");
        G.dirty = 1;
    }
    free(txt);
    pthread_mutex_unlock(&io);
}
