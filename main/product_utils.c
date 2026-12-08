#include "product_utils.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

uint16_t audio_volume_pct_to_q15(int vol_pct)
{
    if (vol_pct <= 0) return 0;
    if (vol_pct >= 100) return 32768u;

    /* Linear Q15 gain matching the server's 0..100 volume contract (e.g.
     * bedside volume=4 stays clearly audible at ~4% amplitude) while replacing
     * per-sample integer division with fast >> 15 shift. */
    uint32_t q15 = ((uint32_t)vol_pct * 32768u + 50u) / 100u;
    if (q15 > 32768u) q15 = 32768u;
    return (uint16_t)q15;
}

/* Howard Hinnant's civil-to-days algorithm (UTC, Gregorian calendar). */
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (m + (m > 2 ? (unsigned)-3 : 9u)) + 2u) / 5u + d - 1u;
    unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

static int parse_month_abbr(const char *m)
{
    static const char *const MONTHS[12] = {
        "Jan", "Feb", "Mar", "Apr", "May", "Jun",
        "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    for (int i = 0; i < 12; i++) {
        if (tolower((unsigned char)m[0]) == tolower((unsigned char)MONTHS[i][0]) &&
            tolower((unsigned char)m[1]) == tolower((unsigned char)MONTHS[i][1]) &&
            tolower((unsigned char)m[2]) == tolower((unsigned char)MONTHS[i][2])) {
            return i + 1;
        }
    }
    return 0;
}

bool http_date_parse_gmt(const char *date_hdr, time_t *out_utc)
{
    if (!date_hdr || !out_utc) return false;

    /* Skip leading weekday and comma, e.g. "Tue, " */
    const char *p = strchr(date_hdr, ',');
    if (p) {
        p++;
    } else {
        p = date_hdr;
    }
    while (*p == ' ' || *p == '\t') p++;

    int day = 0, year = 0, hour = 0, min = 0, sec = 0;
    char mon_str[4] = {0};
    char tz_str[4] = {0};
    if (sscanf(p, "%2d %3s %4d %2d:%2d:%2d %3s",
               &day, mon_str, &year, &hour, &min, &sec, tz_str) != 7) {
        return false;
    }

    int month = parse_month_abbr(mon_str);
    if (month < 1 || month > 12) return false;
    if (year < 2025 || year > 2099) return false;
    if (day < 1 || day > 31) return false;
    if (hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 || sec > 60) return false;
    if (toupper((unsigned char)tz_str[0]) != 'G' ||
        toupper((unsigned char)tz_str[1]) != 'M' ||
        toupper((unsigned char)tz_str[2]) != 'T') {
        return false;
    }

    int64_t days = days_from_civil(year, (unsigned)month, (unsigned)day);
    int64_t epoch = days * 86400LL + (int64_t)hour * 3600LL +
                    (int64_t)min * 60LL + (int64_t)sec;
    if (epoch <= 0) return false;

    *out_utc = (time_t)epoch;
    return true;
}
