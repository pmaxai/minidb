/* Unicode lookups: see unicode.h. Tables in unicode_data.c. */
#include "unicode.h"

UcClass uc_class(uint32_t cp) {
    if (cp < 0x80) {
        if (cp < 0x20 || cp == 0x7F) return UC_OTHER;
        if (cp == ' ') return UC_ZS;
        if ((cp >= '0' && cp <= '9') || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return UC_ELSE;
        /* ASCII symbols $+<=>^`|~ are Sc/Sm/Sk, not P */
        if (cp == '$' || cp == '+' || cp == '<' || cp == '=' || cp == '>' || cp == '^' || cp == '`' ||
            cp == '|' || cp == '~') {
            return UC_ELSE;
        }
        return UC_PUNCT;
    }
    size_t lo = 0, hi = uc_class_count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (cp > uc_class_ranges[mid].hi) lo = mid + 1;
        else if (cp < uc_class_ranges[mid].lo) hi = mid;
        else return (UcClass)uc_class_ranges[mid].cls;
    }
    return UC_OTHER;
}

bool uc_is_white_space(uint32_t cp) {
    return (cp >= 9 && cp <= 13) || cp == 0x20 || cp == 0x85 || cp == 0xA0 || cp == 0x1680 ||
           (cp >= 0x2000 && cp <= 0x200A) || cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F ||
           cp == 0x3000;
}

static const UcMap *find_map(const UcMap *m, size_t n, uint32_t cp) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (m[mid].cp < cp) lo = mid + 1;
        else if (m[mid].cp > cp) hi = mid;
        else return &m[mid];
    }
    return NULL;
}

int uc_lower_full(uint32_t cp, uint32_t out[2]) {
    if (cp < 0x80) {
        out[0] = cp >= 'A' && cp <= 'Z' ? cp + 32 : cp;
        return 1;
    }
    const UcMap *m = find_map(uc_lower, uc_lower_count, cp);
    if (!m) {
        out[0] = cp;
        return 1;
    }
    for (uint32_t k = 0; k < m->n && k < 2; k++) out[k] = uc_pool[m->off + k];
    return m->n < 2 ? (int)m->n : 2;
}

int uc_decompose(uint32_t cp, uint32_t out[4]) {
    if (cp < 0xC0) {
        out[0] = cp;
        return 1;
    }
    if (cp >= 0xAC00 && cp <= 0xD7A3) { /* Hangul syllable: L V [T] */
        uint32_t s = cp - 0xAC00;
        out[0] = 0x1100 + s / 588;
        out[1] = 0x1161 + (s % 588) / 28;
        if (s % 28 == 0) return 2;
        out[2] = 0x11A7 + s % 28;
        return 3;
    }
    const UcMap *m = find_map(uc_decomp, uc_decomp_count, cp);
    if (!m) {
        out[0] = cp;
        return 1;
    }
    for (uint32_t k = 0; k < m->n && k < 4; k++) out[k] = uc_pool[m->off + k];
    return m->n < 4 ? (int)m->n : 4;
}

int utf8_put(char *o, uint32_t cp) {
    if (cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        o[0] = (char)(0xC0 | (cp >> 6));
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12));
        o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18));
    o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}
