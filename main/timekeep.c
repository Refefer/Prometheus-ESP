#include "timekeep.h"

#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_sntp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *TAG = "time";
static bool s_started;

/*
 * Logged on every sync, because the failure mode is silent: the clock keeps
 * advancing on the RTC's internal RC oscillator whether or not SNTP ever
 * reaches anything, and that oscillator is uncalibrated -- it will drift
 * minutes per hour while looking perfectly plausible.
 */
static void on_sync(struct timeval *tv)
{
    struct tm tm;
    localtime_r(&tv->tv_sec, &tm);
    char buf[32];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    ESP_LOGI(TAG, "clock synced: %s", buf);
}

/*
 * 2024-01-01. Anything earlier is the epoch showing through rather than a
 * time anyone set, which is what distinguishes "not synced yet" from "synced
 * to something odd".
 */
#define PLAUSIBLE_AFTER 1704067200

/*
 * POSIX strings carry their own daylight-saving rules, which is why a bare
 * offset is not offered: "UTC-5" is right for half the year. The sign is
 * inverted from the everyday one -- EST5 is UTC-5.
 */
static const timekeep_zone_t k_zones[] = {
    { "UTC",                   "UTC0" },
    { "Hawaii",                "HST10" },
    { "Alaska",                "AKST9AKDT,M3.2.0,M11.1.0" },
    { "US Pacific",            "PST8PDT,M3.2.0,M11.1.0" },
    { "US Mountain",           "MST7MDT,M3.2.0,M11.1.0" },
    { "Arizona",               "MST7" },
    { "US Central",            "CST6CDT,M3.2.0,M11.1.0" },
    { "US Eastern",            "EST5EDT,M3.2.0,M11.1.0" },
    { "Atlantic Canada",       "AST4ADT,M3.2.0,M11.1.0" },
    { "Brazil (Sao Paulo)",    "<-03>3" },
    { "UK / Ireland",          "GMT0BST,M3.5.0/1,M10.5.0" },
    { "Central Europe",        "CET-1CEST,M3.5.0,M10.5.0/3" },
    { "Eastern Europe",        "EET-2EEST,M3.5.0/3,M10.5.0/4" },
    { "Istanbul / Moscow",     "<+03>-3" },
    { "Gulf (Dubai)",          "<+04>-4" },
    { "India",                 "IST-5:30" },
    { "Indochina (Bangkok)",   "<+07>-7" },
    { "China / Singapore",     "<+08>-8" },
    { "Japan / Korea",         "JST-9" },
    { "Australia East (Sydney)", "AEST-10AEDT,M10.1.0,M4.1.0/3" },
    { "Queensland",            "AEST-10" },
    { "New Zealand",           "NZST-12NZDT,M9.5.0,M4.1.0/3" },
};
#define N_ZONES ((int)(sizeof(k_zones) / sizeof(k_zones[0])))

const timekeep_zone_t *timekeep_zones(int *count)
{
    if (count) *count = N_ZONES;
    return k_zones;
}

int timekeep_zone_index(const char *tz)
{
    if (tz == NULL) return -1;
    for (int i = 0; i < N_ZONES; i++) {
        if (strcmp(k_zones[i].tz, tz) == 0) return i;
    }
    return -1;
}

bool timekeep_tz_ok(const char *tz)
{
    if (tz == NULL || tz[0] == '\0') return false;
    for (const char *p = tz; *p; p++) {
        char ch = *p;
        bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                  (ch >= '0' && ch <= '9') ||
                  ch == '+' || ch == '-' || ch == ',' || ch == '.' ||
                  ch == '/' || ch == ':' || ch == '<' || ch == '>' || ch == '_';
        if (!ok) return false;
    }
    return true;
}

void timekeep_set_tz(const char *tz)
{
    /* Unchanged is the common case by far -- the dashboard re-applies the
     * configured zone on every config generation -- and setenv allocates. */
    static char applied[48];
    const char *want = timekeep_tz_ok(tz) ? tz : "UTC0";
    if (strncmp(applied, want, sizeof(applied)) == 0) return;
    strncpy(applied, want, sizeof(applied) - 1);
    applied[sizeof(applied) - 1] = '\0';
    setenv("TZ", applied, 1);
    tzset();
}

void timekeep_start(void)
{
    if (s_started) return;
    s_started = true;

    /*
     * Pool round-robin, and the default SMOOTH-off mode: a wall panel wants
     * the clock correct as soon as it can be, and there is nothing running
     * here that a step backwards would upset -- every measurement in this
     * app is taken against esp_timer, not against the wall clock.
     */
    /*
     * Plain and immediate. Two of the tempting options here do not do what
     * they read like: server_from_dhcp defers to a DHCP offer that only
     * arrives on a lease event, and renew_servers_after_new_IP waits for a
     * GOT_IP that has already fired by the time anything calls this. Either
     * one leaves the client never started -- enabled=0, server unresolved,
     * and a clock that quietly free-runs on the RTC instead.
     */
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    cfg.start   = true;
    cfg.sync_cb = on_sync;
    esp_err_t err = esp_netif_sntp_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "sntp did not start: %s", esp_err_to_name(err));
        s_started = false;
        return;
    }
    ESP_LOGI(TAG, "sntp started");
}

bool timekeep_valid(void)
{
    return time(NULL) > PLAUSIBLE_AFTER;
}

void timekeep_now(char *time_out, size_t tcap, char *date_out, size_t dcap)
{
    if (time_out && tcap) time_out[0] = '\0';
    if (date_out && dcap) date_out[0] = '\0';
    if (!timekeep_valid()) return;

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (time_out && tcap && strftime(time_out, tcap, "%H:%M", &tm) == 0) {
        time_out[0] = '\0';
    }
    /*
     * "Mon 6 Sep", assembled by hand. The obvious "%a %-d %b" does not work:
     * newlib's strftime has no '-' flag, fails the whole conversion, and
     * leaves the buffer without a terminator -- the header showed no date at
     * all. Each piece here is a conversion newlib does have.
     */
    if (date_out && dcap) {
        char wd[8] = "", mo[8] = "";
        strftime(wd, sizeof(wd), "%a", &tm);
        strftime(mo, sizeof(mo), "%b", &tm);
        snprintf(date_out, dcap, "%s %d %s", wd, tm.tm_mday, mo);
    }
}
