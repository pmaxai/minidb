/* Date and time functions (SPEC stage 13): date, time, datetime,
 * julianday, unixepoch, strftime, timediff and CURRENT_DATE/TIME/
 * TIMESTAMP, with SQLite's time values, modifiers and formats
 * (reference/sqlite-doc/lang_datefunc.html). Time is kept as SQLite keeps
 * it: a julian day number in milliseconds (iJD) and/or Y-M-D and h:m:s
 * fields, each part computed from the other when wanted. Any error gives
 * NULL. 'now' is read once per statement.
 *
 * Ownership: results live in the statement arena. */
#include "func_more.h"

#include "strbuf.h"
#include "util.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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

/* ---- 'now', once per statement ---- */

static _Thread_local int64_t now_jd;
static _Thread_local uint64_t now_seq, stmt_seq = 1;

void datetime_statement_start(void) {
    stmt_seq++;
}

static int64_t current_jd(void) {
    if (now_seq != stmt_seq) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        now_jd = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000 + 210866760000000LL;
        now_seq = stmt_seq;
    }
    return now_jd;
}

static bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

/* sqlite3AtoF > 0: the whole text (spaces around allowed) is a number. */
static bool atof_whole(const char *z, size_t n, double *out) {
    size_t i = 0;
    while (i < n && is_space(z[i])) i++;
    size_t start = i;
    if (i < n && (z[i] == '+' || z[i] == '-')) i++;
    size_t nd = 0;
    while (i < n && is_digit(z[i])) i++, nd++;
    if (i < n && z[i] == '.') {
        i++;
        while (i < n && is_digit(z[i])) i++, nd++;
    }
    if (!nd) return false;
    if (i < n && (z[i] == 'e' || z[i] == 'E')) {
        size_t j = i + 1;
        if (j < n && (z[j] == '+' || z[j] == '-')) j++;
        if (!(j < n && is_digit(z[j]))) return false;
        while (j < n && is_digit(z[j])) j++;
        i = j;
    }
    size_t end = i;
    while (i < n && is_space(z[i])) i++;
    if (i != n) return false;
    const char *p = z + start;
    size_t len = end - start;
    bool neg = *p == '-';
    if (*p == '+' || *p == '-') p++, len--;
    double r;
    if (parse_double(p, len, &r) == 0) return false;
    *out = neg ? -r : r;
    return true;
}

/* getDigits: fields "NminMAXsep" (N digits, value in [min, max], then the
 * separator, '\0' after the last); returns how many were read. */
static int get_digits(const char *z, const char *fmt, int *v1, int *v2, int *v3) {
    static const int mx[] = {12, 14, 24, 31, 59, 14712};
    int *out[3] = {v1, v2, v3};
    int cnt = 0;
    char next;
    do {
        int ndig = fmt[0] - '0', min = fmt[1] - '0', max = mx[fmt[2] - 'a'];
        next = fmt[3];
        int val = 0;
        while (ndig--) {
            if (!is_digit(*z)) return cnt;
            val = val * 10 + *z - '0';
            z++;
        }
        if (val < min || val > max || (next != 0 && next != *z)) return cnt;
        *out[cnt] = val;
        z++;
        cnt++;
        fmt += 4;
    } while (next);
    return cnt;
}

static int parse_timezone(const char *z, DateTime *p) {
    while (is_space(*z)) z++;
    p->tz = 0;
    int sgn;
    char c = *z;
    if (c == '-') {
        sgn = -1;
    } else if (c == '+') {
        sgn = 1;
    } else if (c == 'Z' || c == 'z') {
        z++;
        p->isLocal = false;
        p->isUtc = true;
        goto zulu;
    } else {
        return c != 0;
    }
    z++;
    int hr, mn;
    if (get_digits(z, "20b:20e", &hr, &mn, NULL) != 2) return 1;
    z += 5;
    p->tz = sgn * (mn + hr * 60);
zulu:
    while (is_space(*z)) z++;
    return *z != 0;
}

static int parse_hhmmss(const char *z, DateTime *p) {
    int h, m, s;
    double ms = 0.0;
    if (get_digits(z, "20c:20e", &h, &m, NULL) != 2) return 1;
    z += 5;
    if (*z == ':') {
        z++;
        if (get_digits(z, "20e", &s, NULL, NULL) != 1) return 1;
        z += 2;
        if (*z == '.' && is_digit(z[1])) {
            double scale = 1.0;
            z++;
            while (is_digit(*z)) {
                ms = ms * 10.0 + *z - '0';
                scale *= 10.0;
                z++;
            }
            ms /= scale;
            if (ms > 0.999) ms = 0.999;
        }
    } else {
        s = 0;
    }
    if (h == 24 && (m || s || ms > 0)) return 1; /* (24:00:00 is the end of the day, the only time past 23:59:59.999) */
    p->validJD = false;
    p->rawS = false;
    p->validHMS = true;
    p->h = h;
    p->m = m;
    p->s = s + ms;
    return parse_timezone(z, p);
}

static void datetime_error(DateTime *p) {
    memset(p, 0, sizeof *p);
    p->isError = true;
}

static void compute_jd(DateTime *p) {
    if (p->validJD) return;
    int Y, M, D;
    if (p->validYMD) {
        Y = p->Y;
        M = p->M;
        D = p->D;
    } else {
        Y = 2000;
        M = 1;
        D = 1;
    }
    if (Y < -4713 || Y > 9999 || p->rawS) {
        datetime_error(p);
        return;
    }
    if (M <= 2) {
        Y--;
        M += 12;
    }
    int A = Y / 100;
    int B = 2 - A + (A / 4);
    int X1 = 36525 * (Y + 4716) / 100;
    int X2 = 306001 * (M + 1) / 10000;
    p->iJD = (int64_t)((X1 + X2 + D + B - 1524.5) * 86400000);
    p->validJD = true;
    if (p->validHMS) {
        p->iJD += p->h * 3600000 + p->m * 60000 + (int64_t)(p->s * 1000 + 0.5);
        if (p->tz) {
            p->iJD -= p->tz * 60000;
            p->validYMD = false;
            p->validHMS = false;
            p->tz = 0;
            p->isUtc = true;
            p->isLocal = false;
        }
    }
}

static void compute_floor(DateTime *p) {
    if (p->D <= 28) p->nFloor = 0;
    else if ((1 << p->M) & 0x15aa) p->nFloor = 0;
    else if (p->M != 2) p->nFloor = p->D == 31;
    else if (p->Y % 4 != 0 || (p->Y % 100 == 0 && p->Y % 400 != 0)) p->nFloor = p->D - 28;
    else p->nFloor = p->D - 29;
}

static int parse_ymd(const char *z, DateTime *p) {
    bool neg = false;
    if (z[0] == '-') {
        z++;
        neg = true;
    }
    int Y, M, D;
    if (get_digits(z, "40f-21a-21d", &Y, &M, &D) != 3) return 1;
    z += 10;
    while (is_space(*z) || *z == 'T') z++;
    if (parse_hhmmss(z, p) == 0) {
    } else if (*z == 0) {
        p->validHMS = false;
    } else {
        return 1;
    }
    p->validJD = false;
    p->validYMD = true;
    p->Y = neg ? -Y : Y;
    p->M = M;
    p->D = D;
    compute_floor(p);
    if (p->tz) compute_jd(p);
    return 0;
}

static void clear_ymd_hms_tz(DateTime *p) {
    p->validYMD = false;
    p->validHMS = false;
    p->tz = 0;
}

static _Thread_local bool clock_read; /* 'now', 'localtime' or 'utc' was used */

static int set_now(DateTime *p) {
    clock_read = true;
    p->iJD = current_jd();
    p->validJD = true;
    p->isUtc = true;
    p->isLocal = false;
    clear_ymd_hms_tz(p);
    return 0;
}

static void set_raw_number(DateTime *p, double r) {
    p->s = r;
    p->rawS = true;
    if (r >= 0.0 && r < 5373484.5) {
        p->iJD = (int64_t)(r * 86400000.0 + 0.5);
        p->validJD = true;
    }
}

static bool streq_nocase(const char *a, const char *b) {
    return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0;
}

static int parse_date_or_time(const char *z, DateTime *p) {
    double r;
    if (parse_ymd(z, p) == 0 || parse_hhmmss(z, p) == 0) {
        if (p->validHMS && p->h == 24) { /* the next day's 00:00 */
            compute_jd(p);
            clear_ymd_hms_tz(p);
        }
        return p->isError;
    }
    if (streq_nocase(z, "now")) return set_now(p);
    if (atof_whole(z, strlen(z), &r)) {
        set_raw_number(p, r);
        return 0;
    }
    if (streq_nocase(z, "subsec") || streq_nocase(z, "subsecond")) {
        p->useSubsec = true;
        return set_now(p);
    }
    return 1;
}

#define MAX_IJD 464269060799999LL

static bool valid_jd(int64_t iJD) {
    return iJD >= 0 && iJD <= MAX_IJD;
}

static void compute_ymd(DateTime *p) {
    if (p->validYMD) return;
    if (!p->validJD) {
        p->Y = 2000;
        p->M = 1;
        p->D = 1;
    } else if (!valid_jd(p->iJD)) {
        datetime_error(p);
        return;
    } else {
        int Z = (int)((p->iJD + 43200000) / 86400000);
        int alpha = (int)((Z + 32044.75) / 36524.25) - 52;
        int A = Z + 1 + alpha - ((alpha + 100) / 4) + 25;
        int B = A + 1524;
        int C = (int)((B - 122.1) / 365.25);
        int D = (36525 * (C & 32767)) / 100;
        int E = (int)((B - D) / 30.6001);
        int X1 = (int)(30.6001 * E);
        p->D = B - D - X1;
        p->M = E < 14 ? E - 1 : E - 13;
        p->Y = p->M > 2 ? C - 4716 : C - 4715;
    }
    p->validYMD = true;
}

static void compute_hms(DateTime *p) {
    if (p->validHMS) return;
    compute_jd(p);
    int day_ms = (int)((p->iJD + 43200000) % 86400000);
    p->s = (day_ms % 60000) / 1000.0;
    int day_min = day_ms / 60000;
    p->m = day_min % 60;
    p->h = day_min / 60;
    p->rawS = false;
    p->validHMS = true;
}

static void compute_ymd_hms(DateTime *p) {
    compute_ymd(p);
    compute_hms(p);
}

/* localtime_r for the time; years outside 1970-2037 mapped to one inside
 * with the same leap pattern, as SQLite does. */
static int to_localtime(DateTime *p) {
    compute_jd(p);
    int year_diff = 0;
    time_t t;
    if (p->iJD < 2108667600LL * 100000 || p->iJD > 2130141456LL * 100000) {
        DateTime x = *p;
        compute_ymd_hms(&x);
        year_diff = (2000 + x.Y % 4) - x.Y;
        x.Y += year_diff;
        x.validJD = false;
        compute_jd(&x);
        t = (time_t)(x.iJD / 1000 - 210866760000LL);
    } else {
        t = (time_t)(p->iJD / 1000 - 210866760000LL);
    }
    struct tm lt;
    memset(&lt, 0, sizeof lt);
    if (!localtime_r(&t, &lt)) return 1;
    p->Y = lt.tm_year + 1900 - year_diff;
    p->M = lt.tm_mon + 1;
    p->D = lt.tm_mday;
    p->h = lt.tm_hour;
    p->m = lt.tm_min;
    p->s = lt.tm_sec + (double)(p->iJD % 1000) * 0.001;
    p->validYMD = true;
    p->validHMS = true;
    p->validJD = false;
    p->rawS = false;
    p->tz = 0;
    p->isError = false;
    return 0;
}

static const struct {
    int n;
    const char *name;
    double limit, xform;
} XFORM[] = {
    {6, "second", 4.6427e+14, 1.0},     {6, "minute", 7.7379e+12, 60.0},
    {4, "hour", 1.2897e+11, 3600.0},    {3, "day", 5373485.0, 86400.0},
    {5, "month", 176546.0, 2592000.0},  {4, "year", 14713.0, 31536000.0},
};

static void auto_adjust(DateTime *p) {
    if (!p->rawS || p->validJD) {
        p->rawS = false;
    } else if (p->s >= -210866760000.0 && p->s <= 253402300799.0) {
        double r = p->s * 1000.0 + 210866760000000.0;
        clear_ymd_hms_tz(p);
        p->iJD = (int64_t)(r + 0.5);
        p->validJD = true;
        p->rawS = false;
    }
}

/* One modifier (NUL-terminated z); 0 on success. idx: its argument
 * position (1 = right after the time value). */
static int parse_modifier(const char *z, DateTime *p, int idx) {
    int rc = 1;
    double r;
    int n;
    char c0 = z[0] >= 'A' && z[0] <= 'Z' ? (char)(z[0] + 32) : z[0];
    switch (c0) {
    case 'a':
        if (streq_nocase(z, "auto")) {
            if (idx > 1) return 1;
            auto_adjust(p);
            rc = 0;
        }
        break;
    case 'c':
        if (streq_nocase(z, "ceiling")) {
            compute_jd(p);
            clear_ymd_hms_tz(p);
            rc = 0;
            p->nFloor = 0;
        }
        break;
    case 'f':
        if (streq_nocase(z, "floor")) {
            compute_jd(p);
            p->iJD -= p->nFloor * 86400000LL;
            clear_ymd_hms_tz(p);
            rc = 0;
        }
        break;
    case 'j':
        if (streq_nocase(z, "julianday")) {
            if (idx > 1) return 1;
            if (p->validJD && p->rawS) {
                rc = 0;
                p->rawS = false;
            }
        }
        break;
    case 'l':
        if (streq_nocase(z, "localtime")) {
            clock_read = true;
            rc = p->isLocal ? 0 : to_localtime(p);
            p->isUtc = false;
            p->isLocal = true;
        }
        break;
    case 'u':
        if (streq_nocase(z, "unixepoch") && p->rawS) {
            if (idx > 1) return 1;
            r = p->s * 1000.0 + 210866760000000.0;
            if (r >= 0.0 && r < 464269060800000.0) {
                clear_ymd_hms_tz(p);
                p->iJD = (int64_t)(r + 0.5);
                p->validJD = true;
                p->rawS = false;
                rc = 0;
            }
        } else if (streq_nocase(z, "utc")) {
            clock_read = true;
            if (!p->isUtc) {
                compute_jd(p);
                int64_t orig = p->iJD, guess = orig, err = 0;
                int cnt = 0;
                do {
                    DateTime nw;
                    memset(&nw, 0, sizeof nw);
                    guess -= err;
                    nw.iJD = guess;
                    nw.validJD = true;
                    if (to_localtime(&nw)) return 1;
                    compute_jd(&nw);
                    err = nw.iJD - orig;
                } while (err && cnt++ < 3);
                memset(p, 0, sizeof *p);
                p->iJD = guess;
                p->validJD = true;
                p->isUtc = true;
                p->isLocal = false;
            }
            rc = 0;
        }
        break;
    case 'w':
        if (ascii_casecmp_n(z, strlen(z) < 8 ? strlen(z) : 8, "weekday ", 8) == 0 &&
            atof_whole(z + 8, strlen(z + 8), &r) && r > -7.0 && r < 7.0 && (n = (int)r) == r) {
            const bool back = signbit(r); /* (weekday -5: the last Friday up to that day, -0: Sunday) */
            n = abs(n);
            compute_ymd_hms(p);
            p->tz = 0;
            p->validJD = false;
            compute_jd(p);
            int64_t Z = ((p->iJD + 129600000) / 86400000) % 7;
            if (Z > n && !back) Z -= 7;
            if (Z < n && back) Z += 7;
            p->iJD += (n - Z) * 86400000LL;
            clear_ymd_hms_tz(p);
            rc = 0;
        }
        break;
    case 'e': { /* end of month, year, day: its last millisecond */
        const char *what = z + 7;
        if (ascii_casecmp_n(z, strlen(z) < 7 ? strlen(z) : 7, "end of ", 7) != 0 || (!p->validJD && !p->validYMD && !p->validHMS)) break;
        const bool month = streq_nocase(what, "month"), year = streq_nocase(what, "year");
        if (!month && !year && !streq_nocase(what, "day")) break;
        compute_ymd(p);
        p->validHMS = true;
        p->h = p->m = 0;
        p->s = 0.0;
        p->rawS = false;
        p->tz = 0;
        p->validJD = false;
        if (year) p->M = 12;
        const bool leap = p->Y % 4 == 0 && (p->Y % 100 != 0 || p->Y % 400 == 0);
        if (year || month) p->D = p->M == 2 ? 28 + leap : 30 + (p->M + p->M / 8) % 2;
        compute_jd(p);
        p->iJD += 86400000 - 1;
        clear_ymd_hms_tz(p);
        rc = 0;
        break;
    }
    case 's':
        if (ascii_casecmp_n(z, strlen(z) < 9 ? strlen(z) : 9, "start of ", 9) != 0) {
            if (streq_nocase(z, "subsec") || streq_nocase(z, "subsecond")) {
                p->useSubsec = true;
                rc = 0;
            }
            break;
        }
        if (!p->validJD && !p->validYMD && !p->validHMS) break;
        z += 9;
        compute_ymd(p);
        p->validHMS = true;
        p->h = p->m = 0;
        p->s = 0.0;
        p->rawS = false;
        p->tz = 0;
        p->validJD = false;
        if (streq_nocase(z, "month")) {
            p->D = 1;
            rc = 0;
        } else if (streq_nocase(z, "year")) {
            p->M = 1;
            p->D = 1;
            rc = 0;
        } else if (streq_nocase(z, "day")) {
            rc = 0;
        }
        break;
    case '+': case '-': case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7':
    case '8': case '9': {
        const char *z2 = z;
        char z0 = z[0];
        int Y, M, D, h, m, x;
        for (n = 1; z[n]; n++) {
            if (z[n] == ':') break;
            if (is_space(z[n])) break;
            if (z[n] == '-') {
                if (n == 5 && get_digits(&z[1], "40f", &Y, NULL, NULL) == 1) break;
                if (n == 6 && get_digits(&z[1], "50f", &Y, NULL, NULL) == 1) break;
            }
        }
        if (!atof_whole(z, (size_t)n, &r)) break;
        if (z[n] == '-') {
            if (z0 != '+' && z0 != '-') break;
            if (n == 5) {
                if (get_digits(&z[1], "40f-20a-20d", &Y, &M, &D) != 3) break;
            } else {
                if (get_digits(&z[1], "50f-20a-20d", &Y, &M, &D) != 3) break;
                z++;
            }
            if (M >= 12 || D >= 31) break;
            compute_ymd_hms(p);
            p->validJD = false;
            if (z0 == '-') {
                p->Y -= Y;
                p->M -= M;
                D = -D;
            } else {
                p->Y += Y;
                p->M += M;
            }
            x = p->M > 0 ? (p->M - 1) / 12 : (p->M - 12) / 12;
            p->Y += x;
            p->M -= x * 12;
            compute_floor(p);
            compute_jd(p);
            p->validHMS = false;
            p->validYMD = false;
            p->iJD += (int64_t)D * 86400000;
            if (z[11] == 0) {
                rc = 0;
                break;
            }
            if (is_space(z[11]) && get_digits(&z[12], "20c:20e", &h, &m, NULL) == 2) {
                z2 = &z[12];
                n = 2;
            } else {
                break;
            }
        }
        if (z2[n] == ':') {
            DateTime tx;
            if (!is_digit(*z2)) z2++;
            memset(&tx, 0, sizeof tx);
            if (parse_hhmmss(z2, &tx)) break;
            compute_jd(&tx);
            tx.iJD -= 43200000;
            int64_t day = tx.iJD / 86400000;
            tx.iJD -= day * 86400000;
            if (tx.validHMS && tx.h == 24) tx.iJD += 86400000;
            if (z0 == '-') tx.iJD = -tx.iJD;
            compute_jd(p);
            clear_ymd_hms_tz(p);
            p->iJD += tx.iJD;
            rc = 0;
            break;
        }
        z += n;
        while (is_space(*z)) z++;
        n = (int)strlen(z);
        if (n < 3 || n > 10) break;
        if (z[n - 1] == 's' || z[n - 1] == 'S') n--;
        compute_jd(p);
        double rounder = r < 0 ? -0.5 : 0.5;
        p->nFloor = 0;
        for (int i = 0; i < 6; i++) {
            if (XFORM[i].n == n && ascii_casecmp_n(XFORM[i].name, (size_t)n, z, (size_t)n) == 0 &&
                r > -XFORM[i].limit && r < XFORM[i].limit) {
                if (i == 4) {
                    compute_ymd_hms(p);
                    p->M += (int)r;
                    x = p->M > 0 ? (p->M - 1) / 12 : (p->M - 12) / 12;
                    p->Y += x;
                    p->M -= x * 12;
                    compute_floor(p);
                    p->validJD = false;
                    r -= (int)r;
                } else if (i == 5) {
                    int y = (int)r;
                    compute_ymd_hms(p);
                    p->Y += y;
                    compute_floor(p);
                    p->validJD = false;
                    r -= (int)r;
                }
                compute_jd(p);
                p->iJD += (int64_t)(r * 1000.0 * XFORM[i].xform + rounder);
                rc = 0;
                break;
            }
        }
        clear_ymd_hms_tz(p);
        break;
    }
    default: break;
    }
    return rc;
}

/* A value as C text (NULL for SQL NULL), cut at a NUL byte. */
static const char *arg_text(EvalCtx *ctx, Value v) {
    if (v.type == VT_NULL) return NULL;
    v = value_to_text(ctx->arena, v);
    char *z = arena_alloc_raw(ctx->arena, (size_t)v.n + 1);
    memcpy(z, v.u.s, v.n);
    z[v.n] = 0;
    return z;
}

bool clock_error(const Expr *call, DbError *err) {
    static const char *const where[] = {"", "a CHECK constraint", "a generated column", "an index"};
    db_error(err, "syntax_error", ERR_AT_STATEMENT, "non-deterministic use of %s() in %s", call->name, where[call->pure]);
    db_error_hint(err, "'now' and 'localtime' give another value every time: %s",
                  call->pure == PURE_CHECK ? "compare with the time in a BEFORE INSERT trigger, or in the statement" : "keep the time in a column of its own (DEFAULT CURRENT_TIMESTAMP), or compute with 'now' in the query");
    return false;
}

/* Did call read the clock where the answer must stay the same? (Then the
 * error is set.) */
static bool clock_refused(EvalCtx *ctx, const Expr *call) {
    return clock_read && call->pure && !clock_error(call, ctx->err);
}

/* The time value and modifiers → p; false: the result is NULL (or an
 * error: undated). */
static bool read_date(EvalCtx *ctx, int argc, const Value *argv, DateTime *p) {
    memset(p, 0, sizeof *p);
    if (argc == 0) return set_now(p) == 0;
    if (argv[0].type == VT_INT || argv[0].type == VT_REAL) {
        set_raw_number(p, value_as_real(argv[0]));
    } else {
        const char *z = arg_text(ctx, argv[0]);
        if (!z || parse_date_or_time(z, p)) return false;
    }
    for (int i = 1; i < argc; i++) {
        const char *z = arg_text(ctx, argv[i]);
        if (!z || parse_modifier(z, p, i)) return false;
    }
    compute_jd(p);
    if (p->isError || !valid_jd(p->iJD)) return false;
    if (argc == 1 && p->validYMD && p->D > 28) p->validYMD = false; /* 2023-02-31 → 2023-03-03 */
    return true;
}

static bool is_date(EvalCtx *ctx, const Expr *call, int argc, const Value *argv, DateTime *p) {
    clock_read = false;
    return read_date(ctx, argc, argv, p) && !clock_refused(ctx, call);
}

/* What a function returns after is_date was false: NULL, or the error. */
static bool undated(EvalCtx *ctx, const Expr *call, Value *out) {
    *out = v_null();
    return !clock_refused(ctx, call);
}

static Value text_result(EvalCtx *ctx, const char *s, size_t n) {
    return v_text(arena_strndup(ctx->arena, s, n), (uint32_t)n);
}

static bool fn_julianday(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    compute_jd(&x);
    *out = v_real((double)x.iJD / 86400000.0);
    return true;
}

static bool fn_unixepoch(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    compute_jd(&x);
    if (x.useSubsec) *out = v_real((double)(x.iJD - 210866760000000LL) / 1000.0);
    else *out = v_int(x.iJD / 1000 - 210866760000LL);
    return true;
}

/* v, 0 or more, as so many digits at p; behind them. */
static char *digits(char *p, int v, int n) {
    for (int i = n; i--; v /= 10) p[i] = (char)('0' + v % 10);
    return p + n;
}

static int fmt_ymd(char *b, const DateTime *x) {
    char *p = b;
    if (x->Y < 0) *p++ = '-';
    p = digits(p, (x->Y < 0 ? -x->Y : x->Y) % 10000, 4);
    *p++ = '-';
    p = digits(p, x->M % 100, 2);
    *p++ = '-';
    return (int)(digits(p, x->D % 100, 2) - b);
}

static int fmt_hms(char *b, const DateTime *x) {
    const int ms = x->useSubsec ? (int)(1000.0 * x->s + 0.5) : 0;
    char *p = digits(b, x->h % 100, 2);
    *p++ = ':';
    p = digits(p, x->m % 100, 2);
    *p++ = ':';
    p = digits(p, (x->useSubsec ? ms / 1000 : (int)x->s) % 100, 2);
    if (x->useSubsec) {
        *p++ = '.';
        p = digits(p, ms % 1000, 3);
    }
    return (int)(p - b);
}

static bool fn_datetime(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    compute_ymd_hms(&x);
    char b[48];
    int n = fmt_ymd(b, &x);
    b[n++] = ' ';
    n += fmt_hms(b + n, &x);
    *out = text_result(ctx, b, (size_t)n);
    return true;
}

static bool fn_date(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    compute_ymd(&x);
    char b[24];
    int n = fmt_ymd(b, &x);
    *out = text_result(ctx, b, (size_t)n);
    return true;
}

static bool fn_time(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    DateTime x;
    if (!is_date(ctx, call, argc, argv, &x)) return undated(ctx, call, out);
    compute_hms(&x);
    char b[24];
    int n = fmt_hms(b, &x);
    *out = text_result(ctx, b, (size_t)n);
    return true;
}

static int days_after_jan01(const DateTime *d) {
    DateTime j = *d;
    j.validJD = false;
    j.M = 1;
    j.D = 1;
    compute_jd(&j);
    return (int)((d->iJD - j.iJD + 43200000) / 86400000);
}

static int days_after_monday(const DateTime *d) {
    return (int)(((d->iJD + 43200000) / 86400000) % 7);
}

static int days_after_sunday(const DateTime *d) {
    return (int)(((d->iJD + 129600000) / 86400000) % 7);
}

/* %.16g as SQLite's printf prints it (only %J needs it). */
static void put_g16(StrBuf *sb, double r) {
    Value fmt = v_text("%.16g", 5);
    Value args[2] = {fmt, v_real(r)};
    EvalCtx dummy = {0};
    Arena a;
    arena_init(&a, 256);
    dummy.arena = &a;
    Value out;
    if (fn_printf(&dummy, NULL, 2, args, &out) && out.type == VT_TEXT) sb_append(sb, out.u.s, out.n);
    arena_free(&a);
}

/* %02d and the like. */
static void put_int(StrBuf *sb, int v, int n) {
    static const int limit[] = {1, 10, 100, 1000, 10000};
    if (v < 0 || v >= limit[n]) {
        sb_printf(sb, "%0*d", n, v);
        return;
    }
    char b[8];
    sb_append(sb, b, (size_t)(digits(b, v, n) - b));
}

static bool fn_strftime(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    *out = v_null();
    if (argc == 0) return true;
    const char *f = arg_text(ctx, argv[0]);
    DateTime x;
    if (!f) return true;
    if (!is_date(ctx, call, argc - 1, argv + 1, &x)) return undated(ctx, call, out);
    compute_jd(&x);
    compute_ymd_hms(&x);
    StrBuf sb;
    sb_init(&sb);
    for (size_t i = 0; f[i]; i++) {
        if (f[i] != '%') {
            sb_putc(&sb, f[i]);
            continue;
        }
        char cf = f[++i];
        switch (cf) {
        case 'd': put_int(&sb, x.D, 2); break;
        case 'e': sb_printf(&sb, "%2d", x.D); break;
        case 'f': {
            double s = x.s;
            if (s > 59.999) s = 59.999;
            sb_printf(&sb, "%06.3f", s);
            break;
        }
        case 'F': sb_printf(&sb, "%04d-%02d-%02d", x.Y, x.M, x.D); break;
        case 'G':
        case 'g': {
            DateTime y = x;
            y.iJD += (3 - days_after_monday(&x)) * 86400000LL;
            y.validYMD = false;
            compute_ymd(&y);
            if (cf == 'g') put_int(&sb, y.Y % 100, 2);
            else put_int(&sb, y.Y, 4);
            break;
        }
        case 'H': put_int(&sb, x.h, 2); break;
        case 'k': sb_printf(&sb, "%2d", x.h); break;
        case 'I':
        case 'l': {
            int h = x.h;
            if (h > 12) h -= 12;
            if (h == 0) h = 12;
            sb_printf(&sb, cf == 'I' ? "%02d" : "%2d", h);
            break;
        }
        case 'j': put_int(&sb, days_after_jan01(&x) + 1, 3); break;
        case 'J': put_g16(&sb, (double)x.iJD / 86400000.0); break;
        case 'm': put_int(&sb, x.M, 2); break;
        case 'M': put_int(&sb, x.m, 2); break;
        case 'p': sb_puts(&sb, x.h >= 12 ? "PM" : "AM"); break;
        case 'P': sb_puts(&sb, x.h >= 12 ? "pm" : "am"); break;
        case 'R': sb_printf(&sb, "%02d:%02d", x.h, x.m); break;
        case 's':
            if (x.useSubsec) sb_printf(&sb, "%.3f", (double)(x.iJD - 210866760000000LL) / 1000.0);
            else sb_printf(&sb, "%lld", (long long)(x.iJD / 1000 - 210866760000LL));
            break;
        case 'S': put_int(&sb, (int)x.s, 2); break;
        case 'T': sb_printf(&sb, "%02d:%02d:%02d", x.h, x.m, (int)x.s); break;
        case 'u':
        case 'w': {
            char c = (char)(days_after_sunday(&x) + '0');
            if (c == '0' && cf == 'u') c = '7';
            sb_putc(&sb, c);
            break;
        }
        case 'U': put_int(&sb, (days_after_jan01(&x) - days_after_sunday(&x) + 7) / 7, 2); break;
        case 'V': {
            DateTime y = x;
            y.iJD += (3 - days_after_monday(&x)) * 86400000LL;
            y.validYMD = false;
            compute_ymd(&y);
            put_int(&sb, days_after_jan01(&y) / 7 + 1, 2);
            break;
        }
        case 'W': put_int(&sb, (days_after_jan01(&x) - days_after_monday(&x) + 7) / 7, 2); break;
        case 'Y': put_int(&sb, x.Y, 4); break;
        case '%': sb_putc(&sb, '%'); break;
        default: sb_free(&sb); return true; /* unknown: NULL */
        }
    }
    *out = text_result(ctx, sb.buf ? sb.buf : "", sb.len);
    sb_free(&sb);
    return true;
}

static bool fn_timediff(EvalCtx *ctx, const Expr *call, int argc, Value *argv, Value *out) {
    (void)argc;
    *out = v_null();
    DateTime d1, d2;
    if (!is_date(ctx, call, 1, &argv[0], &d1) || !is_date(ctx, call, 1, &argv[1], &d2)) return undated(ctx, call, out);
    compute_ymd_hms(&d1);
    compute_ymd_hms(&d2);
    char sign;
    int Y, M;
    if (d1.iJD >= d2.iJD) {
        sign = '+';
        Y = d1.Y - d2.Y;
        if (Y) {
            d2.Y = d1.Y;
            d2.validJD = false;
            compute_jd(&d2);
        }
        M = d1.M - d2.M;
        if (M < 0) {
            Y--;
            M += 12;
        }
        if (M != 0) {
            d2.M = d1.M;
            d2.validJD = false;
            compute_jd(&d2);
        }
        while (d1.iJD < d2.iJD) {
            M--;
            if (M < 0) {
                M = 11;
                Y--;
            }
            d2.M--;
            if (d2.M < 1) {
                d2.M = 12;
                d2.Y--;
            }
            d2.validJD = false;
            compute_jd(&d2);
        }
        d1.iJD -= d2.iJD;
        d1.iJD += (int64_t)1486995408 * 100000;
    } else {
        sign = '-';
        Y = d2.Y - d1.Y;
        if (Y) {
            d2.Y = d1.Y;
            d2.validJD = false;
            compute_jd(&d2);
        }
        M = d2.M - d1.M;
        if (M < 0) {
            Y--;
            M += 12;
        }
        if (M != 0) {
            d2.M = d1.M;
            d2.validJD = false;
            compute_jd(&d2);
        }
        while (d1.iJD > d2.iJD) {
            M--;
            if (M < 0) {
                M = 11;
                Y--;
            }
            d2.M++;
            if (d2.M > 12) {
                d2.M = 1;
                d2.Y++;
            }
            d2.validJD = false;
            compute_jd(&d2);
        }
        d1.iJD = d2.iJD - d1.iJD;
        d1.iJD += (int64_t)1486995408 * 100000;
    }
    clear_ymd_hms_tz(&d1);
    compute_ymd_hms(&d1);
    char b[64];
    int n = snprintf(b, sizeof b, "%c%04d-%02d-%02d %02d:%02d:%06.3f", sign, Y, M, d1.D - 1, d1.h, d1.m, d1.s);
    *out = text_result(ctx, b, (size_t)n);
    return true;
}

const FuncDef date_functions[] = {
    {"date", 0, -1, fn_date, false},           {"time", 0, -1, fn_time, false},
    {"datetime", 0, -1, fn_datetime, false},   {"julianday", 0, -1, fn_julianday, false},
    {"unixepoch", 0, -1, fn_unixepoch, false}, {"strftime", 0, -1, fn_strftime, false},
    {"timediff", 2, 2, fn_timediff, false},
};
const size_t n_date_functions = sizeof date_functions / sizeof date_functions[0];
