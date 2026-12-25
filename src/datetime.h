/* Date and time values as SQLite keeps them: a julian day number in
 * milliseconds (iJD) and/or Y-M-D and h:m:s fields, each part computed from
 * the other when wanted; reading them from text and numbers, and the
 * modifiers. The SQL functions over them are in func_date.c. The int results
 * are 0 for right, as SQLite's. */
#ifndef MINIDB_DATETIME_H
#define MINIDB_DATETIME_H

#include <stdbool.h>
#include <stdint.h>

typedef struct DateTime {
    int64_t iJD; /* julian day × 86400000 */
    int Y, M, D;
    int h, m;
    int tz; /* timezone offset in minutes */
    double s;
    bool validJD, validYMD, validHMS;
    int nFloor; /* days back to the month's end ("floor") */
    bool rawS;  /* a bare number in s, not yet a julian day or unix time */
    bool isError, useSubsec, isUtc, isLocal;
} DateTime;

/* A new statement begins: 'now' is read again when it is asked for. */
void datetime_statement_start(void);
/* Set when 'now', 'localtime' or 'utc' was used. */
extern _Thread_local bool dt_clock_read;
/* The time of the statement. */
int dt_set_now(DateTime *p);
/* From a number, or a text ('2024-02-29 12:30', 'now', '2460000.5'). */
void dt_set_raw_number(DateTime *p, double r);
int dt_parse_date_or_time(const char *z, DateTime *p);
/* Applies modifier z ('+1 day', 'start of month', …), the idx-th from 1 on. */
int dt_parse_modifier(const char *z, DateTime *p, int idx);
/* One form from the other, where it is missing. */
void dt_compute_jd(DateTime *p);
void dt_compute_ymd(DateTime *p);
void dt_compute_hms(DateTime *p);
void dt_compute_ymd_hms(DateTime *p);
void dt_clear_ymd_hms_tz(DateTime *p);
/* Up to the end of the year 9999? */
bool dt_valid_jd(int64_t iJD);

#endif
