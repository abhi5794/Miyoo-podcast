/* Host-only test driver: PP_SCRIPT lines "wait MS", "key NAME", "shot FILE", "info". */
static void test_step(void)
{
    static FILE *f;
    static Uint32 until;
    static int init;
    if (!init) { init = 1; const char *p = getenv("PP_SCRIPT"); if (p) f = fopen(p, "r"); }
    if (!f || SDL_GetTicks() < until) return;
    char line[256], a[64], b[200] = "";
    if (!fgets(line, sizeof line, f)) { running = false; return; }
    if (sscanf(line, "%63s %199s", a, b) < 1) return;
    if (!strcmp(a, "wait")) until = SDL_GetTicks() + atoi(b);
    else if (!strcmp(a, "screen")) set_screen(strcmp(b, "off") != 0);
    else if (!strcmp(a, "shot")) { screen_off = false; render(); SDL_SaveBMP(screen, b); }
    else if (!strcmp(a, "info")) {
        PlayerInfo p; player_info(&p);
        pthread_mutex_lock(&G.lock);
        fprintf(stderr, "INFO %s state=%d pos=%.1f dur=%.1f speed=%.2f msg='%s' pending=%d since=%.0f cpu_low=%d idle_naps=%lu\n", b, p.state, p.pos, p.dur, p.speed, p.message, cJSON_GetArraySize(G.pending), G.since, power_is_lowered(), player_idle_naps());
        pthread_mutex_unlock(&G.lock);
    } else if (!strcmp(a, "key")) {
        static const struct { const char *n; SDLKey k; } m[] = {{"up",K_UP},{"down",K_DOWN},{"left",K_LEFT},{"right",K_RIGHT},{"a",K_A},{"b",K_B},{"x",K_X},{"y",K_Y},{"l1",K_L1},{"r1",K_R1},{"l2",K_L2},{"r2",K_R2},{"start",K_START},{"menu",K_MENU}};
        for (unsigned i = 0; i < sizeof m / sizeof *m; i++) if (!strcmp(m[i].n, b)) handle(m[i].k);
    }
}
