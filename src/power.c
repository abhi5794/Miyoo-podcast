/* Lower the CPU clock while playing with the screen off.
 *
 * Uses Onion's own `cpuclock` tool, the way Onion does when it puts the device
 * to sleep: remember the clock and governor, set the new clock, and later run
 * `cpuclock <old>` and write the governor back. What was saved is also written
 * to a file so launch.sh can put it back if the app is killed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "app.h"

static int saved_mhz;
static char saved_governor[32];
static bool lowered, unavailable;

/* The environment overrides exist so the tests can use stand-ins. */
static const char *tool(void) { const char *t = getenv("PP_CPUCLOCK"); return t && *t ? t : "cpuclock"; }
static const char *governor_file(void)
{
    const char *t = getenv("PP_GOVERNOR");
    return t && *t ? t : "/sys/devices/system/cpu/cpufreq/policy0/scaling_governor";
}
static const char *state_file(void)
{
    const char *t = getenv("PP_CPUSTATE");
    return t && *t ? t : "/tmp/podcasts_cpu";
}

static int current_mhz(void)
{
    char cmd[300], line[64];
    int v = 0;
    snprintf(cmd, sizeof cmd, "%s 2>/dev/null", tool());
    FILE *p = popen(cmd, "r");
    if (!p)
        return 0;
    if (fgets(line, sizeof line, p))
        v = atoi(line);
    pclose(p);
    return v;
}

static void set_mhz(int mhz)
{
    char cmd[300];
    snprintf(cmd, sizeof cmd, "%s %d >/dev/null 2>&1", tool(), mhz);
    if (system(cmd) != 0)
        log_msg("power: cpuclock %d failed", mhz);
}

bool power_is_lowered(void) { return lowered; }

/* Returns true if the clock is now at mhz (or was set earlier by us). */
bool power_lower_cpu(int mhz)
{
    if (lowered)
        return true;
    if (unavailable || mhz < 100)
        return false;
    int cur = current_mhz();
    if (cur <= 0) { /* no tool, or not a Miyoo Mini: don't try again */
        unavailable = true;
        log_msg("power: cpuclock not available, clock left alone");
        return false;
    }
    if (cur <= mhz)
        return false; /* already that low */
    saved_governor[0] = 0;
    FILE *f = fopen(governor_file(), "r");
    if (f) {
        if (fscanf(f, "%31s", saved_governor) != 1)
            saved_governor[0] = 0;
        fclose(f);
    }
    saved_mhz = cur;
    f = fopen(state_file(), "w");
    if (f) {
        fprintf(f, "%d %s\n", cur, saved_governor);
        fclose(f);
    }
    set_mhz(mhz);
    lowered = true;
    log_msg("power: CPU %d -> %d MHz (screen off)", cur, mhz);
    return true;
}

void power_restore_cpu(void)
{
    if (!lowered)
        return;
    set_mhz(saved_mhz);
    if (*saved_governor) {
        FILE *f = fopen(governor_file(), "w");
        if (f) {
            fputs(saved_governor, f);
            fclose(f);
        }
    }
    unlink(state_file());
    lowered = false;
    log_msg("power: CPU back to %d MHz", saved_mhz);
}
