/* Date and time values: reading them, their two forms, and the modifiers
 * (datetime.h). */
#include "datetime.h"

#include "util.h"
#include "value.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
    if (!p->tz) p->isUtc = true;
zulu:
    while (is_space(*z)) z++;
    return *z != 0;
}

/* HH:MM, HH:MM:SS or HH:MM:SS.SSS, with a time zone after it if it may have
 * one. */
static int parse_hhmmss(const char *z, DateTime *p, bool zone) {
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
    if (zone) return parse_timezone(z, p);
    while (is_space(*z)) z++;
    return *z != 0;
}

static void datetime_error(DateTime *p) {
    memset(p, 0, sizeof *p);
    p->isError = true;
}

void dt_compute_jd(DateTime *p) {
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
        if (p->h == 24) p->validYMD = p->validHMS = false; /* the next day's 00:00 */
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
    if (parse_hhmmss(z, p, true) == 0) {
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
    if (p->tz) dt_compute_jd(p);
    return 0;
}

void dt_clear_ymd_hms_tz(DateTime *p) {
    p->validYMD = false;
    p->validHMS = false;
    p->tz = 0;
}

_Thread_local bool dt_clock_read; /* 'now', 'localtime' or 'utc' was used */

int dt_set_now(DateTime *p) {
    dt_clock_read = true;
    p->iJD = current_jd();
    p->validJD = true;
    p->isUtc = true;
    p->isLocal = false;
    dt_clear_ymd_hms_tz(p);
    return 0;
}

void dt_set_raw_number(DateTime *p, double r) {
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

int dt_parse_date_or_time(const char *z, DateTime *p) {
    double r = 0;
    if (parse_ymd(z, p) == 0 || parse_hhmmss(z, p, true) == 0) {
        if (p->validYMD && p->validHMS && p->h == 24) dt_compute_jd(p);
        return 0;
    }
    if (streq_nocase(z, "now")) return dt_set_now(p);
    if (atof_whole(z, strlen(z), &r)) {
        dt_set_raw_number(p, r);
        return 0;
    }
    if (streq_nocase(z, "subsec") || streq_nocase(z, "subsecond")) {
        p->useSubsec = true;
        return dt_set_now(p);
    }
    return 1;
}

#define MAX_IJD 464269060799999LL

bool dt_valid_jd(int64_t iJD) {
    return iJD >= 0 && iJD <= MAX_IJD;
}

void dt_compute_ymd(DateTime *p) {
    if (p->validYMD) return;
    if (!p->validJD) {
        p->Y = 2000;
        p->M = 1;
        p->D = 1;
    } else if (!dt_valid_jd(p->iJD)) {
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

void dt_compute_hms(DateTime *p) {
    if (p->validHMS) return;
    dt_compute_jd(p);
    int day_ms = (int)((p->iJD + 43200000) % 86400000);
    p->s = (day_ms % 60000) / 1000.0;
    int day_min = day_ms / 60000;
    p->m = day_min % 60;
    p->h = day_min / 60;
    p->rawS = false;
    p->validHMS = true;
}

void dt_compute_ymd_hms(DateTime *p) {
    dt_compute_ymd(p);
    dt_compute_hms(p);
}

/* localtime_r for the time; years outside 1970-2037 mapped to one inside
 * with the same leap pattern, as SQLite does. */
static int to_localtime(DateTime *p) {
    dt_compute_jd(p);
    if (!dt_valid_jd(p->iJD)) return 1;
    int year_diff = 0;
    time_t t;
    if (p->iJD < 2108667600LL * 100000 || p->iJD > 2130141456LL * 100000) {
        DateTime x = *p;
        dt_compute_ymd_hms(&x);
        year_diff = (2000 + x.Y % 4) - x.Y;
        x.Y += year_diff;
        x.validJD = false;
        dt_compute_jd(&x);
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
        dt_clear_ymd_hms_tz(p);
        p->iJD = (int64_t)(r + 0.5);
        p->validJD = true;
        p->rawS = false;
    }
}

/* One modifier (NUL-terminated z); 0 on success. idx: its argument
 * position (1 = right after the time value). */
int dt_parse_modifier(const char *z, DateTime *p, int idx) {
    int rc = 1;
    double r = 0;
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
            dt_compute_jd(p);
            dt_clear_ymd_hms_tz(p);
            rc = 0;
            p->nFloor = 0;
        }
        break;
    case 'f':
        if (streq_nocase(z, "floor")) {
            dt_compute_jd(p);
            p->iJD -= p->nFloor * 86400000LL;
            dt_clear_ymd_hms_tz(p);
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
            dt_clock_read = true;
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
                dt_clear_ymd_hms_tz(p);
                p->iJD = (int64_t)(r + 0.5);
                p->validJD = true;
                p->rawS = false;
                rc = 0;
            }
        } else if (streq_nocase(z, "utc")) {
            dt_clock_read = true;
            if (!p->isUtc) {
                dt_compute_jd(p);
                int64_t orig = p->iJD, guess = orig, err = 0;
                int cnt = 0;
                do {
                    DateTime nw;
                    memset(&nw, 0, sizeof nw);
                    guess -= err;
                    nw.iJD = guess;
                    nw.validJD = true;
                    if (to_localtime(&nw)) return 1;
                    dt_compute_jd(&nw);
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
            dt_compute_ymd_hms(p);
            p->tz = 0;
            p->validJD = false;
            dt_compute_jd(p);
            int64_t Z = ((p->iJD + 129600000) / 86400000) % 7;
            if (Z > n && !back) Z -= 7;
            if (Z < n && back) Z += 7;
            p->iJD += (n - Z) * 86400000LL;
            dt_clear_ymd_hms_tz(p);
            rc = 0;
        }
        break;
    case 'e': { /* end of month, year, day: its last millisecond */
        const char *what = z + 7;
        if (ascii_casecmp_n(z, strlen(z) < 7 ? strlen(z) : 7, "end of ", 7) != 0 || (!p->validJD && !p->validYMD && !p->validHMS)) break;
        const bool month = streq_nocase(what, "month"), year = streq_nocase(what, "year");
        if (!month && !year && !streq_nocase(what, "day")) break;
        dt_compute_ymd(p);
        p->validHMS = true;
        p->h = p->m = 0;
        p->s = 0.0;
        p->rawS = false;
        p->tz = 0;
        p->validJD = false;
        if (year) p->M = 12;
        const bool leap = p->Y % 4 == 0 && (p->Y % 100 != 0 || p->Y % 400 == 0);
        if (year || month) p->D = p->M == 2 ? 28 + leap : 30 + (p->M + p->M / 8) % 2;
        dt_compute_jd(p);
        p->iJD += 86400000 - 1;
        dt_clear_ymd_hms_tz(p);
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
        dt_compute_ymd(p);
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
            dt_compute_ymd_hms(p);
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
            dt_compute_jd(p);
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
            if (parse_hhmmss(z2, &tx, false)) break;
            const bool whole_day = tx.h == 24;
            dt_compute_jd(&tx);
            tx.iJD -= 43200000;
            int64_t day = tx.iJD / 86400000;
            tx.iJD -= day * 86400000;
            if (whole_day) tx.iJD += 86400000;
            if (z0 == '-') tx.iJD = -tx.iJD;
            dt_compute_jd(p);
            dt_clear_ymd_hms_tz(p);
            p->iJD += tx.iJD;
            rc = 0;
            break;
        }
        z += n;
        while (is_space(*z)) z++;
        n = (int)strlen(z);
        if (n < 3 || n > 10) break;
        if (z[n - 1] == 's' || z[n - 1] == 'S') n--;
        dt_compute_jd(p);
        double rounder = r < 0 ? -0.5 : 0.5;
        p->nFloor = 0;
        for (int i = 0; i < 6; i++) {
            if (XFORM[i].n == n && ascii_casecmp_n(XFORM[i].name, (size_t)n, z, (size_t)n) == 0 &&
                r > -XFORM[i].limit && r < XFORM[i].limit) {
                if (i == 4) {
                    dt_compute_ymd_hms(p);
                    p->M += (int)r;
                    x = p->M > 0 ? (p->M - 1) / 12 : (p->M - 12) / 12;
                    p->Y += x;
                    p->M -= x * 12;
                    compute_floor(p);
                    p->validJD = false;
                    r -= (int)r;
                } else if (i == 5) {
                    int y = (int)r;
                    dt_compute_ymd_hms(p);
                    p->Y += y;
                    compute_floor(p);
                    p->validJD = false;
                    r -= (int)r;
                }
                dt_compute_jd(p);
                p->iJD += (int64_t)(r * 1000.0 * XFORM[i].xform + rounder);
                rc = 0;
                break;
            }
        }
        dt_clear_ymd_hms_tz(p);
        break;
    }
    default: break;
    }
    return rc;
}
