/* Host-side unit tests for product_utils.c:
 *   - Perceptual volume curve (audio_volume_pct_to_q15)
 *   - RFC 7231 HTTP Date GMT parser (http_date_parse_gmt)
 */
#include "product_utils.h"

#include <assert.h>
#include <stdio.h>

static void test_volume_curve(void)
{
    assert(audio_volume_pct_to_q15(-10) == 0);
    assert(audio_volume_pct_to_q15(0) == 0);
    assert(audio_volume_pct_to_q15(1) >= 32);
    assert(audio_volume_pct_to_q15(100) == 32768);
    assert(audio_volume_pct_to_q15(150) == 32768);

    /* Server sends bedside volumes like 4% — must remain clearly audible */
    uint16_t v4 = audio_volume_pct_to_q15(4);
    assert(v4 >= 1200 && v4 <= 1400);

    uint16_t v50 = audio_volume_pct_to_q15(50);
    assert(v50 == 16384);

    /* Strictly non-decreasing across 0..100 */
    uint16_t prev = 0;
    for (int p = 0; p <= 100; p++) {
        uint16_t cur = audio_volume_pct_to_q15(p);
        assert(cur >= prev);
        prev = cur;
    }
    printf("  ok  perceptual volume curve Q15 bounds & monotonicity\n");
}

static void test_http_date_parse(void)
{
    time_t t = 0;

    /* Known UTC timestamp: 2026-12-08 00:13:51 GMT = 1796688831 */
    assert(http_date_parse_gmt("Tue, 08 Dec 2026 00:13:51 GMT", &t));
    assert(t == (time_t)1796688831LL);

    /* Leap day: 2028-02-29 12:00:00 GMT = 1835438400 */
    assert(http_date_parse_gmt("Tue, 29 Feb 2028 12:00:00 GMT", &t));
    assert(t == (time_t)1835438400LL);

    /* Case-insensitive month & without weekday prefix */
    assert(http_date_parse_gmt("01 jan 2026 00:00:00 gmt", &t));
    assert(t == (time_t)1767225600LL);

    /* Invalid inputs rejected */
    assert(!http_date_parse_gmt(NULL, &t));
    assert(!http_date_parse_gmt("Tue, 08 Dec 2026 00:13:51 GMT", NULL));
    assert(!http_date_parse_gmt("Tue, 08 Dec 2026 00:13:51 PST", &t));
    assert(!http_date_parse_gmt("Tue, 08 Dec 2020 00:13:51 GMT", &t));
    assert(!http_date_parse_gmt("Tue, 08 Foo 2026 00:13:51 GMT", &t));
    assert(!http_date_parse_gmt("not a date", &t));

    printf("  ok  HTTP Date GMT parser handles valid, leap-day & invalid inputs\n");
}

int main(void)
{
    printf("test_product_utils:\n");
    test_volume_curve();
    test_http_date_parse();
    printf("all tests passed\n");
    return 0;
}
