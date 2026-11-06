/***************************************************************************/
/*                                                                         */
/* Copyright 2026 INTERSEC SA                                              */
/*                                                                         */
/* Licensed under the Apache License, Version 2.0 (the "License");         */
/* you may not use this file except in compliance with the License.        */
/* You may obtain a copy of the License at                                 */
/*                                                                         */
/*     http://www.apache.org/licenses/LICENSE-2.0                          */
/*                                                                         */
/* Unless required by applicable law or agreed to in writing, software     */
/* distributed under the License is distributed on an "AS IS" BASIS,       */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.*/
/* See the License for the specific language governing permissions and     */
/* limitations under the License.                                          */
/*                                                                         */
/***************************************************************************/

#include <lib-common/datetime.h>
#include <lib-common/z.h>

#include <locale.h>

static struct tm
z_create_tm(int year, int month, int day, int hour, int minute, int second)
{
    struct tm t = (struct tm){
        .tm_year = year - 1900,
        .tm_mon = month - 1,
        .tm_mday = day,
        .tm_hour = hour,
        .tm_min = minute,
        .tm_sec = second,
        .tm_isdst = -1,
    };

    mktime(&t);
    return t;
}

Z_GROUP_EXPORT(time) {
    Z_TEST(curminute) {
        /* date -d "03/06/2007 12:34:13" +"%s" -> 1173180853 */
        /* date -d "03/06/2007 12:34:00" +"%s" -> 1173180840 */
        Z_ASSERT_EQ(localtime_curminute(1173180853), 1173180840);
    } Z_TEST_END;

    Z_TEST(nextminute) {
        /* date -d "03/06/2007 12:34:13" +"%s" -> 1173180853 */
        /* date -d "03/06/2007 12:35:00" +"%s" -> 1173180900 */
        Z_ASSERT_EQ(localtime_nextminute(1173180853), 1173180900);

        /* date -d "03/06/2007 23:59:13" +"%s" -> 1173221953 */
        /* date -d "03/07/2007 00:00:00" +"%s" -> 1173222000 */
        Z_ASSERT_EQ(localtime_nextminute(1173221953), 1173222000);
    } Z_TEST_END;

    Z_TEST(curhour) {
        /* date -d "03/06/2007 12:34:13" +"%s" -> 1173180853 */
        /* date -d "03/06/2007 12:00:00" +"%s" -> 1173178800 */
        Z_ASSERT_EQ(localtime_curhour(1173180853), 1173178800);
    } Z_TEST_END;

    Z_TEST(nexthour) {
        /* date -d "03/06/2007 12:34:13" +"%s" -> 1173180853 */
        /* date -d "03/06/2007 13:00:00" +"%s" -> 1173182400 */
        Z_ASSERT_EQ(localtime_nexthour(1173180853), 1173182400);

        /* date -d "03/06/2007 23:59:13" +"%s" -> 1173221953 */
        /* date -d "03/07/2007 00:00:00" +"%s" -> 1173222000 */
        Z_ASSERT_EQ(localtime_nexthour(1173221953), 1173222000);
    } Z_TEST_END;

    Z_TEST(curday) {
        /* date -d "03/06/2007 12:34:13" +"%s" -> 1173180853 */
        /* date -d "03/06/2007 00:00:00" +"%s" -> 1173135600 */
        Z_ASSERT_EQ(localtime_curday(1173180853), 1173135600);

        /* The following test may fail if we are ***very*** unlucky, call
         * it the midnight bug!
         */
        Z_ASSERT_EQ(localtime_curday(0), localtime_curday(time(NULL)));
    } Z_TEST_END;

    Z_TEST(nextday) {
        /* date -d "03/06/2007 12:34:13" +"%s" -> 1173180853 */
        /* date -d "03/07/2007 00:00:00" +"%s" -> 1173222000 */
        Z_ASSERT_EQ(localtime_nextday(1173180853), 1173222000);

        /* The following test may fail if we are ***very*** unlucky, call
         * it the midnight bug!
         */
        Z_ASSERT_EQ(localtime_nextday(0), localtime_nextday(time(NULL)));
    } Z_TEST_END;

    Z_TEST(curweek) {
        /* Normal case */
        /* date -d '09/20/2013 14:31:33' +'%s' -> 1379680293 = friday */
        /* date -d "09/15/2013 00:00:00" +"%s" -> 1379196000 = sunday */
        /* date -d "09/16/2013 00:00:00" +"%s" -> 1379282400 = monday */
        Z_ASSERT_EQ(localtime_curweek(1379680293, 0), 1379196000);
        Z_ASSERT_EQ(localtime_curweek(1379680293, 1), 1379282400);

        /* wday < first_day_of_week */
        /* date -d '09/22/2013 14:31:33' +'%s' -> 1379853093 = sunday */
        /* date -d "09/22/2013 00:00:00" +"%s" -> 1379800800 = sunday */
        /* date -d "09/16/2013 00:00:00" +"%s" -> 1379282400 = monday */
        Z_ASSERT_EQ(localtime_curweek(1379853093, 0), 1379800800);
        Z_ASSERT_EQ(localtime_curweek(1379853093, 1), 1379282400);

        /* month/year transition */
        /* date -d '01/04/2014 14:38:21' +'%s' -> 1388842711 = saturday */
        /* date -d "12/29/2013 00:00:00" +"%s" -> 1388271600 = sunday */
        /* date -d "12/30/2013 00:00:00" +"%s" -> 1388358000 = monday */
        Z_ASSERT_EQ(localtime_curweek(1388842711, 0), 1388271600);
        Z_ASSERT_EQ(localtime_curweek(1388842711, 1), 1388358000);

        /* The following test may fail if we are ***very*** unlucky, call
         * it the midnight bug!
         */
        Z_ASSERT_EQ(
            localtime_curweek(0, 0), localtime_curweek(time(NULL), 0)
        );
    } Z_TEST_END;

    Z_TEST(nextweek) {
        /* Normal case */
        /* date -d '09/20/2013 14:31:33' +'%s' -> 1379680293 = friday */
        /* date -d "09/22/2013 00:00:00" +"%s" -> 1379800800 = sunday */
        /* date -d "09/23/2013 00:00:00" +"%s" -> 1379887200 = monday */
        Z_ASSERT_EQ(localtime_nextweek(1379680293, 0), 1379800800);
        Z_ASSERT_EQ(localtime_nextweek(1379680293, 1), 1379887200);

        /* wday < first_day_of_week */
        /* date -d '09/22/2013 14:31:33' +'%s' -> 1379853093 = sunday */
        /* date -d "09/29/2013 00:00:00" +"%s" -> 1380405600 = sunday */
        /* date -d "09/23/2013 00:00:00" +"%s" -> 1379887200 = monday */
        Z_ASSERT_EQ(localtime_nextweek(1379853093, 0), 1380405600);
        Z_ASSERT_EQ(localtime_nextweek(1379853093, 1), 1379887200);

        /* month/year transition */
        /* date -d '12/31/2013 14:38:21' +'%s' -> 1388497111 = tuesday */
        /* date -d "01/05/2014 00:00:00" +"%s" -> 1388876400 = sunday */
        /* date -d "01/06/2014 00:00:00" +"%s" -> 1388962800 = monday */
        Z_ASSERT_EQ(localtime_nextweek(1388497111, 0), 1388876400);
        Z_ASSERT_EQ(localtime_nextweek(1388497111, 1), 1388962800);

        /* The following test may fail if we are ***very*** unlucky, call
         * it the midnight bug!
         */
        Z_ASSERT_EQ(
            localtime_nextweek(0, 0), localtime_nextweek(time(NULL), 0)
        );
    } Z_TEST_END;

    Z_TEST(winter_time, "handle daylight saving CEST->CET 1382835600") {
        Z_ASSERT_EQ(localtime_curminute(1382835601), 1382835600);
        Z_ASSERT_EQ(localtime_nextminute(1382835599), 1382835600);

        Z_ASSERT_EQ(localtime_curhour(1382835601), 1382835600);
        Z_ASSERT_EQ(localtime_nexthour(1382835599), 1382835600);

        Z_ASSERT_EQ(localtime_curday(1382835601), 1382824800);
        Z_ASSERT_EQ(localtime_nextday(1382835599), 1382914800);

        Z_ASSERT_EQ(localtime_curweek(1382835601, 1), 1382306400);
        Z_ASSERT_EQ(localtime_nextweek(1382835599, 1), 1382914800);

        Z_ASSERT_EQ(localtime_curmonth(1382835601), 1380578400);
        Z_ASSERT_EQ(localtime_nextmonth(1382835599), 1383260400);
    } Z_TEST_END;

    Z_TEST(summer_time, "handle daylight saving CET->CEST 1364691600") {
        Z_ASSERT_EQ(localtime_curminute(1364691601), 1364691600);
        Z_ASSERT_EQ(localtime_nextminute(1364691599), 1364691600);

        Z_ASSERT_EQ(localtime_curhour(1364691601), 1364691600);
        Z_ASSERT_EQ(localtime_nexthour(1364691599), 1364691600);

        Z_ASSERT_EQ(localtime_curday(1364691601), 1364684400);
        Z_ASSERT_EQ(localtime_nextday(1364691599), 1364767200);

        Z_ASSERT_EQ(localtime_curweek(1364691601, 1), 1364166000);
        Z_ASSERT_EQ(localtime_nextweek(1364691599, 1), 1364767200);

        Z_ASSERT_EQ(localtime_curmonth(1364691601), 1362092400);
        Z_ASSERT_EQ(localtime_nextmonth(1364691599), 1364767200);
    } Z_TEST_END;

    Z_TEST(strtom) {
        struct tm t;

        p_clear(&t, 1);
        Z_ASSERT_N(strtotm("23-Jul-97", &t));
        Z_ASSERT_EQ(t.tm_mday, 23);
        Z_ASSERT_EQ(t.tm_mon + 1, 7);
        Z_ASSERT_EQ(t.tm_year + 1900, 1997);

        Z_ASSERT_NEG(strtotm("32-Jul-97", &t));
        Z_ASSERT_N(strtotm("29-Feb-96", &t));
        Z_ASSERT_N(strtotm("29-Feb-2000", &t));
        Z_ASSERT_N(strtotm("01-Jun-07", &t));
        Z_ASSERT_NEG(strtotm("31-Jun-07", &t));
    } Z_TEST_END;

    Z_TEST(format_timestamp_locale, "the locale is restored") {
        t_scope;
        char buf[64];
        const char *lc_time;
        int len;

        if (!setlocale(LC_TIME, "C.UTF-8")) {
            Z_SKIP("the locale C.UTF-8 is not available");
        }
        len = format_timestamp("%A", 1173180853, "C", buf, sizeof(buf));
        lc_time = t_strdup(setlocale(LC_TIME, NULL));
        /* Restore the locale before the assertions: a failed assertion
         * returns from the test. */
        setlocale(LC_TIME, "C");
        Z_ASSERT_EQ(len, 7);
        Z_ASSERT_STREQUAL(lc_time, "C.UTF-8");
    } Z_TEST_END;

    Z_TEST(iso8601_tz, "check that we grok timezone offsets properly") {
        pstream_t ps;
        time_t t;

#define CHECK_DATE(str, res)                                                 \
    do {                                                                     \
        time_t ts;                                                           \
        Z_ASSERT_N(time_parse_iso8601s(str, &ts));                           \
        Z_ASSERT_EQ(ts, res);                                                \
    } while (0)

        CHECK_DATE("2007-03-06T11:34:13Z", 1173180853);
        CHECK_DATE("2007-03-06T11:34:13+00:00", 1173180853);
        CHECK_DATE("2007-03-06T11:34:13-00:00", 1173180853);
        CHECK_DATE("2007-03-06T16:34:13+05:00", 1173180853);
        CHECK_DATE("2007-03-07T01:34:13+14:00", 1173180853);
        CHECK_DATE("2007-03-06T01:04:13-10:30", 1173180853);

        /* hours/minutes underflow */
        CHECK_DATE("2007-03-07T00:04:13+12:30", 1173180853);

        /* hours/minutes overflow */
        CHECK_DATE("2007-03-05T23:54:13-11:40", 1173180853);

        /* test ISO8601_RESTRICT_DAY_DATE_FORMAT and
         * ISO8601_ALLOW_DAY_DATE_FORMAT flags
         */
        ps = ps_initstr("2007-03-06T11:34:13Z");
        Z_ASSERT_NEG(time_parse_iso8601_flags(
            &ps, &t, ISO8601_RESTRICT_DAY_DATE_FORMAT
        ));
        ps = ps_initstr("2007-03-06");
        Z_ASSERT_N(time_parse_iso8601_flags(
            &ps, &t, ISO8601_RESTRICT_DAY_DATE_FORMAT
        ));
        Z_ASSERT_EQ(t, 1173135600);

        ps = ps_initstr("2007-03-06");
        Z_ASSERT_NEG(time_parse_iso8601_flags(&ps, &t, 0));

        ps = ps_initstr("2007-03-06");
        Z_ASSERT_N(
            time_parse_iso8601_flags(&ps, &t, ISO8601_ALLOW_DAY_DATE_FORMAT)
        );
        Z_ASSERT_EQ(t, 1173135600);

        ps = ps_initstr("2007-03-06T11:34:13Z");
        Z_ASSERT_N(
            time_parse_iso8601_flags(&ps, &t, ISO8601_ALLOW_DAY_DATE_FORMAT)
        );
        Z_ASSERT_EQ(t, 1173180853);

        ps = ps_initstr("2007/03/06");
        Z_ASSERT_NEG(time_parse_iso8601_flags(
            &ps, &t, ISO8601_RESTRICT_DAY_DATE_FORMAT
        ));

        ps = ps_initstr("2018-02-29"); /* not a leap year */
        Z_ASSERT_NEG(
            time_parse_iso8601_flags(&ps, &t, ISO8601_ALLOW_DAY_DATE_FORMAT)
        );

        ps = ps_initstr("2016-02-29"); /* leap year */
        Z_ASSERT_N(
            time_parse_iso8601_flags(&ps, &t, ISO8601_ALLOW_DAY_DATE_FORMAT)
        );
        Z_ASSERT_EQ(t, 1456700400);

        ps = ps_initstr("2007-04-31T11:34:13Z");
        Z_ASSERT_NEG(time_parse_iso8601_flags(&ps, &t, 0));

        ps = ps_initstr("2007-03-06T11:34:13Z");
        Z_ASSERT_NEG(time_parse_iso8601_flags(
            &ps, &t,
            ISO8601_RESTRICT_DAY_DATE_FORMAT | ISO8601_ALLOW_DAY_DATE_FORMAT
        ));
#undef CHECK_DATE
    } Z_TEST_END;

    Z_TEST(iso8601_lstr, "finite-string ISO-8601 parsing") {
        time_t t;
        time_t t2;

#define CHECK_DATE(str, res)                                                 \
    do {                                                                     \
        time_t ts;                                                           \
                                                                             \
        Z_ASSERT_N(time_parse_iso8601_lstr(LSTR(str), &ts, 0));              \
        Z_ASSERT_EQ(ts, res);                                                \
    } while (0)

        /* The whole input is read, including a named timezone. */
        CHECK_DATE("2007-03-06T11:34:13Z", 1173180853);
        CHECK_DATE("2007-03-06T11:34:13GMT", 1173180853);
        CHECK_DATE("2007-03-06T16:34:13+05:00", 1173180853);
        CHECK_DATE(" 2007-03-06T11:34:13Z ", 1173180853);
#undef CHECK_DATE

        /* Trailing garbage is an error on every path, including the ones
         * where the stream parser leaves input unread by design. */
        Z_ASSERT_NEG(time_parse_iso8601_lstr(
            LSTR("2007-03-06T11:34:13Z nonsense"), &t, 0
        ));
        Z_ASSERT_NEG(time_parse_iso8601_lstr(
            LSTR("2007-03-06T11L34:13 nonsense"), &t, 0
        ));
        Z_ASSERT_NEG(time_parse_iso8601_lstr(LSTR("PT1Hnonsense"), &t, 0));
        {
            pstream_t ps = ps_initstr("2007-03-06T11L34:13 nonsense");

            /* ... while the stream parser accepts the same leftover. */
            Z_ASSERT_N(time_parse_iso8601(&ps, &t));
            Z_ASSERT(!ps_done(&ps));
        }

        /* ISO8601_TZ_LESS_AS_UTC reads timezone-less input as UTC,
         * independently of the host timezone. */
        Z_ASSERT_N(time_parse_iso8601_lstr(
            LSTR("2007-03-06T11:34:13"), &t, ISO8601_TZ_LESS_AS_UTC
        ));
        Z_ASSERT_EQ(t, 1173180853);
        Z_ASSERT_N(time_parse_iso8601_lstr(
            LSTR("2007-03-06"), &t,
            ISO8601_ALLOW_DAY_DATE_FORMAT | ISO8601_TZ_LESS_AS_UTC
        ));
        Z_ASSERT_EQ(t, 1173139200);

        /* An explicit timezone wins over the flag. */
        Z_ASSERT_N(time_parse_iso8601_lstr(
            LSTR("2007-03-06T16:34:13+05:00"), &t, ISO8601_TZ_LESS_AS_UTC
        ));
        Z_ASSERT_EQ(t, 1173180853);

        /* The 'L' local marker ignores the flag by design. */
        Z_ASSERT_N(
            time_parse_iso8601_lstr(LSTR("2007-03-06T11L34:13"), &t, 0)
        );
        Z_ASSERT_N(time_parse_iso8601_lstr(
            LSTR("2007-03-06T11L34:13"), &t2, ISO8601_TZ_LESS_AS_UTC
        ));
        Z_ASSERT_EQ(t, t2);
    } Z_TEST_END;

    Z_TEST(iso8601_relative_errors, "invalid relative ISO-8601 dates") {
        const char *errors[] = {
            "PT1X",
            "PT1H2X",
            "PT1M2X",
            "PT1S2X",
            "PT1H2S3X",
            "PT1Sfoo",
            /* A truncated date is an error. */
            "P1",
            "P1Y1",
            "P1YT",
            "P3D4",
            "PT1H1",
            /* A value that overflows an int or its field is an error. */
            "P2147483647Y",
            "P2147483647D",
            "P2147483500Y1200M",
            "PT-99999999999S",
            "PT99999999999S",
            "P-99999999999Y",
        };

        carray_for_each_ptr(error, errors) {
            pstream_t ps = ps_initstr(*error);
            time_t t;

            Z_ASSERT_NEG(time_parse_iso8601_flags(&ps, &t, 0), "%s", *error);
        }
    } Z_TEST_END;

    Z_TEST(iso8601_tz_sign_at_end, "a time zone that ends with its sign") {
        const char *error = "2007-03-06T11:34:13+";
        int len = strlen(error);
        char *date = p_dup(error, len);
        pstream_t ps = ps_init(date, len);
        time_t t;
        int res;

        /* The date is copied to a heap buffer without a NUL, so that
         * ASan or valgrind reports a read past its end. */
        res = time_parse_iso8601_flags(&ps, &t, 0);
        p_delete(&date);
        Z_ASSERT_NEG(res);
    } Z_TEST_END;

    Z_TEST(parse_tz) {
#define CHECK_DATE(str, res)                                                 \
    do {                                                                     \
        time_t ts;                                                           \
        Z_ASSERT_N(time_parse_str(str, &ts));                                \
        Z_ASSERT_EQ(ts, res);                                                \
    } while (0)

        /* ISO 8601 */
        CHECK_DATE("2007-03-06T11:34:13", 1173180853 + timezone);
        CHECK_DATE("2007-03-06T11:34:13Z", 1173180853);
        CHECK_DATE("2007-03-06t11:34:13z", 1173180853);
        CHECK_DATE("2007-03-06T11:34:13+00:00", 1173180853);
        CHECK_DATE("2007-03-06T11:34:13-00:00", 1173180853);
        CHECK_DATE("2007-03-06T16:34:13+05:00", 1173180853);
        CHECK_DATE("2007-03-07T01:34:13+14:00", 1173180853);
        CHECK_DATE("2007-03-06T01:04:13-10:30", 1173180853);

        /* Format of our syslogs */
        CHECK_DATE("2007-03-06 11:34:13 +0000", 1173180853);
        CHECK_DATE("2007-03-07 01:34:13 +1400", 1173180853);

        /* hours/minutes underflow */
        CHECK_DATE("2007-03-07T00:04:13+12:30", 1173180853);

        /* hours/minutes overflow */
        CHECK_DATE("2007-03-05T23:54:13-11:40", 1173180853);

        /* RFC 822 */
        CHECK_DATE("6 Mar 2007 11:34:13", 1173180853 + timezone);
        CHECK_DATE("6 Mar 2007 11:34:13 GMT", 1173180853);
        CHECK_DATE("6 Mar 2007 11:34:13 +0000", 1173180853);
        CHECK_DATE("6 Mar 2007 11:34:13 -0000", 1173180853);
        CHECK_DATE("6 Mar 2007 16:34:13 +0500", 1173180853);
        CHECK_DATE("7 Mar 2007 01:34:13 +1400", 1173180853);
        CHECK_DATE("6 Mar 2007 01:04:13 -1030", 1173180853);

        /* hours/minutes underflow */
        CHECK_DATE("7 Mar 2007 00:04:13 +1230", 1173180853);

        /* hours/minutes overflow */
        CHECK_DATE("5 Mar 2007 23:54:13 -1140", 1173180853);

        CHECK_DATE("Tue, 6 Mar 2007 11:34:13", 1173180853 + timezone);
        CHECK_DATE("tUE, 6 MAr 2007 11:34:13", 1173180853 + timezone);
        CHECK_DATE("Tue, 6 Mar 2007 11:34:13 GMT", 1173180853);
        CHECK_DATE("Tue, 6 Mar 2007 11:34:13 +0000", 1173180853);
        CHECK_DATE("Tue, 6 Mar 2007 11:34:13 -0000", 1173180853);
        CHECK_DATE("Tue, 6 Mar 2007 16:34:13 +0500", 1173180853);
        CHECK_DATE("Wed, 7 Mar 2007 01:34:13 +1400", 1173180853);
        CHECK_DATE("Tue, 6 Mar 2007 01:04:13 -1030", 1173180853);

        /* hours/minutes underflow */
        CHECK_DATE("Wed, 7 Mar 2007 00:04:13 +1230", 1173180853);

        /* hours/minutes overflow */
        CHECK_DATE("Mon, 5 Mar 2007 23:54:13 -1140", 1173180853);

        /* Timestamp */
        CHECK_DATE("1173180853", 1173180853);

        /* Timestamp in milliseconds */
        CHECK_DATE("1610975666575", 1610975666);

        /* ISO 8601 YYYY-MM-DD format */
        CHECK_DATE("2007-03-06", 1173135600);
        CHECK_DATE("2007-3-06", 1173135600);
        CHECK_DATE("2007-03-6", 1173135600);
        CHECK_DATE("2007-3-6", 1173135600);

#undef CHECK_DATE
    } Z_TEST_END;

    Z_TEST(sb_add_localtime_iso8601) {
        time_t ts = 1342088430; /* 2012-07-12T10:20:30Z */
        SB_1k(sb);

        sb_add_localtime_iso8601(&sb, ts, ":Indian/Antananarivo");
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12T13:20:30+03:00");

        sb.len = 0;
        sb_add_localtime_iso8601(&sb, ts, ":Asia/Kathmandu");
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12T16:05:30+05:45");

        sb.len = 0;
        sb_add_localtime_iso8601(&sb, ts, ":America/Caracas");
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12T05:50:30-04:30");

        sb.len = 0;
        sb_add_localtime_iso8601(&sb, ts, ":Africa/Ouagadougou");
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12T10:20:30+00:00");
    } Z_TEST_END;

    Z_TEST(
        sb_add_localtime_iso8601_readable,
        "time: sb_add_localtime_iso8601_readable"
    ) {
        time_t ts = 1342088430;
        SB_1k(sb);

        sb_add_localtime_iso8601_readable(&sb, ts);
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12 12:20:30 +0200");
    } Z_TEST_END;

    Z_TEST(sb_add_localtime_iso8601_msec) {
        time_t ts = 1342088430; /* 2012-07-12T10:20:30Z */
        SB_1k(sb);

        sb_add_localtime_iso8601_msec(&sb, ts, 123, ":Indian/Antananarivo");
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12T13:20:30.123+03:00");

        sb.len = 0;
        sb_add_localtime_iso8601_msec(&sb, ts, 123, ":Asia/Kathmandu");
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12T16:05:30.123+05:45");

        sb.len = 0;
        sb_add_localtime_iso8601_msec(&sb, ts, 123, ":America/Caracas");
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12T05:50:30.123-04:30");

        sb.len = 0;
        sb_add_localtime_iso8601_msec(&sb, ts, 123, ":Africa/Ouagadougou");
        Z_ASSERT_STREQUAL(sb.data, "2012-07-12T10:20:30.123+00:00");
    } Z_TEST_END;

    Z_TEST(iso8601_ms) {
        char buf[1024];

        time_fmt_iso8601_msec(buf, 0, 999);
        Z_ASSERT_EQ(strlen(buf), 24U);
        time_fmt_iso8601_msec(buf, INT32_MAX, 0);
        Z_ASSERT_EQ(strlen(buf), 24U);
        time_fmt_iso8601_msec(buf, UINT32_MAX, 999);
        Z_ASSERT_EQ(strlen(buf), 24U);
    } Z_TEST_END;

    Z_TEST(nb_leap_years_since_1900) {
        Z_ASSERT_EQ(0, nb_leap_years_since_1900(1900));
        Z_ASSERT_EQ(28, nb_leap_years_since_1900(2015));
        Z_ASSERT_EQ(29, nb_leap_years_since_1900(2016));
    } Z_TEST_END;

    Z_TEST(nb_days_since_1900) {
        struct tm t;

        t = z_create_tm(1900, 1, 10, 0, 0, 0);
        Z_ASSERT_EQ(9, tm_nb_days_since_1900(&t));

        t = z_create_tm(1901, 1, 1, 0, 0, 0);
        Z_ASSERT_EQ(365, tm_nb_days_since_1900(&t));

        t = z_create_tm(2015, 9, 21, 12, 46, 48);
        Z_ASSERT_EQ(42266, tm_nb_days_since_1900(&t));

        t = z_create_tm(2016, 3, 4, 2, 1, 8);
        Z_ASSERT_EQ(42431, tm_nb_days_since_1900(&t));
    } Z_TEST_END;

    Z_TEST(tm_diff_days) {
        struct tm from;
        struct tm to;

        from = z_create_tm(1900, 1, 1, 8, 12, 51);
        to = z_create_tm(1900, 1, 10, 13, 14, 21);
        Z_ASSERT_EQ(9, tm_diff_days(&from, &to));

        from = z_create_tm(1990, 6, 24, 15, 7, 12);
        to = z_create_tm(2000, 2, 15, 4, 8, 10);
        Z_ASSERT_EQ(3523, tm_diff_days(&from, &to));
    } Z_TEST_END;

    Z_TEST(tm_diff_hours) {
        struct tm from;
        struct tm to;

        from = z_create_tm(1900, 1, 1, 8, 12, 51);
        to = z_create_tm(1900, 1, 10, 13, 14, 21);
        Z_ASSERT_EQ(221, tm_diff_hours(&from, &to));

        from = z_create_tm(1990, 6, 24, 15, 7, 12);
        to = z_create_tm(2000, 2, 15, 4, 8, 10);
        Z_ASSERT_EQ(84541, tm_diff_hours(&from, &to));
    } Z_TEST_END;

    Z_TEST(tm_diff_minutes) {
        struct tm from;
        struct tm to;

        from = z_create_tm(1900, 1, 1, 8, 12, 51);
        to = z_create_tm(1900, 1, 10, 13, 14, 21);
        Z_ASSERT_EQ(13262, tm_diff_minutes(&from, &to));

        from = z_create_tm(1990, 6, 24, 15, 7, 12);
        to = z_create_tm(2000, 2, 15, 4, 8, 10);
        Z_ASSERT_EQ(5072461, tm_diff_minutes(&from, &to));
    } Z_TEST_END;

    Z_TEST(split) {
        t_scope;

        time_t input;
        lstr_t res_lstr;
        time_split_t res_st;

        /* 2 billion seconds = 63 years, 21 weeks, 6 days, 3 hours,
         * 33 minutes, 20 seconds */
        input = 2000000000;

        res_st = split_time_interval(input);

        Z_ASSERT_EQ(res_st.years, 63);
        Z_ASSERT_EQ(res_st.weeks, 21);
        Z_ASSERT_EQ(res_st.days, 6);
        Z_ASSERT_EQ(res_st.hours, 3);
        Z_ASSERT_EQ(res_st.minutes, 33);
        Z_ASSERT_EQ(res_st.seconds, 20);

        res_lstr = t_get_time_split_lstr_en(input);
        Z_ASSERT_LSTREQUAL(
            res_lstr, LSTR(
                          "63 years, 21 weeks, 6 days, "
                          "3 hours, 33 minutes, 20 seconds"
                      )
        );
        res_lstr = t_get_time_split_lstr_fr(input);
        Z_ASSERT_LSTREQUAL(
            res_lstr, LSTR(
                          "63 années, 21 semaines, 6 jours, "
                          "3 heures, 33 minutes, "
                          "20 secondes"
                      )
        );
        res_lstr = t_get_time_split_p_lstr_en(input, 0);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("63 years"));
        res_lstr = t_get_time_split_p_lstr_en(input, 1);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("63 years, 21 weeks"));
        res_lstr = t_get_time_split_p_lstr_en(input, 2);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("63 years, 21 weeks, 6 days"));
        res_lstr = t_get_time_split_p_lstr_en(input, 3);
        Z_ASSERT_LSTREQUAL(
            res_lstr, LSTR("63 years, 21 weeks, 6 days, 3 hours")
        );
        res_lstr = t_get_time_split_p_lstr_en(input, 42);
        Z_ASSERT_LSTREQUAL(
            res_lstr, LSTR(
                          "63 years, 21 weeks, 6 days, "
                          "3 hours, 33 minutes, "
                          "20 seconds"
                      )
        );
        res_lstr = t_get_time_split_p_lstr_fr(input, 0);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("63 années"));
        res_lstr = t_get_time_split_p_lstr_fr(input, 1);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("63 années, 21 semaines"));
        res_lstr = t_get_time_split_p_lstr_fr(input, 2);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("63 années, 21 semaines, 6 jours"));
        res_lstr = t_get_time_split_p_lstr_fr(input, 3);
        Z_ASSERT_LSTREQUAL(
            res_lstr, LSTR("63 années, 21 semaines, 6 jours, 3 heures")
        );
        res_lstr = t_get_time_split_p_lstr_fr(input, 42);
        Z_ASSERT_LSTREQUAL(
            res_lstr, LSTR(
                          "63 années, 21 semaines, "
                          "6 jours, 3 heures, 33 minutes, "
                          "20 secondes"
                      )
        );

        /* One hour */
        input = 3600;

        res_st = split_time_interval(input);

        Z_ASSERT_EQ(res_st.years, 0);
        Z_ASSERT_EQ(res_st.weeks, 0);
        Z_ASSERT_EQ(res_st.days, 0);
        Z_ASSERT_EQ(res_st.hours, 1);
        Z_ASSERT_EQ(res_st.minutes, 0);
        Z_ASSERT_EQ(res_st.seconds, 0);

        res_lstr = t_get_time_split_lstr_en(input);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 hour"));
        res_lstr = t_get_time_split_lstr_fr(input);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 heure"));
        res_lstr = t_get_time_split_p_lstr_en(input, 0);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 hour"));
        res_lstr = t_get_time_split_p_lstr_en(input, 2);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 hour"));
        res_lstr = t_get_time_split_p_lstr_fr(input, 2);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 heure"));

        /* One day, deux hours, 30 seconds */
        input = 3600 * 26 + 30;

        res_st = split_time_interval(input);

        Z_ASSERT_EQ(res_st.years, 0);
        Z_ASSERT_EQ(res_st.weeks, 0);
        Z_ASSERT_EQ(res_st.days, 1);
        Z_ASSERT_EQ(res_st.hours, 2);
        Z_ASSERT_EQ(res_st.minutes, 0);
        Z_ASSERT_EQ(res_st.seconds, 30);

        res_lstr = t_get_time_split_lstr_en(input);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 day, 2 hours, 30 seconds"));
        res_lstr = t_get_time_split_lstr_fr(input);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 jour, 2 heures, 30 secondes"));
        res_lstr = t_get_time_split_p_lstr_en(input, 0);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 day"));
        res_lstr = t_get_time_split_p_lstr_fr(input, 0);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 jour"));
        res_lstr = t_get_time_split_p_lstr_en(input, 1);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 day, 2 hours"));
        res_lstr = t_get_time_split_p_lstr_fr(input, 1);
        Z_ASSERT_LSTREQUAL(res_lstr, LSTR("1 jour, 2 heures"));
    } Z_TEST_END;

    Z_TEST(t_time_spent_to_str) {
        t_scope;
        struct timeval start_tv;
        lstr_t s;

        lp_gettv(&start_tv);
        start_tv.tv_sec -= 1;
        s = LSTR(t_time_spent_to_str(start_tv));
        Z_ASSERT(lstr_startswith(s, LSTR("1.")), "s=%pL", &s);
        Z_ASSERT(lstr_endswith(s, LSTR(" sec")), "s=%pL", &s);
    } Z_TEST_END;

    Z_TEST(timeval_has_expired) {
        struct timeval refresh_tv;
        struct timeval diff;

        lp_gettv(&refresh_tv);
        refresh_tv.tv_sec -= 1;

        Z_ASSERT_EQ(timeval_has_expired(&refresh_tv, 1050, NULL), false);
        Z_ASSERT_EQ(timeval_has_expired(&refresh_tv, 950, NULL), true);
        Z_ASSERT_EQ(timeval_has_expired(&refresh_tv, 950, NULL), false);

        refresh_tv.tv_sec -= 1;
        Z_ASSERT_EQ(timeval_has_expired(&refresh_tv, 950, &diff), true);
        Z_ASSERT_LE(timeval_to_msec(diff), 1050);
        Z_ASSERT_GE(timeval_to_msec(diff), 950);
    } Z_TEST_END;
} Z_GROUP_END;
