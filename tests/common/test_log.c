#if defined(HAVE_CONFIG_H)
#include "config_ac.h"
#endif

#include <string.h>
#include <sys/time.h>

#include "log.h"

#include "test_common.h"

/*
 * Offset of the milliseconds field in a log timestamp:-
 *     [2022-10-07T16:36:04.357+0900]
 *     0123456789012345678901
 */
#define MILLISEC_OFFSET 21

/******************************************************************************/
static void
check_millisec(long usec, const char *expected)
{
    char buf[32];
    struct timeval tv;

    tv.tv_sec = 1665128164; /* 2022-10-07T07:36:04Z */
    tv.tv_usec = usec;

    log_format_timestamp(&tv, buf, sizeof(buf));

    ck_assert_int_eq(buf[0], '[');
    ck_assert_int_eq(buf[MILLISEC_OFFSET - 1], '.');
    ck_assert_msg(strncmp(&buf[MILLISEC_OFFSET], expected, 3) == 0,
                  "tv_usec %ld formatted as '%s', expected milliseconds '%s'",
                  usec, buf, expected);
}

/******************************************************************************/
START_TEST(test_log_timestamp_millisec)
{
    check_millisec(0, "000");
    check_millisec(999, "000");
    check_millisec(1000, "001");
    check_millisec(80000, "080");
    check_millisec(97812, "097");
    check_millisec(99999, "099");
    check_millisec(100000, "100");
    check_millisec(102345, "102");
    check_millisec(999499, "999");
    /* Must not round up to 1000 */
    check_millisec(999999, "999");
}
END_TEST

/******************************************************************************/
Suite *
make_suite_test_log(void)
{
    Suite *s;
    TCase *tc_timestamp;

    s = suite_create("Log");

    tc_timestamp = tcase_create("log_format_timestamp");
    suite_add_tcase(s, tc_timestamp);
    tcase_add_test(tc_timestamp, test_log_timestamp_millisec);

    return s;
}
