/*
 * Wall-clock time, for the header readout.
 *
 * Kept apart from the monotonic clock everything else uses: rates, windows
 * and staleness are all measured with esp_timer, which starts at boot and
 * never jumps. This is the only thing that wants the actual time of day, and
 * it is the only thing that can be wrong for the first few seconds of a boot
 * or for as long as the network is down.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Begins SNTP. Safe to call before the link is up; it retries on its own. */
void timekeep_start(void);

/* A POSIX TZ string, e.g. "UTC0", "PST8PDT,M3.2.0,M11.1.0", "GMT0BST,M3.5.0/1,M10.5.0". */
void timekeep_set_tz(const char *tz);

/*
 * The zones the device offers by name. device.tz stays a POSIX TZ string, so
 * a pushed value outside this list is still honoured; the list is only what
 * the glass can choose without a keyboard and a manual page.
 */
typedef struct { const char *label; const char *tz; } timekeep_zone_t;
const timekeep_zone_t *timekeep_zones(int *count);

/* Index into timekeep_zones() of this TZ string, or -1 if it is not listed. */
int timekeep_zone_index(const char *tz);

/*
 * Whether a string is plausibly a POSIX TZ value: non-empty and made only of
 * the characters one is written with. It is not a parse -- newlib does that,
 * and falls back to UTC on what it cannot read -- but it keeps quotes,
 * control characters and the like out of a value that is handed to setenv
 * and printed back into JSON.
 */
bool timekeep_tz_ok(const char *tz);

/* False until the clock has actually been set, so the UI can show nothing
 * rather than 1970. */
bool timekeep_valid(void);

/* "14:32" and "Mon 16 Sep". Either pointer may be NULL. */
void timekeep_now(char *time_out, size_t tcap, char *date_out, size_t dcap);
