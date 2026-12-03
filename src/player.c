/* MP3 playback: frame index for exact seeking, pitch-preserving speed
 * control (WSOLA), and play-while-downloading. */
#include <SDL/SDL.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_ONLY_MP3
#include "minimp3.h"

#include "app.h"

#define OUT_RATE 48000
/* Four seconds, so the decoder can work in short bursts and sleep in between
 * (fewer wake-ups, which saves battery with the screen off). */
#define RING (OUT_RATE * 4) /* stereo frames */
#define PREROLL 10

/* ---- output ring buffer, shared with the SDL callback ---- */
static pthread_mutex_t ring_lock = PTHREAD_MUTEX_INITIALIZER;
static int16_t ring[RING * 2];
static int ring_r, ring_n;
static long long consumed; /* output frames heard since the last rebase */
static volatile int output_on;
static volatile int underruns; /* times the output ran dry while playing */

static void audio_cb(void *ud, Uint8 *stream, int len)
{
    (void)ud;
    int16_t *out = (int16_t *)stream;
    int frames = len / 4, i = 0;
    pthread_mutex_lock(&ring_lock);
    if (output_on)
        for (; i < frames && ring_n; i++, ring_n--, consumed++) {
            out[i * 2] = ring[ring_r * 2];
            out[i * 2 + 1] = ring[ring_r * 2 + 1];
            ring_r = (ring_r + 1) % RING;
        }
    if (output_on && i < frames)
        underruns++;
    pthread_mutex_unlock(&ring_lock);
    memset(out + i * 2, 0, (frames - i) * 4);
}

/* ---- shared control state (guarded by ctl) ---- */
static pthread_mutex_t ctl = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char uid[UID_LEN];
    int generation;   /* bumps when a different episode is loaded */
    bool paused;
    double seek_to;   /* <0 none */
    bool seek_wait;   /* wait for the download instead of clamping */
    float speed;
    time_t sleep_at;
    bool sleep_end;
    int sleep_choice;
    /* reported by the decoder */
    PlayState state;
    double base, dur;
    float base_speed;
    int ended;
    int session_start;
    int saved_pos, sent_pos; /* what we last recorded / queued */
    char message[128];
    unsigned wake_seq; /* bumped by every control change that needs the decoder now */
} C;
static pthread_cond_t wake_cv;
static volatile unsigned long idle_naps;

static pthread_t thread;
static volatile int stop_thread;

/* Tell the sleeping decoder something changed. Caller holds ctl. */
static void wake_locked(void)
{
    C.wake_seq++;
    pthread_cond_broadcast(&wake_cv);
}

/* Decoder: sleep up to ms, but not if a control change came in since seq
 * was read (that would be a lost wake-up). */
static void nap(int ms, unsigned seq)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) {
        t.tv_sec++;
        t.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&ctl);
    if (C.wake_seq == seq && !stop_thread)
        pthread_cond_timedwait(&wake_cv, &ctl, &t);
    pthread_mutex_unlock(&ctl);
}

static double position_locked(void)
{
    pthread_mutex_lock(&ring_lock);
    double p = C.base + (double)consumed * C.base_speed / OUT_RATE;
    pthread_mutex_unlock(&ring_lock);
    if (C.dur > 0 && p > C.dur)
        p = C.dur;
    return p < 0 ? 0 : p;
}

static void rebase(double pos, float speed)
{
    pthread_mutex_lock(&ctl);
    pthread_mutex_lock(&ring_lock);
    ring_r = ring_n = 0;
    consumed = 0;
    pthread_mutex_unlock(&ring_lock);
    C.base = pos;
    C.base_speed = speed;
    pthread_mutex_unlock(&ctl);
}

/* ---- file reading and MP3 frame index (decoder thread only) ---- */
typedef struct {
    int fd;
    long long size;
    bool complete;
    uint8_t win[65536];
    long long win_off;
    int win_len;
    uint32_t *index; /* byte offset of each frame */
    int count, cap;
    long long scan;  /* next byte to index */
    int rate, spf;
    bool scanned_all, bad;
} Src;

static const uint8_t *peek(Src *s, long long off, int need)
{
    if (off + need > s->size)
        return NULL;
    if (off < s->win_off || off + need > s->win_off + s->win_len) {
        ssize_t n = pread(s->fd, s->win, sizeof s->win, off);
        s->win_off = off;
        s->win_len = n > 0 ? (int)n : 0;
        if (s->win_len < need)
            return NULL;
    }
    return s->win + (off - s->win_off);
}

/* Layer III header -> frame length in bytes, 0 if invalid. */
static int header(const uint8_t *h, int *rate, int *spf)
{
    static const int br1[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const int br2[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    if (h[0] != 0xff || (h[1] & 0xe0) != 0xe0)
        return 0;
    int ver = (h[1] >> 3) & 3, layer = (h[1] >> 1) & 3;
    int b = h[2] >> 4, r = (h[2] >> 2) & 3, pad = (h[2] >> 1) & 1;
    if (ver == 1 || layer != 1 || b == 0 || b == 15 || r == 3)
        return 0;
    static const int rates[3] = {44100, 48000, 32000};
    *rate = rates[r] >> (ver == 3 ? 0 : ver == 2 ? 1 : 2);
    *spf = ver == 3 ? 1152 : 576;
    return (*spf / 8) * (ver == 3 ? br1[b] : br2[b]) * 1000 / *rate + pad;
}

/* Index frames until `want` are known or the available data runs out. */
static void index_to(Src *s, int want)
{
    while (s->count < want && !s->scanned_all) {
        const uint8_t *p = peek(s, s->scan, 10);
        if (!p) {
            if (s->complete) {
                p = peek(s, s->scan, 4);
                if (!p) { s->scanned_all = true; break; }
            } else
                break;
        }
        if (s->scan + 10 <= s->size && !memcmp(p, "ID3", 3)) {
            long long n = ((p[6] & 127) << 21) | ((p[7] & 127) << 14) | ((p[8] & 127) << 7) | (p[9] & 127);
            s->scan += n + 10 + ((p[5] & 0x10) ? 10 : 0);
            continue;
        }
        int rate, spf, len = header(p, &rate, &spf);
        bool ok = len > 0 && (!s->rate || (rate == s->rate && spf == s->spf));
        if (ok && !s->rate) {
            /* first frame: require a matching second one to avoid false sync */
            int r2, s2;
            const uint8_t *q = peek(s, s->scan + len, 4);
            if (!q && !s->complete)
                break;
            ok = q && header(q, &r2, &s2) && r2 == rate && s2 == spf;
        }
        if (ok) {
            if (s->scan + len > s->size) {
                if (s->complete) s->scanned_all = true;
                break;
            }
            if (s->count == s->cap) {
                s->cap = s->cap ? s->cap * 2 : 8192;
                s->index = realloc(s->index, s->cap * sizeof *s->index);
            }
            s->index[s->count++] = (uint32_t)s->scan;
            s->rate = rate;
            s->spf = spf;
            s->scan += len;
        } else {
            s->scan++;
            if (!s->rate && s->scan > 512 * 1024) { /* not an MP3 */
                s->bad = true;
                s->scanned_all = true;
            }
        }
    }
}

/* ---- WSOLA time stretch (stereo float) ---- */
#define WS_CAP 16384
typedef struct {
    float in[WS_CAP * 2], tail[2048 * 2];
    int n, ov, seek;
    double pos;  /* ideal analysis position within `in` */
    bool primed;
} Stretch;

static void stretch_reset(Stretch *w, int rate)
{
    w->n = 0;
    w->pos = 0;
    w->primed = false;
    w->ov = rate * 15 / 1000;   /* output hop = overlap */
    w->seek = rate * 8 / 1000;
}

/* Append input; emit stretched frames into out (returns count). */
static int stretch_run(Stretch *w, const float *src, int frames, float speed, float *out)
{
    if (w->n + frames > WS_CAP)
        frames = WS_CAP - w->n;
    memcpy(w->in + w->n * 2, src, frames * 2 * sizeof *src);
    w->n += frames;
    int made = 0, ov = w->ov;
    for (;;) {
        int ideal = (int)w->pos;
        if (ideal + w->seek + 2 * ov >= w->n)
            break;
        int best = ideal;
        if (w->primed) {
            float score = -1e30f;
            int lo = ideal - w->seek < 0 ? 0 : ideal - w->seek;
            for (int c = lo; c <= ideal + w->seek; c += 2) {
                float xy = 0, yy = 1e-9f;
                for (int i = 0; i < ov; i += 4) {
                    float a = w->tail[i * 2] + w->tail[i * 2 + 1];
                    float b = w->in[(c + i) * 2] + w->in[(c + i) * 2 + 1];
                    xy += a * b;
                    yy += b * b;
                }
                float s = xy / sqrtf(yy);
                if (s > score) { score = s; best = c; }
            }
        }
        for (int i = 0; i < ov; i++) {
            float t = w->primed ? (float)i / ov : 1.0f;
            for (int ch = 0; ch < 2; ch++)
                out[(made + i) * 2 + ch] = w->tail[i * 2 + ch] * (1 - t) + w->in[(best + i) * 2 + ch] * t;
        }
        made += ov;
        memcpy(w->tail, w->in + (best + ov) * 2, ov * 2 * sizeof *w->tail);
        w->primed = true;
        w->pos += ov * speed;
        int drop = (int)w->pos - w->seek;
        if (drop > w->n) drop = w->n;
        if (drop > 0) {
            memmove(w->in, w->in + drop * 2, (w->n - drop) * 2 * sizeof *w->in);
            w->n -= drop;
            w->pos -= drop;
        }
    }
    return made;
}

/* ---- decoder thread ---- */
static void report(PlayState st, const char *msg)
{
    C.state = st;
    copy_str(C.message, sizeof C.message, msg);
}

static void *decode_main(void *arg)
{
    (void)arg;
    static Src s;
    static mp3dec_t dec;
    static Stretch ws;
    static float fin[MINIMP3_MAX_SAMPLES_PER_FRAME], stretched[8192 * 2];
    static int16_t pending[32768 * 2];
    int pend_n = 0, pend_r = 0;
    int gen = -1, frame = 0, discard = 0;
    double phase = 0;
    float prev[2] = {0, 0}, speed = 1;
    time_t last_stat = 0;
    s.fd = -1;

    while (!stop_thread) {
        pthread_mutex_lock(&ctl);
        int g = C.generation;
        char uid[UID_LEN];
        memcpy(uid, C.uid, sizeof uid);
        bool paused = C.paused;
        unsigned seq = C.wake_seq;
        pthread_mutex_unlock(&ctl);

        if (g != gen) { /* load another episode */
            gen = g;
            if (s.fd >= 0) close(s.fd);
            free(s.index);
            memset(&s, 0, sizeof s);
            s.fd = -1;
            frame = discard = pend_n = pend_r = 0;
            last_stat = 0;
            speed = 0; /* forces setup below */
        }
        if (!*uid) { nap(500, seq); continue; }

        /* what does the library know about the file? */
        pthread_mutex_lock(&G.lock);
        Episode *e = store_episode(uid, NULL);
        char path[700] = "", note[96] = "";
        DlState dl = DL_NONE;
        int feed_dur = 0;
        time_t retry = 0;
        if (e) {
            dl = e->dl;
            episode_path(e, dl != DL_DONE, path, sizeof path);
            feed_dur = e->duration;
            retry = e->retry_at;
            copy_str(note, sizeof note, e->note);
        }
        pthread_mutex_unlock(&G.lock);

        if (s.fd < 0 && *path)
            s.fd = open(path, O_RDONLY);
        if (s.fd >= 0) {
            struct stat st;
            time_t now = time(NULL);
            /* the file only changes while downloading */
            if ((!s.complete || now != last_stat) && fstat(s.fd, &st) == 0) {
                /* a restarted download truncates the file */
                if (st.st_size < s.size) {
                    free(s.index);
                    s.index = NULL;
                    s.count = s.cap = 0;
                    s.scan = 0;
                    s.rate = 0;
                    s.win_len = 0;
                    s.scanned_all = false;
                }
                s.size = st.st_size;
                last_stat = now;
            }
            /* a changed URL replaces the partial file: reopen it */
            struct stat now_st;
            if (!s.complete && dl != DL_DONE && fstat(s.fd, &st) == 0 &&
                stat(path, &now_st) == 0 && now_st.st_ino != st.st_ino) {
                close(s.fd);
                free(s.index);
                memset(&s, 0, sizeof s);
                s.fd = -1;
                continue;
            }
            if (dl == DL_DONE && !s.complete) {
                s.complete = true;
                s.scanned_all = false;
            }
        }

        if (s.fd >= 0)
            index_to(&s, s.count + 600); /* keep indexing in the background */
        if (s.fd >= 0 && !s.rate)
            index_to(&s, 1);

        if (s.bad) {
            pthread_mutex_lock(&ctl);
            report(PL_PAUSED, "Can't play this file (only MP3 is supported)");
            pthread_mutex_unlock(&ctl);
            usleep(100000);
            continue;
        }
        if (!s.rate) { /* nothing playable yet */
            char msg[128];
            if (dl == DL_NONE)
                snprintf(msg, sizeof msg, "%s", *note ? note : "Not downloaded");
            else if (retry > time(NULL))
                snprintf(msg, sizeof msg, "%s - retry in %lds", note, (long)(retry - time(NULL)));
            else
                snprintf(msg, sizeof msg, "Buffering...");
            pthread_mutex_lock(&ctl);
            report(paused || dl == DL_NONE ? PL_PAUSED : PL_BUFFERING, msg);
            if (feed_dur) C.dur = feed_dur;
            pthread_mutex_unlock(&ctl);
            usleep(100000);
            continue;
        }

        double fsec = (double)s.spf / s.rate;
        pthread_mutex_lock(&ctl);
        if (s.complete && s.scanned_all && s.count)
            C.dur = s.count * fsec;
        else if (feed_dur)
            C.dur = feed_dur;
        else if (s.complete && s.count > 100)
            C.dur = (double)s.size / ((double)s.scan / s.count) * fsec;
        double seek = C.seek_to;
        bool wait = C.seek_wait;
        float want_speed = C.speed;
        pthread_mutex_unlock(&ctl);

        if (speed == 0 || want_speed != speed) {
            if (seek < 0) { /* restart the pipeline at the current spot */
                pthread_mutex_lock(&ctl);
                seek = speed == 0 ? C.base : position_locked();
                wait = true;
                pthread_mutex_unlock(&ctl);
            }
            speed = want_speed;
            pthread_mutex_lock(&ctl);
            C.seek_to = seek;
            C.seek_wait = wait;
            pthread_mutex_unlock(&ctl);
        }

        if (seek >= 0) {
            int target = (int)(seek / fsec);
            index_to(&s, target + 1);
            if (target >= s.count) {
                if (s.complete) {
                    if (!s.scanned_all) continue;
                    target = s.count > 1 ? s.count - 1 : 0;
                } else if (wait) {
                    char msg[128];
                    int t = (int)seek;
                    snprintf(msg, sizeof msg, "Downloading up to %d:%02d...", t / 60, t % 60);
                    if (retry > time(NULL))
                        snprintf(msg, sizeof msg, "%s - retry in %lds", note, (long)(retry - time(NULL)));
                    pthread_mutex_lock(&ctl);
                    report(paused ? PL_PAUSED : PL_BUFFERING, msg);
                    C.base = seek;
                    pthread_mutex_unlock(&ctl);
                    rebase(seek, speed);
                    usleep(100000);
                    continue;
                } else {
                    target = s.count > 80 ? s.count - 80 : 0; /* ~2 s before the edge */
                }
            }
            frame = target > PREROLL ? target - PREROLL : 0;
            discard = target - frame;
            mp3dec_init(&dec);
            stretch_reset(&ws, s.rate);
            pend_n = pend_r = 0;
            phase = 0;
            prev[0] = prev[1] = 0;
            rebase(target * fsec, speed);
            pthread_mutex_lock(&ctl);
            if (C.seek_to == seek) C.seek_to = -1;
            pthread_mutex_unlock(&ctl);
        }

        /* move converted audio into the ring */
        pthread_mutex_lock(&ring_lock);
        while (pend_r < pend_n && ring_n < RING) {
            int w = (ring_r + ring_n) % RING;
            ring[w * 2] = pending[pend_r * 2];
            ring[w * 2 + 1] = pending[pend_r * 2 + 1];
            ring_n++;
            pend_r++;
        }
        int queued = ring_n;
        pthread_mutex_unlock(&ring_lock);

        if (paused) {
            pthread_mutex_lock(&ctl);
            report(PL_PAUSED, "");
            pthread_mutex_unlock(&ctl);
            nap(250, seq);
            continue;
        }
        if (pend_r < pend_n) { /* ring full: sleep until it has drained to half */
            long long ms = (long long)(queued - RING / 2) * 1000 / OUT_RATE;
            idle_naps++;
            nap(ms < 20 ? 20 : ms > 1500 ? 1500 : (int)ms, seq);
            continue;
        }

        index_to(&s, frame + 2);
        if (frame >= s.count) {
            if (s.complete && s.scanned_all) {
                if (!queued) {
                    pthread_mutex_lock(&ctl);
                    if (C.generation == gen && C.state != PL_IDLE) {
                        C.ended = 1;
                        C.paused = true;
                        report(PL_PAUSED, "");
                    }
                    pthread_mutex_unlock(&ctl);
                }
                usleep(20000);
            } else {
                pthread_mutex_lock(&ctl);
                if (!queued)
                    report(PL_BUFFERING, dl == DL_NONE ? (*note ? note : "Download stopped") : "Buffering...");
                pthread_mutex_unlock(&ctl);
                usleep(50000);
            }
            continue;
        }

        long long off = s.index[frame];
        long long avail = s.size - off;
        int chunk = avail > 8192 ? 8192 : (int)avail;
        const uint8_t *data = peek(&s, off, chunk);
        if (!data) { s.win_len = 0; usleep(20000); continue; }
        mp3dec_frame_info_t info;
        mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
        int n = mp3dec_decode_frame(&dec, data, chunk, pcm, &info);
        frame++;
        if (!n) /* keep the clock right across undecodable frames */
            n = s.spf, memset(pcm, 0, sizeof pcm), info.channels = 2;
        if (discard > 0) { discard--; continue; }

        for (int i = 0; i < n; i++) {
            fin[i * 2] = pcm[i * info.channels] / 32768.0f;
            fin[i * 2 + 1] = pcm[i * info.channels + (info.channels > 1)] / 32768.0f;
        }
        const float *src = fin;
        int count = n;
        if (speed < 0.99f || speed > 1.01f) {
            count = stretch_run(&ws, fin, n, speed, stretched);
            src = stretched;
        }
        /* linear resample to the output rate */
        double step = (double)s.rate / OUT_RATE;
        pend_n = pend_r = 0;
        for (int i = 0; i < count; i++) {
            while (phase < 1.0 && pend_n < 32768) {
                for (int ch = 0; ch < 2; ch++) {
                    float v = prev[ch] + (src[i * 2 + ch] - prev[ch]) * (float)phase;
                    v *= 32767.0f;
                    pending[pend_n * 2 + ch] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
                }
                pend_n++;
                phase += step;
            }
            phase -= 1.0;
            prev[0] = src[i * 2];
            prev[1] = src[i * 2 + 1];
        }
        pthread_mutex_lock(&ctl);
        report(PL_PLAYING, "");
        pthread_mutex_unlock(&ctl);
    }
    if (s.fd >= 0) close(s.fd);
    free(s.index);
    s.index = NULL;
    return NULL;
}

/* ---- public interface (UI thread only) ---- */

bool player_init(void)
{
    SDL_AudioSpec want;
    memset(&want, 0, sizeof want);
    want.freq = OUT_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 4096;
    want.callback = audio_cb;
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&wake_cv, &ca);
    C.seek_to = -1;
    C.speed = G.speed;
    C.base_speed = G.speed;
    pthread_create(&thread, NULL, decode_main, NULL);
    if (SDL_OpenAudio(&want, NULL) < 0) {
        log_msg("audio: %s", SDL_GetError());
        return false;
    }
    output_on = 1;
    SDL_PauseAudio(0);
    return true;
}

/* Record where we are and queue it for gpodder. */
static void save_progress(bool send)
{
    pthread_mutex_lock(&ctl);
    char uid[UID_LEN];
    memcpy(uid, C.uid, sizeof uid);
    int pos = (int)(C.seek_to >= 0 ? C.seek_to : position_locked());
    int dur = (int)C.dur, started = C.session_start;
    /* only record movement of our own, so a newer position synced from
     * another device is not overwritten by a stale one */
    bool moved = pos != C.saved_pos, unsent = pos != C.sent_pos;
    C.saved_pos = pos;
    if (send && unsent) {
        C.sent_pos = pos;
        C.session_start = pos;
    }
    pthread_mutex_unlock(&ctl);
    if (!*uid)
        return;
    pthread_mutex_lock(&G.lock);
    Feed *f = NULL;
    Episode *e = store_episode(uid, &f);
    if (e && (moved || (send && unsent))) {
        if (dur > 0)
            e->duration = dur;
        if (moved) {
            e->position = pos;
            e->pos_ts = now_server();
            if (e->played && dur > 0 && pos < dur - 60)
                e->played = false;
            G.dirty = 1;
        }
        if (send && unsent) {
            e->pos_ts = now_server();
            queue_action(f, e, "play", started);
            sync_request(false);
        }
    }
    pthread_mutex_unlock(&G.lock);
}

static void load(const char *uid, double start, bool paused)
{
    pthread_mutex_lock(&ctl);
    pthread_mutex_lock(&ring_lock);
    ring_r = ring_n = 0;
    consumed = 0;
    pthread_mutex_unlock(&ring_lock);
    copy_str(C.uid, sizeof C.uid, uid);
    C.generation++;
    C.paused = paused;
    C.seek_to = start;
    C.seek_wait = true;
    C.base = start;
    C.base_speed = C.speed;
    C.dur = 0;
    C.ended = 0;
    wake_locked();
    C.session_start = (int)start;
    C.saved_pos = C.sent_pos = (int)start;
    report(!*uid ? PL_IDLE : paused ? PL_PAUSED : PL_BUFFERING, "");
    pthread_mutex_unlock(&ctl);
}

void player_play(const char *uid_in)
{
    char uid[UID_LEN];
    copy_str(uid, sizeof uid, uid_in);
    pthread_mutex_lock(&ctl);
    bool same = !strcmp(C.uid, uid);
    bool paused = C.paused;
    pthread_mutex_unlock(&ctl);
    if (same) {
        pthread_mutex_lock(&G.lock);
        Episode *e = store_episode(uid, NULL);
        if (e) {
            episode_download(e); /* restart a failed stream */
            if (e->dl == DL_QUEUED)
                download_prioritize(uid);
        }
        pthread_mutex_unlock(&G.lock);
        if (paused)
            player_toggle();
        return;
    }
    save_progress(true);
    double start = 0;
    pthread_mutex_lock(&G.lock);
    Episode *e = store_episode(uid, NULL);
    if (!e) {
        pthread_mutex_unlock(&G.lock);
        return;
    }
    start = e->position;
    if (e->duration > 0 && start >= e->duration - 5)
        start = 0;
    episode_download(e);
    if (e->dl != DL_DONE)
        download_prioritize(uid);
    copy_str(G.last_uid, sizeof G.last_uid, uid);
    G.dirty = 1;
    pthread_mutex_unlock(&G.lock);
    load(uid, start, false);
    store_save();
}

/* Show the last episode again, paused where it was left. */
void player_restore(void)
{
    char uid[UID_LEN] = "";
    double start = 0;
    pthread_mutex_lock(&G.lock);
    Episode *e = store_episode(G.last_uid, NULL);
    if (e) {
        copy_str(uid, sizeof uid, e->uid);
        start = e->position;
        if (e->duration > 0 && start >= e->duration - 5)
            start = 0;
    }
    pthread_mutex_unlock(&G.lock);
    if (*uid)
        load(uid, start, true);
}

/* While paused, move to progress synced from another device. Caller holds ctl. */
static void follow_synced_position(void)
{
    pthread_mutex_lock(&G.lock);
    Episode *e = store_episode(C.uid, NULL);
    if (e && !e->played && e->position > 0 && e->position != C.saved_pos &&
        (e->duration <= 0 || e->position < e->duration - 5)) {
        C.seek_to = e->position;
        C.seek_wait = true;
        C.saved_pos = C.sent_pos = C.session_start = e->position;
    }
    pthread_mutex_unlock(&G.lock);
}

void player_toggle(void)
{
    pthread_mutex_lock(&ctl);
    if (!*C.uid) {
        pthread_mutex_unlock(&ctl);
        if (*G.last_uid)
            player_play(G.last_uid);
        return;
    }
    C.paused = !C.paused;
    bool paused = C.paused;
    if (!paused) {
        pthread_mutex_lock(&G.lock);
        Episode *e = store_episode(C.uid, NULL);
        if (e && e->dl == DL_NONE) { /* retry a download that gave up */
            episode_download(e);
            download_prioritize(C.uid);
        }
        pthread_mutex_unlock(&G.lock);
        follow_synced_position();
    }
    if (!paused && C.dur > 0 && position_locked() >= C.dur - 1) {
        C.seek_to = 0; /* replay a finished episode */
        C.session_start = 0;
    }
    output_on = !paused;
    wake_locked();
    pthread_mutex_unlock(&ctl);
    if (paused) {
        save_progress(true);
        store_save();
    }
}

void player_stop(void)
{
    save_progress(true);
    load("", 0, false);
    output_on = 1;
}

void player_seek(double delta)
{
    pthread_mutex_lock(&ctl);
    if (*C.uid) {
        double t = (C.seek_to >= 0 ? C.seek_to : position_locked()) + delta;
        if (t < 0) t = 0;
        if (C.dur > 0 && t > C.dur - 2) t = C.dur > 2 ? C.dur - 2 : 0;
        C.seek_to = t;
        C.seek_wait = false;
        wake_locked();
    }
    pthread_mutex_unlock(&ctl);
}

void player_set_speed(float v)
{
    pthread_mutex_lock(&ctl);
    C.speed = v;
    wake_locked();
    pthread_mutex_unlock(&ctl);
    pthread_mutex_lock(&G.lock);
    G.speed = v;
    G.dirty = 1;
    pthread_mutex_unlock(&G.lock);
}

void player_cycle_sleep(void)
{
    static const int mins[] = {0, 15, 30, 45, 60, -1};
    pthread_mutex_lock(&ctl);
    C.sleep_choice = (C.sleep_choice + 1) % 6;
    int m = mins[C.sleep_choice];
    C.sleep_at = m > 0 ? time(NULL) + m * 60 : 0;
    C.sleep_end = m < 0;
    pthread_mutex_unlock(&ctl);
}

void player_info(PlayerInfo *o)
{
    pthread_mutex_lock(&ctl);
    o->state = C.state;
    if (C.paused && *C.uid && C.state != PL_IDLE)
        o->state = PL_PAUSED;
    copy_str(o->uid, sizeof o->uid, C.uid);
    o->pos = C.seek_to >= 0 ? C.seek_to : position_locked();
    o->dur = C.dur;
    o->speed = C.speed;
    o->sleep_left = C.sleep_end ? -1 : C.sleep_at ? (int)(C.sleep_at - time(NULL)) : 0;
    copy_str(o->message, sizeof o->message, C.message);
    pthread_mutex_unlock(&ctl);
}

/* Next downloaded, unplayed episode: the next newer one of the same show,
 * otherwise the newest from any show. Caller holds G.lock. */
static bool next_episode(const char *uid, char out[UID_LEN])
{
    Feed *f = NULL;
    Episode *cur = store_episode(uid, &f), *best = NULL;
    if (!cur)
        return false;
    for (int j = 0; j < f->n; j++) {
        Episode *e = f->eps[j];
        if (e != cur && e->dl == DL_DONE && !e->played && e->pub >= cur->pub &&
            (!best || e->pub < best->pub))
            best = e;
    }
    for (int i = 0; i < G.nfeeds && !best; i++)
        for (int j = 0; j < G.feeds[i]->n; j++) {
            Episode *e = G.feeds[i]->eps[j];
            if (e != cur && e->dl == DL_DONE && !e->played && (!best || e->pub > best->pub))
                best = e;
        }
    if (best)
        copy_str(out, UID_LEN, best->uid);
    return best != NULL;
}

/* Called regularly from the UI loop. */
void player_tick(void)
{
    static time_t last_save;
    time_t now = time(NULL);
    pthread_mutex_lock(&ctl);
    bool ended = C.ended;
    C.ended = 0;
    bool sleep_now = C.sleep_at && now >= C.sleep_at;
    bool stop_after = C.sleep_end;
    if (sleep_now || (ended && stop_after)) {
        C.sleep_at = 0;
        C.sleep_end = false;
        C.sleep_choice = 0;
    }
    bool paused = C.paused;
    PlayState st = C.state;
    char uid[UID_LEN];
    memcpy(uid, C.uid, sizeof uid);
    int started = C.session_start;
    output_on = !paused;
    if (paused && *uid && !ended)
        follow_synced_position();
    pthread_mutex_unlock(&ctl);

    if (sleep_now && !paused)
        player_toggle();

    if (ended) {
        char next[UID_LEN] = "";
        pthread_mutex_lock(&G.lock);
        Feed *f = NULL;
        Episode *e = store_episode(uid, &f);
        if (e) {
            int d = e->duration > 0 ? e->duration : 1;
            e->played = true;
            e->position = d;
            e->pos_ts = now_server();
            queue_action(f, e, "play", started);
            e->position = 0;
            if (G.cfg.auto_play_next && !stop_after && !next_episode(uid, next))
                next[0] = 0;
            if (G.cfg.auto_delete_played && !e->fav)
                episode_delete_file(f, e, true);
        }
        pthread_mutex_unlock(&G.lock);
        load("", 0, false);
        sync_request(false);
        if (*next)
            player_play(next);
        else
            player_restore(); /* keep the finished episode on screen */
        store_save();
    } else if (st == PL_PLAYING && now - last_save >= 15) {
        last_save = now;
        save_progress(false);
        store_save();
    }
}

void player_shutdown(void)
{
    save_progress(true);
    output_on = 0;
    SDL_CloseAudio();
    pthread_mutex_lock(&ctl);
    stop_thread = 1;
    wake_locked();
    pthread_mutex_unlock(&ctl);
    pthread_join(thread, NULL);
}

int player_underruns(void) { return underruns; }
unsigned long player_idle_naps(void) { return idle_naps; }
