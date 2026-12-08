#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Convert volume percentage (0..100) into Q15 fixed-point gain (0..32768).
 * Preserves compatibility with servers sending low percentage values (e.g.
 * volume=4 for bedside listening) while enabling fast bit-shift scaling and
 * smooth fade-in envelopes. */
uint16_t audio_volume_pct_to_q15(int vol_pct);

/* Parse an RFC 7231 IMF-fixdate HTTP Date header into UTC Unix epoch seconds.
 * Example: "Tue, 08 Dec 2026 00:13:51 GMT"
 * Pure C, timezone-independent (does not touch TZ or mktime). */
bool http_date_parse_gmt(const char *date_hdr, time_t *out_utc);

#ifdef __cplusplus
}
#endif
