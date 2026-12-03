/* Podcasts for Miyoo Mini Plus: screens and input. */
#include <SDL/SDL.h>
#include <SDL/SDL_ttf.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "app.h"

App G;

/* OnionOS button -> SDL key */
#define K_UP SDLK_UP
#define K_DOWN SDLK_DOWN
#define K_LEFT SDLK_LEFT
#define K_RIGHT SDLK_RIGHT
#define K_A SDLK_SPACE
#define K_B SDLK_LCTRL
#define K_X SDLK_LSHIFT
#define K_Y SDLK_LALT
#define K_L1 SDLK_e
#define K_R1 SDLK_t
#define K_L2 SDLK_TAB
#define K_R2 SDLK_BACKSPACE
#define K_SELECT SDLK_RCTRL
#define K_START SDLK_RETURN
#define K_MENU SDLK_ESCAPE

#define W 640
#define H 480
#define ROW 56
#define LIST_Y 52
#define VISIBLE 6
#define MAX_ROWS 600

enum { TAB_SHOWS, TAB_LATEST, TAB_ARCHIVE, TAB_DOWNLOADS, TAB_PLAYING, NTABS };
enum { OV_NONE, OV_MENU, OV_CONFIRM, OV_DETAILS };
enum { M_PLAY, M_DOWNLOAD, M_CANCEL, M_DELETE, M_PLAYED, M_UNPLAYED, M_DETAILS,
       M_ARCHIVE, M_UNARCHIVE,
       M_SYNC, M_DELETE_PLAYED, M_AUTONEXT, M_SLEEP, M_SPEED, M_ROTATE, M_QUIT };

static SDL_Surface *video, *screen;
static TTF_Font *font, *small, *big;
static int tab, overlay;
static int sel[NTABS], top[NTABS];
static char open_feed[URL_LEN]; /* show whose episodes are listed */
static int show_sel, show_top;

typedef struct { char uid[UID_LEN]; int feed; } Row;
static Row rows[MAX_ROWS];
static int nrows;

static struct { int id; char label[64]; } menu[12];
static int nmenu, msel;
static char menu_uid[UID_LEN], menu_title[160];
static char confirm_text[160];
static int confirm_action, scroll;
static bool screen_off, running = true;

static const SDL_Color WHITE = {240, 240, 245, 0}, GREY = {140, 145, 160, 0},
                       ACCENT = {90, 200, 250, 0}, WARN = {255, 190, 80, 0};

/* ---- drawing ---- */
static void fill(int x, int y, int w, int h, int r, int g, int b)
{
    SDL_Rect rc = {x, y, w, h};
    SDL_FillRect(screen, &rc, SDL_MapRGB(screen->format, r, g, b));
}

/* Draw one line, shortened with "..." to fit. Returns its width. */
static int text(TTF_Font *f, int x, int y, int maxw, SDL_Color c, const char *s)
{
    char buf[512];
    int w = 0, h;
    if (!s || !*s || maxw <= 0)
        return 0;
    copy_str(buf, sizeof buf - 4, s);
    size_t n = strlen(buf);
    while (n && ((unsigned char)buf[n - 1] & 0xc0) == 0x80 && strlen(s) > n)
        buf[--n] = 0;
    TTF_SizeUTF8(f, buf, &w, &h);
    if (w > maxw) {
        size_t lo = 0, hi = n;
        while (lo < hi) {
            size_t mid = (lo + hi + 1) / 2, cut = mid;
            while (cut && ((unsigned char)s[cut] & 0xc0) == 0x80) cut--;
            memcpy(buf, s, cut);
            strcpy(buf + cut, "...");
            TTF_SizeUTF8(f, buf, &w, &h);
            if (w <= maxw) lo = mid; else hi = mid - 1;
        }
        while (lo && ((unsigned char)s[lo] & 0xc0) == 0x80) lo--;
        memcpy(buf, s, lo);
        strcpy(buf + lo, "...");
    }
    SDL_Surface *t = TTF_RenderUTF8_Blended(f, buf, c);
    if (!t)
        return 0;
    SDL_Rect rc = {x, y, 0, 0};
    SDL_BlitSurface(t, NULL, screen, &rc);
    w = t->w;
    SDL_FreeSurface(t);
    return w;
}

static void textf(TTF_Font *f, int x, int y, int maxw, SDL_Color c, const char *fmt, ...)
{
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    text(f, x, y, maxw, c, buf);
}

static int width(TTF_Font *f, const char *s)
{
    int w = 0, h;
    TTF_SizeUTF8(f, s, &w, &h);
    return w;
}

/* Word-wrap; draws lines [skip, skip+max). Returns total line count. */
static int wrap(TTF_Font *f, int x, int y, int maxw, int lh, int skip, int max, SDL_Color c, const char *s)
{
    int line = 0;
    while (*s) {
        char buf[256];
        size_t n = 0, brk = 0;
        while (s[n] && n < sizeof buf - 5) {
            size_t step = 1;
            while (((unsigned char)s[n + step] & 0xc0) == 0x80) step++;
            memcpy(buf, s, n + step);
            buf[n + step] = 0;
            if (width(f, buf) > maxw) break;
            n += step;
            if (s[n] == ' ' || !s[n]) brk = n;
        }
        size_t take = !s[n] ? n : brk ? brk : n ? n : 1;
        if (line >= skip && line < skip + max) {
            memcpy(buf, s, take);
            buf[take] = 0;
            text(f, x, y + (line - skip) * lh, maxw, c, buf);
        }
        line++;
        s += take;
        while (*s == ' ') s++;
    }
    return line;
}

static void fmt_time(int s, char *out, size_t n)
{
    if (s < 0) s = 0;
    if (s >= 3600) snprintf(out, n, "%d:%02d:%02d", s / 3600, s / 60 % 60, s % 60);
    else snprintf(out, n, "%d:%02d", s / 60, s % 60);
}

static int battery(void)
{
    int v = -1;
    FILE *f = fopen("/tmp/percBat", "r");
    if (f) {
        if (fscanf(f, "%d", &v) != 1) v = -1;
        fclose(f);
    }
    return v;
}

/* ---- list contents (G.lock held) ---- */
typedef struct { time_t pub; Row row; } Sortable;
static int sortable_cmp(const void *a, const void *b)
{
    const Sortable *x = a, *y = b;
    return x->pub < y->pub ? 1 : x->pub > y->pub ? -1 : 0;
}

static void build_rows(void)
{
    nrows = 0;
    if (tab == TAB_SHOWS) {
        if (*open_feed) {
            Feed *f = store_feed(open_feed, false);
            if (!f) {
                open_feed[0] = 0;
                build_rows();
                return;
            }
            for (int j = 0; j < f->n && nrows < MAX_ROWS; j++)
                copy_str(rows[nrows++].uid, UID_LEN, f->eps[j]->uid);
        } else {
            for (int i = 0; i < G.nfeeds && nrows < MAX_ROWS; i++) {
                rows[nrows].uid[0] = 0;
                rows[nrows++].feed = i;
            }
        }
    } else if (tab != TAB_PLAYING) {
        int total = 0, n = 0;
        for (int i = 0; i < G.nfeeds; i++)
            total += G.feeds[i]->n;
        Sortable *all = malloc((total + 1) * sizeof *all);
        for (int i = 0; i < G.nfeeds; i++)
            for (int j = 0; j < G.feeds[i]->n; j++) {
                Episode *e = G.feeds[i]->eps[j];
                if (tab == TAB_DOWNLOADS && e->dl == DL_NONE && !e->have)
                    continue;
                if (tab == TAB_ARCHIVE && !e->fav)
                    continue;
                /* the Archive lists the most recently added first */
                all[n].pub = tab == TAB_ARCHIVE ? e->fav_ts : e->pub;
                copy_str(all[n++].row.uid, UID_LEN, e->uid);
            }
        qsort(all, n, sizeof *all, sortable_cmp);
        int limit = tab == TAB_LATEST && n > 150 ? 150 : n > MAX_ROWS ? MAX_ROWS : n;
        for (int i = 0; i < limit; i++)
            rows[nrows++] = all[i].row;
        free(all);
    }
    if (sel[tab] >= nrows) sel[tab] = nrows - 1;
    if (sel[tab] < 0) sel[tab] = 0;
    if (sel[tab] < top[tab]) top[tab] = sel[tab];
    if (sel[tab] >= top[tab] + VISIBLE) top[tab] = sel[tab] - VISIBLE + 1;
}

/* Follow the selected episode if the list re-sorts under the cursor. */
static void rebuild_keeping_selection(void)
{
    static char last_uid[UID_LEN];
    static int last_tab = -1, last_sel = -1;
    static char last_feed[URL_LEN];
    bool same_view = last_tab == tab && last_sel == sel[tab] && !strcmp(last_feed, open_feed);
    build_rows();
    if (same_view && *last_uid)
        for (int i = 0; i < nrows; i++)
            if (!strcmp(rows[i].uid, last_uid)) {
                sel[tab] = i;
                build_rows();
                break;
            }
    last_tab = tab;
    last_sel = sel[tab];
    copy_str(last_feed, sizeof last_feed, open_feed);
    copy_str(last_uid, sizeof last_uid, nrows && tab != TAB_PLAYING ? rows[sel[tab]].uid : "");
}

static void draw_episode(int y, const char *uid, const PlayerInfo *p)
{
    Feed *f = NULL;
    Episode *e = store_episode(uid, &f);
    if (!e) return;
    bool current = !strcmp(p->uid, uid);
    const char *mark = current ? (p->state == PL_PAUSED ? "||" : ">") : e->played ? "" : "*";
    text(font, 14, y + 5, 22, current ? WARN : ACCENT, mark);
    text(font, 38, y + 4, W - 52, e->played && !current ? GREY : WHITE, e->title);

    char info[256] = "", date[24] = "", len[24] = "";
    if (e->pub) {
        struct tm tm;
        localtime_r(&e->pub, &tm);
        strftime(date, sizeof date, "%b %d", &tm);
    }
    if (e->duration) fmt_time(e->duration, len, sizeof len);
    const char *show = (tab == TAB_SHOWS) ? "" : f->title;
    char progress[48] = "";
    if (e->played) copy_str(progress, sizeof progress, "  played");
    else if (e->position > 0) {
        char at[24];
        fmt_time(e->position, at, sizeof at);
        snprintf(progress, sizeof progress, "  at %s", at);
    }
    snprintf(info, sizeof info, "%s%s  %s%s%s%.60s", e->fav ? "\xe2\x98\x85 " : "", date, len,
             progress, *show ? "  " : "", show);

    char state[128] = "";
    SDL_Color sc = ACCENT;
    if (e->dl == DL_DONE) copy_str(state, sizeof state, "downloaded");
    else if (e->dl == DL_ACTIVE) {
        if (e->total > 0) snprintf(state, sizeof state, "downloading %d%%", (int)(e->have * 100 / e->total));
        else snprintf(state, sizeof state, "downloading %.1f MB", e->have / 1048576.0);
    } else if (e->dl == DL_QUEUED) {
        if (e->retry_at > time(NULL)) {
            snprintf(state, sizeof state, "retry in %lds", (long)(e->retry_at - time(NULL)));
            sc = WARN;
        } else copy_str(state, sizeof state, "queued");
    } else if (*e->note) {
        copy_str(state, sizeof state, "failed");
        sc = WARN;
    }
    int sw = *state ? width(small, state) : 0;
    text(small, 38, y + 31, W - 66 - sw, GREY, info);
    text(small, W - 14 - sw, y + 31, sw + 4, sc, state);
}

static void draw_list(const PlayerInfo *p)
{
    if (!nrows) {
        const char *msg = tab == TAB_ARCHIVE ? "Your Archive is empty. Press X on an episode and choose Add to Archive."
                        : tab == TAB_DOWNLOADS ? "Nothing downloaded. Press Y on an episode to download it."
                        : !*G.cfg.username ? "Edit App/Podcasts/config.ini on your computer to add your gpodder login."
                        : sync_busy() ? "Syncing..." : "No podcasts yet. Press START and choose Sync now.";
        wrap(font, 40, 180, W - 80, 32, 0, 4, GREY, msg);
        return;
    }
    for (int i = top[tab]; i < nrows && i < top[tab] + VISIBLE; i++) {
        int y = LIST_Y + (i - top[tab]) * ROW;
        if (i == sel[tab]) fill(6, y, W - 12, ROW - 2, 40, 52, 78);
        if (*rows[i].uid) {
            draw_episode(y, rows[i].uid, p);
        } else {
            Feed *f = G.feeds[rows[i].feed];
            int unplayed = 0, dl = 0;
            for (int j = 0; j < f->n; j++) {
                unplayed += !f->eps[j]->played;
                dl += f->eps[j]->dl == DL_DONE;
            }
            text(font, 20, y + 4, W - 40, WHITE, *f->title ? f->title : "(not loaded yet)");
            if (*f->error) textf(small, 20, y + 31, W - 40, WARN, "Could not refresh: %s", f->error);
            else textf(small, 20, y + 31, W - 40, GREY, "%d unplayed  %d downloaded", unplayed, dl);
        }
    }
    if (nrows > VISIBLE) {
        int h = VISIBLE * ROW, bar = h * VISIBLE / nrows;
        if (bar < 12) bar = 12;
        fill(W - 4, LIST_Y + (h - bar) * top[tab] / (nrows - VISIBLE), 3, bar, 90, 100, 130);
    }
}

static void draw_playing(const PlayerInfo *p)
{
    Feed *f = NULL;
    Episode *e = store_episode(p->uid, &f);
    if (!e) {
        wrap(font, 40, 180, W - 80, 32, 0, 4, GREY,
             *G.last_uid ? "Nothing playing. Press A to resume your last episode."
                         : "Nothing playing. Pick an episode and press A.");
        return;
    }
    textf(small, 30, 58, W - 60, ACCENT, "%s%s", e->fav ? "\xe2\x98\x85 " : "", f->title);
    wrap(big, 30, 82, W - 60, 36, 0, 3, WHITE, e->title);

    const char *state = p->state == PL_PLAYING ? "Playing" : p->state == PL_BUFFERING ? "Buffering" : "Paused";
    text(font, 30, 200, 200, WARN, state);
    if (*p->message) text(small, 30, 230, W - 60, GREY, p->message);

    fill(30, 276, W - 60, 10, 50, 55, 70);
    if (p->dur > 0) {
        if (e->dl != DL_DONE && e->total > 0)
            fill(30, 276, (int)((W - 60) * (double)e->have / e->total), 10, 80, 90, 115);
        double frac = p->pos / p->dur;
        if (frac > 1) frac = 1;
        fill(30, 276, (int)((W - 60) * frac), 10, 90, 200, 250);
        fill(27 + (int)((W - 60) * frac), 270, 7, 22, 240, 240, 245);
    }
    char a[24], b[24] = "--:--", left[32] = "";
    fmt_time((int)p->pos, a, sizeof a);
    if (p->dur > 0) {
        fmt_time((int)p->dur, b, sizeof b);
        fmt_time((int)((p->dur - p->pos) / p->speed), left + 1, sizeof left - 1);
        left[0] = '-';
    }
    text(font, 30, 296, 200, WHITE, a);
    text(font, W - 30 - width(font, b), 296, 200, WHITE, b);
    text(small, (W - width(small, left)) / 2, 301, 200, GREY, left);

    char sleep[48] = "off";
    if (p->sleep_left < 0) copy_str(sleep, sizeof sleep, "end of episode");
    else if (p->sleep_left > 0) snprintf(sleep, sizeof sleep, "%d min", (p->sleep_left + 59) / 60);
    char dl[48];
    if (e->dl == DL_DONE) copy_str(dl, sizeof dl, "downloaded");
    else if (e->total > 0) snprintf(dl, sizeof dl, "downloading %d%%", (int)(e->have * 100 / e->total));
    else copy_str(dl, sizeof dl, "streaming");
    textf(font, 30, 348, W - 60, GREY, "Speed %.2gx    Sleep %s    %s", p->speed, sleep, dl);
}

static void render(void)
{
    PlayerInfo p;
    player_info(&p);
    pthread_mutex_lock(&G.lock);
    rebuild_keeping_selection();

    fill(0, 0, W, H, 16, 18, 26);
    static const char *names[NTABS] = {"Podcasts", "Latest", "Archive", "Downloads", "Playing"};
    int x = 14;
    for (int i = 0; i < NTABS; i++) {
        int w = width(font, names[i]);
        text(font, x, 10, w + 4, i == tab ? WHITE : GREY, names[i]);
        if (i == tab) fill(x, 42, w, 3, 90, 200, 250);
        x += w + 24;
    }
    int bat = battery();
    if (bat >= 0 && bat <= 100) textf(small, W - 62, 14, 60, GREY, "%d%%", bat);
    else if (bat > 100) text(small, W - 62, 14, 60, GREY, "chg");

    if (tab == TAB_PLAYING) draw_playing(&p);
    else draw_list(&p);

    /* mini player + status */
    fill(0, 392, W, 88, 26, 30, 42);
    Episode *cur = store_episode(p.uid, NULL);
    if (cur && tab != TAB_PLAYING) {
        char a[24], b[24];
        fmt_time((int)p.pos, a, sizeof a);
        fmt_time((int)p.dur, b, sizeof b);
        textf(small, 14, 398, W - 28, WHITE, "%s %s / %s  %s", p.state == PL_PLAYING ? ">" : p.state == PL_BUFFERING ? "..." : "||",
              a, b, cur->title);
    }
    text(small, 14, 424, W - 28, ACCENT, G.status);
    const char *hint = tab == TAB_PLAYING
        ? "A play  L/R skip  UP/DN 5 min  X speed  Y sleep  START archive"
        : tab == TAB_SHOWS && !*open_feed ? "A open  L1/R1 tabs  START menu  SELECT screen off"
        : "A play  X options  Y download/delete  L2/R2 skip  B back";
    text(small, 14, 451, W - 28, GREY, hint);

    if (overlay == OV_MENU) {
        int h = 56 + nmenu * 34, y = (H - h) / 2;
        fill(78, y - 3, 484, h + 6, 90, 200, 250);
        fill(81, y, 478, h, 24, 28, 40);
        text(small, 100, y + 12, 440, ACCENT, menu_title);
        for (int i = 0; i < nmenu; i++) {
            if (i == msel) fill(90, y + 44 + i * 34, 460, 32, 50, 66, 100);
            text(font, 104, y + 45 + i * 34, 430, WHITE, menu[i].label);
        }
    } else if (overlay == OV_CONFIRM) {
        fill(58, 137, 524, 206, 255, 190, 80);
        fill(61, 140, 518, 200, 24, 28, 40);
        wrap(font, 84, 164, 472, 32, 0, 3, WHITE, confirm_text);
        text(font, 84, 290, 460, GREY, "A  Yes        B  No");
    } else if (overlay == OV_DETAILS) {
        Episode *e = store_episode(menu_uid, NULL);
        fill(0, 0, W, H, 16, 18, 26);
        if (e) {
            int used = wrap(font, 20, 14, W - 40, 30, 0, 3, WHITE, e->title);
            int y = 14 + (used > 3 ? 3 : used) * 30 + 12;
            if (*e->note) { text(small, 20, y, W - 40, WARN, e->note); y += 28; }
            int max = (440 - y) / 26;
            int total = wrap(small, 20, y, W - 40, 26, scroll, max, GREY,
                             *e->desc ? e->desc : "No description.");
            if (scroll > total - max) scroll = total - max > 0 ? total - max : 0;
        }
        text(small, 20, 451, W - 40, GREY, "UP/DOWN scroll   B back");
    }
    pthread_mutex_unlock(&G.lock);

    if (G.cfg.rotate) { /* for panels that show the picture upside down */
        SDL_LockSurface(screen);
        for (int y = 0; y < H / 2; y++) {
            uint32_t *a = (uint32_t *)((uint8_t *)screen->pixels + y * screen->pitch);
            uint32_t *b = (uint32_t *)((uint8_t *)screen->pixels + (H - 1 - y) * screen->pitch);
            for (int i = 0; i < W; i++) {
                uint32_t t = a[i];
                a[i] = b[W - 1 - i];
                b[W - 1 - i] = t;
            }
        }
        SDL_UnlockSurface(screen);
    }
    SDL_BlitSurface(screen, NULL, video, NULL);
    SDL_Flip(video);
}

/* ---- actions ---- */
static void set_screen(bool on)
{
    screen_off = !on;
    FILE *f = fopen("/sys/class/pwm/pwmchip0/pwm0/enable", "w");
    if (f) {
        fputs(on ? "1" : "0", f);
        fclose(f);
    }
}

static void cycle_speed(void)
{
    static const float s[] = {1.0f, 1.2f, 1.4f, 1.6f, 1.8f, 2.0f, 0.8f};
    PlayerInfo p;
    player_info(&p);
    int i = 0;
    while (i < 7 && (p.speed < s[i] - 0.05f || p.speed > s[i] + 0.05f)) i++;
    player_set_speed(s[(i + 1) % 7]);
}

static void toggle_download(const char *uid, bool confirm)
{
    pthread_mutex_lock(&G.lock);
    Episode *e = store_episode(uid, NULL);
    if (!e) {
        pthread_mutex_unlock(&G.lock);
        return;
    }
    if (e->dl == DL_NONE) {
        episode_download(e);
        pthread_mutex_unlock(&G.lock);
        return;
    }
    bool done = e->dl == DL_DONE;
    copy_str(menu_uid, sizeof menu_uid, uid);
    if (confirm) {
        char name[72];
        copy_str(name, sizeof name, e->title);
        if (strlen(e->title) >= sizeof name) {
            size_t n = sizeof name - 4;
            while (n && ((unsigned char)name[n] & 0xc0) == 0x80) n--;
            strcpy(name + n, "...");
        }
        snprintf(confirm_text, sizeof confirm_text, "%s \"%s\"?",
                 done ? "Delete the download of" : "Cancel downloading", name);
        confirm_action = M_DELETE;
        overlay = OV_CONFIRM;
    }
    pthread_mutex_unlock(&G.lock);
}

static void remove_download(const char *uid)
{
    PlayerInfo p;
    player_info(&p);
    if (!strcmp(p.uid, uid))
        player_stop();
    pthread_mutex_lock(&G.lock);
    Feed *f = NULL;
    Episode *e = store_episode(uid, &f);
    if (e) {
        if (e->dl == DL_DONE) episode_delete_file(f, e, true);
        else download_cancel(uid);
    }
    pthread_mutex_unlock(&G.lock);
    sync_request(false);
    store_save();
}

static void add_item(int id, const char *label)
{
    menu[nmenu].id = id;
    copy_str(menu[nmenu++].label, sizeof menu[0].label, label);
}

static void open_episode_menu(const char *uid)
{
    pthread_mutex_lock(&G.lock);
    Episode *e = store_episode(uid, NULL);
    if (e) {
        nmenu = msel = 0;
        copy_str(menu_uid, sizeof menu_uid, uid);
        copy_str(menu_title, sizeof menu_title, e->title);
        add_item(M_PLAY, "Play");
        if (e->dl == DL_NONE) add_item(M_DOWNLOAD, "Download");
        else add_item(e->dl == DL_DONE ? M_DELETE : M_CANCEL,
                      e->dl == DL_DONE ? "Delete download" : "Cancel download");
        if (e->dl == DL_NONE && e->have) add_item(M_CANCEL, "Delete partial file");
        add_item(e->played ? M_UNPLAYED : M_PLAYED, e->played ? "Mark as unplayed" : "Mark as played");
        add_item(e->fav ? M_UNARCHIVE : M_ARCHIVE,
                 e->fav ? "Remove from Archive" : "Add to Archive");
        add_item(M_DETAILS, "Description");
        overlay = OV_MENU;
    }
    pthread_mutex_unlock(&G.lock);
}

static void open_main_menu(void)
{
    PlayerInfo p;
    player_info(&p);
    char label[64];
    nmenu = msel = 0;
    menu_uid[0] = 0;
    struct statvfs v;
    if (!statvfs(G.root, &v))
        snprintf(menu_title, sizeof menu_title, "Menu  -  %.1f GB free on SD card",
                 (double)v.f_bavail * v.f_frsize / 1073741824.0);
    else
        copy_str(menu_title, sizeof menu_title, "Menu");
    /* on the Playing tab the menu can also archive the current episode */
    if (tab == TAB_PLAYING && *p.uid) {
        pthread_mutex_lock(&G.lock);
        Episode *e = store_episode(p.uid, NULL);
        if (e) {
            copy_str(menu_uid, sizeof menu_uid, e->uid);
            add_item(e->fav ? M_UNARCHIVE : M_ARCHIVE,
                     e->fav ? "Remove from Archive" : "Add to Archive");
        }
        pthread_mutex_unlock(&G.lock);
    }
    add_item(M_SYNC, "Sync now");
    add_item(M_DELETE_PLAYED, "Delete all played downloads");
    snprintf(label, sizeof label, "Auto-play next: %s", G.cfg.auto_play_next ? "on" : "off");
    add_item(M_AUTONEXT, label);
    snprintf(label, sizeof label, "Playback speed: %.2gx", p.speed);
    add_item(M_SPEED, label);
    if (p.sleep_left < 0) copy_str(label, sizeof label, "Sleep timer: end of episode");
    else if (p.sleep_left > 0) snprintf(label, sizeof label, "Sleep timer: %d min", (p.sleep_left + 59) / 60);
    else copy_str(label, sizeof label, "Sleep timer: off");
    add_item(M_SLEEP, label);
    add_item(M_ROTATE, "Rotate screen 180");
    add_item(M_QUIT, "Quit");
    overlay = OV_MENU;
}

/* Remember choices made in the menu. */
static void save_prefs(void)
{
    char path[600];
    snprintf(path, sizeof path, "%s/data/prefs", G.root);
    FILE *f = fopen(path, "w");
    if (f) {
        fprintf(f, "%d %d\n", G.cfg.rotate, G.cfg.auto_play_next);
        fclose(f);
    }
}

static void load_prefs(void)
{
    char path[600];
    int r, a;
    snprintf(path, sizeof path, "%s/data/prefs", G.root);
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d %d", &r, &a) == 2) {
            G.cfg.rotate = r;
            G.cfg.auto_play_next = a;
        }
        fclose(f);
    }
}

static void run_item(int id)
{
    int keep = msel;
    overlay = OV_NONE;
    switch (id) {
    case M_PLAY: player_play(menu_uid); tab = TAB_PLAYING; break;
    case M_DOWNLOAD: case M_CANCEL: case M_DELETE:
        toggle_download(menu_uid, id != M_DOWNLOAD); break;
    case M_PLAYED: case M_UNPLAYED: {
        PlayerInfo p;
        player_info(&p);
        bool current = !strcmp(p.uid, menu_uid);
        if (current) player_stop();
        pthread_mutex_lock(&G.lock);
        Feed *f = NULL;
        Episode *e = store_episode(menu_uid, &f);
        if (e) episode_set_played(f, e, id == M_PLAYED);
        pthread_mutex_unlock(&G.lock);
        if (current) player_restore();
        sync_request(false);
        store_save();
        break;
    }
    case M_ARCHIVE: case M_UNARCHIVE: {
        pthread_mutex_lock(&G.lock);
        Episode *e = store_episode(menu_uid, NULL);
        if (e) episode_set_archived(e, id == M_ARCHIVE);
        pthread_mutex_unlock(&G.lock);
        set_status(id == M_ARCHIVE ? "Added to Archive" : "Removed from Archive");
        store_save();
        sync_request_archive();
        break;
    }
    case M_DETAILS: overlay = OV_DETAILS; scroll = 0; break;
    case M_SYNC: sync_request(true); break;
    case M_DELETE_PLAYED:
        copy_str(confirm_text, sizeof confirm_text, "Delete finished downloads? Archived episodes are kept.");
        confirm_action = M_DELETE_PLAYED;
        overlay = OV_CONFIRM;
        break;
    case M_AUTONEXT: case M_ROTATE: case M_SPEED: case M_SLEEP:
        if (id == M_AUTONEXT) G.cfg.auto_play_next = !G.cfg.auto_play_next;
        if (id == M_ROTATE) G.cfg.rotate = !G.cfg.rotate;
        if (id == M_SPEED) cycle_speed();
        if (id == M_SLEEP) player_cycle_sleep();
        save_prefs();
        open_main_menu(); /* stay in the menu */
        msel = keep;
        break;
    case M_QUIT: running = false; break;
    }
}

static void move(int d, int n, int *s)
{
    if (!n) return;
    int v = *s + d;
    if (d == 1 || d == -1) v = (v + n) % n;
    *s = v < 0 ? 0 : v >= n ? n - 1 : v;
}

static void handle(SDLKey k)
{
    if (overlay == OV_MENU) {
        if (k == K_UP) move(-1, nmenu, &msel);
        else if (k == K_DOWN) move(1, nmenu, &msel);
        else if (k == K_A) run_item(menu[msel].id);
        else if (k == K_B || k == K_START || k == K_X || k == K_MENU) overlay = OV_NONE;
        return;
    }
    if (overlay == OV_CONFIRM) {
        if (k == K_A) {
            overlay = OV_NONE;
            if (confirm_action == M_DELETE) remove_download(menu_uid);
            else {
                PlayerInfo p;
                player_info(&p);
                pthread_mutex_lock(&G.lock);
                Episode *e = store_episode(p.uid, NULL);
                bool playing_played = e && e->played && !e->fav;
                pthread_mutex_unlock(&G.lock);
                if (playing_played) player_stop();
                pthread_mutex_lock(&G.lock);
                int n = delete_played_downloads();
                pthread_mutex_unlock(&G.lock);
                set_status("Deleted %d download%s", n, n == 1 ? "" : "s");
                sync_request(false);
                store_save();
            }
        } else if (k == K_B || k == K_MENU) overlay = OV_NONE;
        return;
    }
    if (overlay == OV_DETAILS) {
        if (k == K_UP && scroll) scroll--;
        else if (k == K_DOWN) scroll++;
        else if (k == K_B || k == K_A || k == K_MENU) overlay = OV_NONE;
        return;
    }

    if (k == K_L1) tab = (tab + NTABS - 1) % NTABS;
    else if (k == K_R1) tab = (tab + 1) % NTABS;
    else if (k == K_L2) player_seek(-G.cfg.skip_back);
    else if (k == K_R2) player_seek(G.cfg.skip_forward);
    else if (k == K_START) open_main_menu();
    else if (k == K_MENU) {
        nmenu = 0;
        add_item(M_QUIT, "Quit");
        add_item(-1, "Keep listening");
        copy_str(menu_title, sizeof menu_title, "Quit Podcasts?");
        msel = 0;
        overlay = OV_MENU;
    } else if (tab == TAB_PLAYING) {
        if (k == K_A) player_toggle();
        else if (k == K_LEFT) player_seek(-G.cfg.skip_back);
        else if (k == K_RIGHT) player_seek(G.cfg.skip_forward);
        else if (k == K_UP) player_seek(300);
        else if (k == K_DOWN) player_seek(-300);
        else if (k == K_X) cycle_speed();
        else if (k == K_Y) player_cycle_sleep();
        else if (k == K_B) tab = TAB_SHOWS;
    } else {
        pthread_mutex_lock(&G.lock);
        build_rows();
        Row row = {{0}, 0};
        bool has = nrows > 0;
        if (has) row = rows[sel[tab]];
        char feed[URL_LEN] = "";
        if (has && !*row.uid) copy_str(feed, sizeof feed, G.feeds[row.feed]->url);
        pthread_mutex_unlock(&G.lock);

        if (k == K_UP) move(-1, nrows, &sel[tab]);
        else if (k == K_DOWN) move(1, nrows, &sel[tab]);
        else if (k == K_LEFT) move(-VISIBLE, nrows, &sel[tab]);
        else if (k == K_RIGHT) move(VISIBLE, nrows, &sel[tab]);
        else if (k == K_B && tab == TAB_SHOWS && *open_feed) {
            open_feed[0] = 0;
            sel[tab] = show_sel;
            top[tab] = show_top;
        } else if (k == K_A && has && *feed) {
            show_sel = sel[tab];
            show_top = top[tab];
            copy_str(open_feed, sizeof open_feed, feed);
            sel[tab] = top[tab] = 0;
        } else if (k == K_A && has) {
            player_play(row.uid);
            tab = TAB_PLAYING;
        } else if (k == K_X && has && *row.uid) open_episode_menu(row.uid);
        else if (k == K_Y && has && *row.uid) toggle_download(row.uid, true);
    }
}

#ifdef TEST_HOOKS
#include "../test/hooks.inc"
#endif

static void on_signal(int s) { (void)s; running = false; }

int main(void)
{
    if (!getcwd(G.root, sizeof G.root))
        return 1;
    char path[600];
    snprintf(path, sizeof path, "%s/data", G.root);
    mkdir(path, 0755);
    snprintf(path, sizeof path, "%s/downloads", G.root);
    mkdir(path, 0755);
    pthread_mutex_init(&G.lock, NULL);
    config_load();
    load_prefs();
    store_load();
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) < 0 && SDL_Init(SDL_INIT_VIDEO) < 0) {
        log_msg("SDL: %s", SDL_GetError());
        return 1;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    SDL_ShowCursor(SDL_DISABLE);
    SDL_EnableKeyRepeat(350, 90);
    video = SDL_SetVideoMode(W, H, 32, SDL_HWSURFACE);
    screen = video ? SDL_CreateRGBSurface(SDL_HWSURFACE, W, H, 32, 0, 0, 0, 0) : NULL;
    if (!screen || TTF_Init() < 0 || !(font = TTF_OpenFont("font.ttf", 22)) ||
        !(small = TTF_OpenFont("font.ttf", 18)) || !(big = TTF_OpenFont("font.ttf", 28))) {
        log_msg("display/font setup failed: %s", SDL_GetError());
        return 1;
    }
    net_init();
    if (!player_init())
        set_status("Audio could not be opened - see log.txt");
    player_restore();
    if (*G.last_uid && store_episode(G.last_uid, NULL))
        tab = TAB_PLAYING;
    download_start_thread();
    sync_start_thread();
    sync_request(true);

    bool select_alone = false, awake = false;
    Uint32 last_draw = 0;
    while (running) {
        SDL_Event ev;
        bool redraw = false;
#ifdef TEST_HOOKS
        test_step();
#endif
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) running = false;
            if (ev.type == SDL_KEYDOWN) {
                SDLKey k = ev.key.keysym.sym;
                if (k == K_SELECT) { select_alone = true; continue; }
                select_alone = false; /* SELECT+L2/R2 is Onion's brightness */
                if (screen_off) {
                    /* keep L2/R2 usable as blind skip buttons */
                    if (k == K_L2) player_seek(-G.cfg.skip_back);
                    else if (k == K_R2) player_seek(G.cfg.skip_forward);
                    else if (k == K_A || k == K_B) set_screen(true);
                } else if (!(SDL_GetKeyState(NULL)[K_SELECT])) {
                    handle(k);
                }
                redraw = true;
            }
            if (ev.type == SDL_KEYUP && ev.key.keysym.sym == K_SELECT && select_alone) {
                set_screen(screen_off);
                select_alone = false;
                redraw = true;
            }
        }
        player_tick();
        static Uint32 last_save;
        if (G.dirty && SDL_GetTicks() - last_save >= 20000) {
            last_save = SDL_GetTicks();
            store_save();
        }

        /* OnionOS auto-sleep is held off only while we are busy */
        PlayerInfo p;
        player_info(&p);
        Uint32 tick = SDL_GetTicks();
        static bool downloading;
        static Uint32 last_scan;
        if (!screen_off || tick - last_scan >= 1000) { /* walking every episode isn't free */
            last_scan = tick;
            pthread_mutex_lock(&G.lock);
            downloading = false;
            for (int i = 0; i < G.nfeeds && !downloading; i++)
                for (int j = 0; j < G.feeds[i]->n && !downloading; j++)
                    downloading = G.feeds[i]->eps[j]->dl == DL_ACTIVE;
            pthread_mutex_unlock(&G.lock);
        }

        /* Screen off and playing: let the sync wait, and slow the CPU if that is
         * safe. Back to normal at once when anything changes. */
        static Uint32 low_since;
        static int low_underruns;
        static bool cpu_blocked;
        bool playing = p.state == PL_PLAYING;
        G.quiet = screen_off && playing;
        bool want_low = G.cfg.screen_off_mhz > 0 && !cpu_blocked && screen_off && playing &&
                        p.speed > 0.99f && p.speed < 1.01f; /* time stretching needs the speed */
        if (!want_low) {
            low_since = 0;
            power_restore_cpu();
        } else if (!power_is_lowered()) {
            if (!low_since)
                low_since = tick;
            else if (tick - low_since >= 5000 && power_lower_cpu(G.cfg.screen_off_mhz))
                low_underruns = player_underruns();
        } else if (player_underruns() != low_underruns) {
            /* the audio ran dry at the lower clock: don't do this again this session */
            power_restore_cpu();
            cpu_blocked = true;
            log_msg("power: audio underrun at the lower clock, not lowering it again");
        }

        bool busy = p.state == PL_PLAYING || p.state == PL_BUFFERING || downloading || sync_busy();
        if (busy != awake) {
            awake = busy;
            if (busy) { FILE *f = fopen("/tmp/stay_awake", "w"); if (f) fclose(f); }
            else unlink("/tmp/stay_awake");
        }

        Uint32 now = SDL_GetTicks();
        if (!screen_off && (redraw || now - last_draw >= 500)) {
            render();
            last_draw = now;
        }
        SDL_Delay(screen_off ? 120 : 25);
    }

    power_restore_cpu();
    G.quiet = false;
    if (screen_off) set_screen(true);
    fill(0, 0, W, H, 16, 18, 26);
    text(font, 240, 220, 300, WHITE, "Saving...");
    SDL_BlitSurface(screen, NULL, video, NULL);
    SDL_Flip(video);

    player_shutdown();
    G.quit = 2; /* abort transfers in progress */
    sync_join();
    download_join();
    G.quit = 1;
    sync_flush_blocking();
    store_save();
    unlink("/tmp/stay_awake");
    TTF_Quit();
    SDL_Quit();
    return 0;
}
