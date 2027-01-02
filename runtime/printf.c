/* printf family — FakeCC dialect.
 * Supports %s %ls %c %lc %d %i %u %x %X %p %n %a %A %f %F %e %E %g %G %%,
 * the l/ll length modifiers, field width and precision.
 *
 * Floating point is formatted from an 18-significant-digit decimal expansion
 * computed in long double, which covers the 17 digits a double carries.
 * Asking for more digits than that (e.g. %.25f, or %f on 1e300) prints the
 * extra positions as the expansion happens to end, rather than the exact
 * binary value glibc would show. */
package runtime;

extern void *__fakecc_va_copy(void *dst, void *src);

static void ensure_stdio(void) {
    __rt_stdio_init();
}

static int emit_ch(char **bufp, size_t *left, int *count, FILE *f, char ch) {
    *count = *count + 1;
    if (bufp && *bufp) {
        if (*left > 1) {
            **bufp = ch;
            *bufp = *bufp + 1;
            *left = *left - 1;
        } else if (*left == 1) {
            /* reserve NUL */
        }
        return 0;
    }
    if (f) {
        if (fputc((unsigned char)ch, f) < 0) return -1;
    }
    return 0;
}

/* Digits of `v` in `base` into out[]; returns the length written. */
static int uint_to_buf(char *out, unsigned long long v, int base, int upper) {
    char tmp[32];
    int n = 0;
    if (v == 0) { tmp[0] = '0'; n = 1; }
    else {
        while (v > 0) {
            int d = (int)(v % (unsigned long long)base);
            v = v / (unsigned long long)base;
            if (d < 10) tmp[n] = (char)('0' + d);
            else if (upper) tmp[n] = (char)('A' + d - 10);
            else tmp[n] = (char)('a' + d - 10);
            n = n + 1;
        }
    }
    int i = 0;
    while (i < n) { out[i] = tmp[n - 1 - i]; i = i + 1; }
    return n;
}

static int utf8_put(char *dst, int cap, unsigned int cp) {
    if (cp <= 0x7fu) {
        if (cap < 1) return 0;
        dst[0] = (char)cp;
        return 1;
    }
    if (cp <= 0x7ffu) {
        if (cap < 2) return 0;
        dst[0] = (char)(0xc0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp <= 0xffffu) {
        if (cap < 3) return 0;
        dst[0] = (char)(0xe0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3f));
        dst[2] = (char)(0x80 | (cp & 0x3f));
        return 3;
    }
    if (cap < 4) return 0;
    dst[0] = (char)(0xf0 | (cp >> 18));
    dst[1] = (char)(0x80 | ((cp >> 12) & 0x3f));
    dst[2] = (char)(0x80 | ((cp >> 6) & 0x3f));
    dst[3] = (char)(0x80 | (cp & 0x3f));
    return 4;
}

static int conv_ls(char *body, const int *ws, int precision) {
    int nch = 0;
    int blen = 0;
    while (ws[nch] && (precision < 0 || blen < precision)) {
        unsigned int cp = (unsigned int)ws[nch];
        int n = utf8_put(body + blen, 512 - blen, cp);
        if (n <= 0) break;
        if (precision >= 0 && blen + n > precision) break;
        blen = blen + n;
        nch = nch + 1;
    }
    return blen;
}

static int conv_lc(char *body, unsigned int wc) {
    int n = utf8_put(body, 512, wc);
    if (n < 1) { body[0] = '?'; return 1; }
    return n;
}

/* Decompose a finite, strictly positive value into its leading decimal digits:
 * on return digits[0..n-1] are ASCII and the value is digits * 10^(*exp10).
 * The scaling runs in long double so all 17 digits a double can carry survive
 * it. */
static int decimal_digits(long double a, char *digits, int *exp10) {
    /* Fast path for exact positive integers in [1, 10^18): avoids x87 scaling loops. */
    if (a >= 1.0L && a < 1.0e18L) {
        unsigned long long iv = (unsigned long long)a;
        if ((long double)iv == a) {
            char tmp[24];
            int n = 0;
            while (iv > 0) {
                tmp[n] = (char)('0' + (int)(iv % 10));
                iv = iv / 10;
                n = n + 1;
            }
            for (int i = 0; i < n; i++)
                digits[i] = tmp[n - 1 - i];
            *exp10 = 0;
            return n;
        }
    }
    int e = 0;
    /* Only powers of ten that a double holds exactly appear here: this file is
     * compiled by fakecc itself during the bootstrap, and a literal that has
     * to be rounded would land on different bits depending on whether the
     * compiling compiler used the host strtold or rt's. */
    while (a >= 1.0e18L) { a = a / 1.0e18L; e = e + 18; }
    while (a < 1.0L)     { a = a * 1.0e18L; e = e - 18; }
    while (a >= 1.0e8L)  { a = a / 1.0e8L;  e = e + 8; }
    while (a >= 1.0e2L)  { a = a / 1.0e2L;  e = e + 2; }
    while (a >= 1.0e1L)  { a = a / 1.0e1L;  e = e + 1; }
    /* a is now in [1, 10): lift it to an 18-digit integer.  A double needs 17
     * digits to be identified; the 18th only has to be good enough to tell a
     * true tie (which stays exactly zero here) from a value just off one. */
    a = a * 1.0e17L;
    e = e - 17;
    unsigned long long u = (unsigned long long)a;
    /* Whatever is left below the 18th digit still decides ties, so carry it as
     * one more digit rather than dropping it. */
    long double frac = a - (long double)u;
    int extra = (int)(frac * 10.0L + 0.5L);
    if (extra > 9) extra = 9;
    if (extra == 0 && frac > 0.0L) extra = 1;
    u = u * 10 + (unsigned long long)extra;
    e = e - 1;
    char tmp[32];
    int n = 0;
    while (u > 0) {
        tmp[n] = (char)('0' + (int)(u % 10));
        u = u / 10;
        n = n + 1;
    }
    int i = 0;
    while (i < n) {
        digits[i] = tmp[n - 1 - i];
        i = i + 1;
    }
    *exp10 = e;
    return n;
}

/* Drop the low `k` digits of the expansion.  Ties (a dropped tail of exactly
 * 5000...) go to even, which is what the default FP rounding mode gives and
 * hence what glibc prints; everything else rounds to nearest.
 * Returns the new digit count; *exp10 and digits[] are updated in place. */
static int round_digits(char *digits, int ndig, int *exp10, int k, int min_exp) {
    if (k >= ndig) {
        /* Everything is dropped; only a tail above one half can carry into the
         * (implicit, and therefore even) last kept position. */
        int up = 0;
        if (k == ndig && digits[0] >= '5') {
            up = 1;
            if (digits[0] == '5') {
                int j = 1;
                up = 0;
                while (j < ndig) { if (digits[j] != '0') { up = 1; break; } j = j + 1; }
            }
        }
        digits[0] = (char)(up ? '1' : '0');
        *exp10 = min_exp;
        return 1;
    }
    int first = digits[ndig - k];
    int roundup;
    if (first > '5') roundup = 1;
    else if (first < '5') roundup = 0;
    else {
        int rest = 0;
        int j = ndig - k + 1;
        while (j < ndig) { if (digits[j] != '0') { rest = 1; break; } j = j + 1; }
        if (rest) roundup = 1;
        else roundup = ((digits[ndig - k - 1] - '0') % 2) != 0;  /* tie → even */
    }
    ndig = ndig - k;
    *exp10 = *exp10 + k;
    if (roundup) {
        int i = ndig - 1;
        while (i >= 0) {
            if (digits[i] == '9') { digits[i] = '0'; i = i - 1; }
            else { digits[i] = (char)(digits[i] + 1); break; }
        }
        if (i < 0) {
            /* All nines: 999 + 1 = 1000.  The extra digit widens the
             * expansion; the exponent it is scaled by does not change. */
            int j = ndig;
            while (j > 0) { digits[j] = digits[j - 1]; j = j - 1; }
            digits[0] = '1';
            ndig = ndig + 1;
        }
    }
    return ndig;
}

static int ob_put(char *out, int *n, int cap, char c) {
    if (*n >= cap) return 0;
    out[*n] = c;
    *n = *n + 1;
    return 1;
}

/* Format `a` (non-negative, finite) as %f with `prec` digits after the point.
 * Returns the length written to out. */
static int fmt_fixed(char *out, long double a, int prec, int alt) {
    char digits[40];
    int ndig;
    int e10;
    int cap = 500;
    if (prec > 64) prec = 64;
    if (prec < 0) prec = 0;
    if (a == 0.0L) { digits[0] = '0'; ndig = 1; e10 = -prec; }
    else {
        ndig = decimal_digits(a, digits, &e10);
        int k = -prec - e10;
        if (k > 0) ndig = round_digits(digits, ndig, &e10, k, -prec);
    }
    int n = 0;
    int frac_have = (e10 < 0) ? -e10 : 0;   /* digits sitting after the point */
    int int_have = ndig - frac_have;        /* digits sitting before it */
    if (int_have <= 0) {
        ob_put(out, &n, cap, '0');
    } else {
        int i = 0;
        while (i < int_have) { ob_put(out, &n, cap, digits[i]); i = i + 1; }
        int z = 0;
        while (z < e10) { ob_put(out, &n, cap, '0'); z = z + 1; }
    }
    if (prec > 0 || alt) {
        ob_put(out, &n, cap, '.');
        int emitted = 0;
        /* Leading zeros for a value smaller than 0.1. */
        int lead = (int_have < 0) ? -int_have : 0;
        while (emitted < lead && emitted < prec) { ob_put(out, &n, cap, '0'); emitted = emitted + 1; }
        int i = (int_have > 0) ? int_have : 0;
        while (i < ndig && emitted < prec) {
            ob_put(out, &n, cap, digits[i]); i = i + 1; emitted = emitted + 1;
        }
        while (emitted < prec) { ob_put(out, &n, cap, '0'); emitted = emitted + 1; }
    }
    return n;
}

/* Format `a` (non-negative, finite) as %e with `prec` digits after the point. */
static int fmt_sci(char *out, long double a, int prec, int upper, int alt) {
    char digits[40];
    int ndig;
    int e10;
    if (prec > 64) prec = 64;
    if (prec < 0) prec = 0;
    if (a == 0.0L) { digits[0] = '0'; ndig = 1; e10 = 0; }
    else {
        ndig = decimal_digits(a, digits, &e10);
        int keep = prec + 1;
        if (ndig > keep) {
            int before = ndig;
            ndig = round_digits(digits, ndig, &e10, ndig - keep, e10 + (before - keep));
        }
    }
    int exp = (a == 0.0L) ? 0 : (e10 + ndig - 1);
    int n = 0;
    out[n] = digits[0]; n = n + 1;
    if (prec > 0 || alt) {
        out[n] = '.'; n = n + 1;
        int i = 1;
        int emitted = 0;
        while (i < ndig && emitted < prec) { out[n] = digits[i]; n = n + 1; i = i + 1; emitted = emitted + 1; }
        while (emitted < prec) { out[n] = '0'; n = n + 1; emitted = emitted + 1; }
    }
    out[n] = upper ? 'E' : 'e'; n = n + 1;
    int ex = exp;
    if (ex < 0) { out[n] = '-'; n = n + 1; ex = -ex; }
    else { out[n] = '+'; n = n + 1; }
    if (ex >= 100) {
        out[n] = (char)('0' + ex / 100); n = n + 1;
        out[n] = (char)('0' + (ex / 10) % 10); n = n + 1;
        out[n] = (char)('0' + ex % 10); n = n + 1;
    } else {
        out[n] = (char)('0' + ex / 10); n = n + 1;
        out[n] = (char)('0' + ex % 10); n = n + 1;
    }
    return n;
}

/* Format `a` as %g: %e when the exponent is far from zero, %f otherwise, with
 * trailing zeros removed (C99 7.19.6.1).  `#` keeps trailing zeros and
 * always prints a decimal point. */
static int fmt_gen(char *out, long double a, int prec, int upper, int alt) {
    if (prec > 64) prec = 64;
    if (prec == 0) prec = 1;
    int exp;
    if (a == 0.0L) exp = 0;
    else {
        char digits[40];
        int e10;
        int ndig = decimal_digits(a, digits, &e10);
        int keep = prec;
        if (ndig > keep) {
            int before = ndig;
            ndig = round_digits(digits, ndig, &e10, ndig - keep, e10 + (before - keep));
        }
        exp = e10 + ndig - 1;
    }
    int n;
    if (exp < -4 || exp >= prec) n = fmt_sci(out, a, prec - 1, upper, alt);
    else n = fmt_fixed(out, a, prec - 1 - exp, alt);
    if (alt) return n;
    /* Strip trailing zeros in the fraction (and a bare trailing point). */
    int dot = -1;
    int i = 0;
    while (i < n) { if (out[i] == '.') { dot = i; break; } i = i + 1; }
    if (dot < 0) return n;
    int end = n;
    int estart = n;
    i = dot;
    while (i < n) { if (out[i] == 'e' || out[i] == 'E') { estart = i; break; } i = i + 1; }
    end = estart;
    while (end > dot + 1 && out[end - 1] == '0') end = end - 1;
    if (end == dot + 1) end = dot;
    if (estart < n) {
        int j = estart;
        while (j < n) { out[end] = out[j]; end = end + 1; j = j + 1; }
    }
    return end;
}

static int hex_digit_ch(int d, int upper) {
    if (d < 10) return '0' + d;
    return (upper ? 'A' : 'a') + (d - 10);
}

/* 0xL[.frac]p±exp.  `frac_bits` is the payload after the leading hex digit,
 * packed in the high bits of `frac` (MSB first).
 * Finite precision rounds to nearest-even at the first dropped nibble
 * (glibc: `%.0a` of 1.5 is `0x2p+0`, not `0x1p+0`). */
static int fmt_hex_payload(char *out, int lead, unsigned long long frac,
                           int frac_bits, int pexp, int prec, int upper, int alt) {
    int n = 0;
    int ndig = (frac_bits + 3) / 4;
    int digits[24];
    int i = 0;
    int hlen;
    while (i < ndig && i < 24) {
        digits[i] = (int)((frac >> 60) & 15);
        frac = frac << 4;
        i = i + 1;
    }
    if (prec < 0) {
        hlen = ndig;
        while (hlen > 0 && digits[hlen - 1] == 0) hlen = hlen - 1;
    } else {
        if (prec < ndig) {
            int guard = digits[prec];
            int sticky = 0;
            int k = prec + 1;
            int last;
            int round_up = 0;
            while (k < ndig) {
                if (digits[k] != 0) sticky = 1;
                k = k + 1;
            }
            last = (prec == 0) ? lead : digits[prec - 1];
            if (guard > 8) round_up = 1;
            else if (guard == 8 && (sticky || (last & 1))) round_up = 1;
            if (round_up) {
                int p = prec - 1;
                while (p >= 0 && digits[p] == 15) {
                    digits[p] = 0;
                    p = p - 1;
                }
                if (p >= 0) {
                    digits[p] = digits[p] + 1;
                } else {
                    lead = lead + 1;
                    if (lead >= 16) {
                        lead = 1;
                        pexp = pexp + 4;
                    }
                }
            }
            hlen = prec;
        } else {
            hlen = ndig;
            while (hlen < prec && hlen < 20) {
                digits[hlen] = 0;
                hlen = hlen + 1;
            }
        }
    }
    out[n] = '0'; n = n + 1;
    out[n] = upper ? 'X' : 'x'; n = n + 1;
    out[n] = (char)hex_digit_ch(lead, upper); n = n + 1;
    if (hlen > 0 || alt) {
        out[n] = '.'; n = n + 1;
        i = 0;
        while (i < hlen) { out[n] = (char)hex_digit_ch(digits[i], upper); n = n + 1; i = i + 1; }
    }
    out[n] = upper ? 'P' : 'p'; n = n + 1;
    if (pexp < 0) { out[n] = '-'; n = n + 1; pexp = -pexp; }
    else { out[n] = '+'; n = n + 1; }
    {
        char eb[16];
        int el = uint_to_buf(eb, (unsigned long long)pexp, 10, 0);
        i = 0;
        while (i < el) { out[n] = eb[i]; n = n + 1; i = i + 1; }
    }
    return n;
}

static int fmt_a_double(char *out, unsigned long long bits, int prec, int upper, int alt) {
    int exp = (int)((bits >> 52) & 0x7ff);
    unsigned long long frac = bits & 0xfffffffffffffULL;
    if (exp == 0 && frac == 0)
        return fmt_hex_payload(out, 0, 0, 0, 0, prec, upper, alt);
    if (exp == 0) {
        /* subnormal: 0x0.frac p-1022 */
        return fmt_hex_payload(out, 0, frac << 12, 52, -1022, prec, upper, alt);
    }
    /* normal: 0x1.frac p+(exp-1023); 52 frac bits left-aligned in u64. */
    return fmt_hex_payload(out, 1, frac << 12, 52, exp - 1023, prec, upper, alt);
}

static int fmt_a_ld80(char *out, unsigned char *lb, int prec, int upper, int alt) {
    unsigned long long mant = 0;
    memcpy((void *)&mant, (void *)lb, 8);
    int exp = (int)(lb[8] | ((lb[9] & 0x7f) << 8));
    if (exp == 0 && mant == 0)
        return fmt_hex_payload(out, 0, 0, 0, 0, prec, upper, alt);
    /* glibc %La: leading hex nibble of the 64-bit significand, binary
     * point after that nibble, exponent unbiased-3. */
    int lead = (int)((mant >> 60) & 15);
    unsigned long long rest = mant << 4;
    int pexp = (exp == 0 ? -16382 : exp - 16383) - 3;
    return fmt_hex_payload(out, lead, rest, 60, pexp, prec, upper, alt);
}

static int pad(char **bufp, size_t *left, int *count, FILE *f, int n, char ch) {
    while (n > 0) {
        if (emit_ch(bufp, left, count, f, ch) < 0) return -1;
        n = n - 1;
    }
    return 0;
}

int vsnprintf(char *buf, size_t n, const char *fmt, va_list ap) {
    ensure_stdio();
    char *bp = buf;
    size_t left = n;
    int count = 0;
    int i = 0;
    while (fmt[i]) {
        if (fmt[i] != '%') {
            if (emit_ch(&bp, &left, &count, 0, fmt[i]) < 0) return -1;
            i = i + 1;
            continue;
        }
        i = i + 1;
        if (fmt[i] == '%') {
            if (emit_ch(&bp, &left, &count, 0, '%') < 0) return -1;
            i = i + 1;
            continue;
        }
        int width = 0;
        int precision = -1;
        int long_count = 0;
        int short_count = 0;
        int f_minus = 0, f_zero = 0, f_plus = 0, f_space = 0, f_alt = 0;
        int flagging = 1;
        while (flagging) {
            if (fmt[i] == '-') f_minus = 1;
            else if (fmt[i] == '0') f_zero = 1;
            else if (fmt[i] == '+') f_plus = 1;
            else if (fmt[i] == ' ') f_space = 1;
            else if (fmt[i] == '#') f_alt = 1;
            else flagging = 0;
            if (flagging) i = i + 1;
        }
        if (fmt[i] == '*') {
            width = va_arg(ap, int);
            if (width < 0) { f_minus = 1; width = -width; }
            i = i + 1;
        } else {
            while (fmt[i] >= '0' && fmt[i] <= '9') {
                width = width * 10 + (fmt[i] - '0');
                i = i + 1;
            }
        }
        if (fmt[i] == '.') {
            i = i + 1;
            precision = 0;
            if (fmt[i] == '*') {
                precision = va_arg(ap, int);
                i = i + 1;
            } else {
                while (fmt[i] >= '0' && fmt[i] <= '9') {
                    precision = precision * 10 + (fmt[i] - '0');
                    i = i + 1;
                }
            }
        }
        /* Length modifiers. */
        int size_mod = 0;   /* z/j/t → 64-bit */
        int long_dbl = 0;
        int lenning = 1;
        while (lenning) {
            if (fmt[i] == 'l') { long_count = long_count + 1; i = i + 1; }
            else if (fmt[i] == 'h') { short_count = short_count + 1; i = i + 1; }
            else if (fmt[i] == 'z' || fmt[i] == 'j' || fmt[i] == 't') {
                size_mod = 1; i = i + 1;
            } else if (fmt[i] == 'L') { long_dbl = 1; i = i + 1; }
            else lenning = 0;
        }
        char spec = fmt[i];
        if (spec == 0) break;
        i = i + 1;

        /* Every conversion builds its text in body[] plus an optional prefix
         * (sign, or 0x), then goes through one padding path so the flags,
         * width and precision behave the same everywhere. */
        char body[512];
        char prefix[4];
        int blen = 0;
        int plen = 0;
        int zero_ok = 0;    /* '0' flag applies (numeric, no explicit precision) */
        const char *sbody = 0;   /* %s prints from the argument, not body[] */

        if (spec == 's') {
            if (long_count >= 1) {
                const int *ws = va_arg(ap, const int *);
                if (ws == 0) {
                    sbody = "(null)";
                    blen = 6;
                } else {
                    blen = conv_ls(body, ws, precision);
                    sbody = body;
                }
            } else {
                sbody = va_arg(ap, char *);
                if (sbody == 0) sbody = "(null)";
                if (precision >= 0) {
                    blen = 0;
                    while (blen < precision && sbody[blen]) blen = blen + 1;
                } else {
                    blen = (int)strlen(sbody);
                }
            }
        } else if (spec == 'c') {
            if (long_count >= 1) {
                blen = conv_lc(body, (unsigned int)va_arg(ap, int));
            } else {
                body[0] = (char)va_arg(ap, int);
                blen = 1;
            }
        } else if (spec == 'd' || spec == 'i') {
            long long v;
            if (long_count >= 2 || size_mod) v = va_arg(ap, long long);
            else if (long_count == 1) v = (long long)va_arg(ap, long);
            else {
                int iv = va_arg(ap, int);
                if (short_count >= 2) v = (long long)(signed char)iv;
                else if (short_count == 1) v = (long long)(short)iv;
                else v = (long long)iv;
            }
            unsigned long long u;
            if (v < 0) { prefix[0] = '-'; plen = 1; u = 0ULL - (unsigned long long)v; }
            else {
                u = (unsigned long long)v;
                if (f_plus) { prefix[0] = '+'; plen = 1; }
                else if (f_space) { prefix[0] = ' '; plen = 1; }
            }
            blen = uint_to_buf(body, u, 10, 0);
            zero_ok = (precision < 0);
            if (precision == 0 && u == 0) blen = 0;
        } else if (spec == 'u' || spec == 'x' || spec == 'X' || spec == 'o'
                   || spec == 'p') {
            unsigned long long v;
            int base = 10;
            int upper = 0;
            if (spec == 'x') base = 16;
            else if (spec == 'X') { base = 16; upper = 1; }
            else if (spec == 'o') base = 8;
            if (spec == 'p') {
                void *ptr = va_arg(ap, void *);
                if (!ptr) {
                    /* glibc: `%p` of NULL is `(nil)` with no 0x prefix. */
                    body[0] = '('; body[1] = 'n'; body[2] = 'i';
                    body[3] = 'l'; body[4] = ')';
                    blen = 5;
                    plen = 0;
                    zero_ok = 1;
                    goto emit_conv;
                }
                base = 16;
                prefix[0] = '0'; prefix[1] = 'x'; plen = 2;
                v = (unsigned long long)(unsigned long)ptr;
            } else if (long_count >= 2 || size_mod) v = va_arg(ap, unsigned long long);
            else if (long_count == 1) v = (unsigned long long)va_arg(ap, unsigned long);
            else {
                unsigned int uv = va_arg(ap, unsigned int);
                if (short_count >= 2) v = (unsigned long long)(unsigned char)uv;
                else if (short_count == 1) v = (unsigned long long)(unsigned short)uv;
                else v = (unsigned long long)uv;
            }
            if (f_alt && v != 0 && (spec == 'x' || spec == 'X')) {
                prefix[0] = '0'; prefix[1] = spec; plen = 2;
            } else if (f_alt && spec == 'o' && v != 0) {
                prefix[0] = '0'; plen = 1;
            }
            blen = uint_to_buf(body, v, base, upper);
            zero_ok = (precision < 0);
            /* `%#.0o` of 0 is `0` (C: `#` forces a leading zero). */
            if (precision == 0 && v == 0 && spec != 'p'
                && !(f_alt && spec == 'o'))
                blen = 0;
        } else if (spec == 'n') {
            /* Characters written so far; consume the pointer so later
             * conversions stay aligned. */
            if (long_count >= 2 || size_mod) {
                long long *p = va_arg(ap, long long *);
                if (p) *p = (long long)count;
            } else if (long_count == 1) {
                long *p = va_arg(ap, long *);
                if (p) *p = (long)count;
            } else if (short_count >= 2) {
                signed char *p = va_arg(ap, signed char *);
                if (p) *p = (signed char)count;
            } else if (short_count == 1) {
                short *p = va_arg(ap, short *);
                if (p) *p = (short)count;
            } else {
                int *p = va_arg(ap, int *);
                if (p) *p = count;
            }
            continue;
        } else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E'
                   || spec == 'g' || spec == 'G' || spec == 'a' || spec == 'A') {
            long double a;
            int neg = 0;
            int is_nan = 0;
            int is_inf = 0;
            unsigned long long dbits = 0;
            unsigned char lb[16];
            int have_ld = 0;
            if (long_dbl && (int)sizeof(long double) >= 10) {
                /* x86-64: 80 bits in a 16-byte slot. */
                a = va_arg(ap, long double);
                memcpy((void *)lb, (void *)&a, 16);
                have_ld = 1;
                neg = (lb[9] >> 7) != 0;
                /* x87: exp=0x7fff is inf/nan; mantissa bit 62 distinguishes */
                int exp = (int)(lb[8] | ((lb[9] & 0x7f) << 8));
                if (exp == 0x7fff) {
                    is_nan = (lb[7] & 0x40) != 0 || (lb[6] | lb[5] | lb[4] | lb[3] | lb[2] | lb[1] | lb[0]) != 0;
                    is_inf = !is_nan;
                }
                if (neg) a = -a;
            } else if (long_dbl) {
                /* arm64: long double is a double, so the argument and the
                 * bits are the same as in the non-L case.  Reading it as the
                 * x87 layout would decode the 8 bytes past it. */
                double dv = va_arg(ap, long double);
                memcpy((void *)&dbits, (void *)&dv, 8);
                neg = (dbits >> 63) != 0;
                a = (long double)dv;
                if (neg) a = -a;
                if (dv != dv) is_nan = 1;
                else if (dv - dv != 0.0) is_inf = 1;
            } else {
                double dv = va_arg(ap, double);
                memcpy((void *)&dbits, (void *)&dv, 8);
                neg = (dbits >> 63) != 0;
                a = (long double)dv;
                if (neg) a = -a;
                if (dv != dv) is_nan = 1;
                else if (dv - dv != 0.0) is_inf = 1;
            }
            int up = (spec == 'F' || spec == 'E' || spec == 'G' || spec == 'A');
            if (is_nan) {
                body[0] = up ? 'N' : 'n';
                body[1] = up ? 'A' : 'a';
                body[2] = up ? 'N' : 'n';
                blen = 3;
            } else if (is_inf) {
                body[0] = up ? 'I' : 'i';
                body[1] = up ? 'N' : 'n';
                body[2] = up ? 'F' : 'f';
                blen = 3;
            } else if (spec == 'a' || spec == 'A') {
                /* The L modifier picks the *argument's* type, which is long
                 * double -- 80 bits on x86-64 but the same 64 as double on
                 * arm64.  Reading an arm64 long double as the x87 layout
                 * decodes whatever the value happens to look like. */
                if (have_ld && (int)sizeof(long double) >= 10)
                    blen = fmt_a_ld80(body, lb, precision, up, f_alt);
                else
                    blen = fmt_a_double(body, dbits, precision, up, f_alt);
                zero_ok = 1;
            } else {
                if (spec == 'f' || spec == 'F')
                    blen = fmt_fixed(body, a, precision < 0 ? 6 : precision, f_alt);
                else if (spec == 'e' || spec == 'E')
                    blen = fmt_sci(body, a, precision < 0 ? 6 : precision,
                                   spec == 'E', f_alt);
                else
                    blen = fmt_gen(body, a, precision < 0 ? 6 : precision,
                                   spec == 'G', f_alt);
                zero_ok = 1;
            }
            if (neg) { prefix[0] = '-'; plen = 1; }
            else if (f_plus) { prefix[0] = '+'; plen = 1; }
            else if (f_space) { prefix[0] = ' '; plen = 1; }
        } else {
            body[0] = '%';
            body[1] = spec;
            blen = 2;
        }

        emit_conv:
        /* Integer conversions zero-extend the digits to the precision. */
        int lead_zeros = 0;
        if (precision >= 0 && (spec == 'd' || spec == 'i' || spec == 'u'
                               || spec == 'x' || spec == 'X' || spec == 'o')
            && blen < precision)
            lead_zeros = precision - blen;

        int total = plen + lead_zeros + blen;
        int padding = width > total ? width - total : 0;
        if (!f_minus && padding > 0 && f_zero && zero_ok) {
            lead_zeros = lead_zeros + padding;
            padding = 0;
        }
        if (!f_minus && padding > 0) {
            if (pad(&bp, &left, &count, 0, padding, ' ') < 0) return -1;
        }
        int k = 0;
        while (k < plen) {
            if (emit_ch(&bp, &left, &count, 0, prefix[k]) < 0) return -1;
            k = k + 1;
        }
        if (pad(&bp, &left, &count, 0, lead_zeros, '0') < 0) return -1;
        k = 0;
        while (k < blen) {
            char ch = sbody ? sbody[k] : body[k];
            if (emit_ch(&bp, &left, &count, 0, ch) < 0) return -1;
            k = k + 1;
        }
        if (f_minus && padding > 0) {
            if (pad(&bp, &left, &count, 0, padding, ' ') < 0) return -1;
        }
    }
    if (buf && n > 0) {
        size_t used = (size_t)(bp - buf);
        if (used >= n) used = n - 1;
        buf[used] = 0;
    }
    return count;
}

int vfprintf(FILE *f, const char *fmt, va_list ap) {
    ensure_stdio();
    /* Size then emit — simple two-pass using a stack buffer for small, heap for large. */
    va_list ap2;
    __fakecc_va_copy((void *)&ap2, (void *)&ap);
    int need = vsnprintf(0, 0, fmt, ap2);
    va_end(ap2);
    if (need < 0) return -1;
    char stack[512];
    char *outbuf = stack;
    int heap = 0;
    if (need + 1 > 512) {
        outbuf = (char *)malloc((size_t)need + 1);
        if (outbuf == 0) return -1;
        heap = 1;
    }
    vsnprintf(outbuf, (size_t)need + 1, fmt, ap);
    int i = 0;
    while (i < need) {
        if (fputc((unsigned char)outbuf[i], f) < 0) {
            if (heap) free(outbuf);
            return -1;
        }
        i = i + 1;
    }
    if (heap) free(outbuf);
    return need;
}

int vsprintf(char *buf, const char *fmt, va_list ap) {
    return vsnprintf(buf, (size_t)-1 / 2, fmt, ap);
}

int snprintf(char *buf, size_t n, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}

int sprintf(char *buf, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, (size_t)-1 / 2, fmt, ap);
    va_end(ap);
    return r;
}

int fprintf(FILE *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}

int vprintf(const char *fmt, va_list ap) {
    ensure_stdio();
    return vfprintf(stdout, fmt, ap);
}

int printf(const char *fmt, ...) {
    ensure_stdio();
    va_list ap;
    va_start(ap, fmt);
    int r = vfprintf(stdout, fmt, ap);
    va_end(ap);
    return r;
}
