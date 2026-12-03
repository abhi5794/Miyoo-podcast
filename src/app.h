/* Podcasts for Miyoo Mini Plus - shared declarations */
#ifndef APP_H
#define APP_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "cJSON.h"

#define UID_LEN 17
#define URL_LEN 1024

typedef struct {
    char server[256], username[128], password[128], device[64];
    char feed_filter[256];
    int skip_back, skip_forward, max_episodes, sync_minutes;
    int auto_play_next, auto_delete_played, verify_tls, rotate;
    int screen_off_mhz;    /* CPU clock while playing with the screen off; 0 = leave alone */
} Config;

typedef enum { DL_NONE = 0, DL_QUEUED, DL_ACTIVE, DL_DONE } DlState;

typedef struct {
    char uid[UID_LEN];
    char *title, *url, *guid, *desc;
    time_t pub;
    int duration, position; /* seconds */
    time_t pos_ts;          /* when position/played last changed (server time) */
    bool played;
    bool fav;              /* in the Archive */
    time_t fav_ts;         /* last Archive change; 0 = never archived */
    DlState dl;
    long long have, total; /* bytes */
    time_t retry_at;       /* local clock */
    int failures;
    char note[96];         /* last download problem */
    bool seen;             /* scratch: present in latest feed */
} Episode;

typedef struct {
    char *url, *title, *error;
    Episode **eps;
    int n, cap;
} Feed;

typedef struct {
    pthread_mutex_t lock;
    Config cfg;
    char root[512];
    Feed **feeds;
    int nfeeds;
    cJSON *pending;        /* episode actions waiting for upload */
    double since;          /* gpodder episode-action cursor */
    long clock_offset;     /* server time - local time */
    bool device_registered;
    float speed;
    char last_uid[UID_LEN];
    char status[160];
    volatile int quit;
    volatile bool quiet;   /* screen off and playing: skip automatic syncs */
    volatile int dirty;    /* state needs saving */
} App;

extern App G;

/* util.c */
void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void set_status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
char *xstrdup(const char *s);
void copy_str(char *dst, size_t n, const char *src);
void replace_str(char **dst, const char *src);
void make_uid(char out[UID_LEN], const char *a, const char *b);
void url_normalize(const char *url, char *out, size_t n);
time_t now_server(void);
time_t utc_epoch(int y, int mo, int d, int h, int mi, int s);
time_t parse_date(const char *s);
void format_iso(time_t t, char *out, size_t n);
void config_load(void);

/* store.c */
void store_load(void);
void store_save(void);
Feed *store_feed(const char *url, bool create);
void store_remove_feed(int index);
Episode *feed_add_episode(Feed *f);
void episode_free(Episode *e);
Episode *store_episode(const char *uid, Feed **feed_out);
void episode_path(const Episode *e, bool part, char *out, size_t n);
void queue_action(const Feed *f, const Episode *e, const char *action, int started);
void episode_download(Episode *e);
void episode_delete_file(Feed *f, Episode *e, bool report);
void episode_set_played(Feed *f, Episode *e, bool played);
int delete_played_downloads(void);
void episode_set_archived(Episode *e, bool on);
Episode *store_match(const char *podcast, const char *url, const char *guid);

/* feed.c */
int feed_parse(Feed *f, const char *xml);

/* net.c */
typedef struct {
    long code;
    char *body;
    size_t len;
    char error[128];
} Response;
void net_init(void);
Response http_request(const char *url, const char *post_json, bool auth, long timeout);
void response_free(Response *r);
void download_start_thread(void);
void download_join(void);
void download_prioritize(const char *uid);
void download_cancel(const char *uid);

/* gpodder.c */
void sync_start_thread(void);
void sync_join(void);
void sync_request(bool full);
void sync_request_archive(void);
bool sync_busy(void);
void sync_apply_actions(const cJSON *actions);
void sync_flush_blocking(void);

/* player.c */
typedef enum { PL_IDLE, PL_BUFFERING, PL_PLAYING, PL_PAUSED } PlayState;
typedef struct {
    PlayState state;
    char uid[UID_LEN];
    double pos, dur;
    float speed;
    int sleep_left; /* seconds, -1 = end of episode, 0 = off */
    char message[128];
} PlayerInfo;
bool player_init(void);
void player_shutdown(void);
void player_play(const char *uid);
void player_toggle(void);
void player_stop(void);
void player_restore(void);
void player_seek(double delta);
void player_set_speed(float s);
void player_cycle_sleep(void);
void player_info(PlayerInfo *out);
void player_tick(void);
int player_underruns(void);
unsigned long player_idle_naps(void);

/* power.c */
bool power_lower_cpu(int mhz);
void power_restore_cpu(void);
bool power_is_lowered(void);

#endif
