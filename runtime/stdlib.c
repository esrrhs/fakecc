/* exit, abort, atoi, strto*, qsort, chmod — FakeCC dialect. */
package runtime;

void exit(int code) {
    __rt_stdio_init();
    fflush(0);
    __syscall(231, (long)code);
}

void abort(void) {
    __syscall(231, 127);
}

int abs(int x) { return x < 0 ? -x : x; }
long labs(long x) { return x < 0 ? -x : x; }
long long llabs(long long x) { return x < 0 ? -x : x; }

double fabs(double x) {
    union { double d; unsigned long long u; } ux;
    ux.d = x;
    ux.u = ux.u & 0x7fffffffffffffffULL;
    return ux.d;
}
float fabsf(float x) {
    union { float f; unsigned int u; } ux;
    ux.f = x;
    ux.u = ux.u & 0x7fffffffU;
    return ux.f;
}
/* The sign bit is the top bit of the last byte the target uses to hold the
 * value: byte 9 of x86's 80-bit extended (inside a 16-byte object), byte 7
 * of the 8-byte double arm64 gives long double.  Naming a bit position in a
 * union instead means naming x86's layout, which arm64 does not share. */
static int rt_ld_sign_byte(void) {
    return (int)sizeof(long double) >= 10 ? 9 : (int)sizeof(long double) - 1;
}

long double fabsl(long double x) {
    int sb = rt_ld_sign_byte();
    unsigned char *bx = (unsigned char *)&x;
    bx[sb] = (unsigned char)(bx[sb] & 0x7f);
    return x;
}

double copysign(double x, double y) {
    union { double d; unsigned long long u; } ux, uy;
    ux.d = x;
    uy.d = y;
    ux.u = (ux.u & 0x7fffffffffffffffULL) | (uy.u & 0x8000000000000000ULL);
    return ux.d;
}

float copysignf(float x, float y) {
    union { float f; unsigned int u; } ux, uy;
    ux.f = x;
    uy.f = y;
    ux.u = (ux.u & 0x7fffffffU) | (uy.u & 0x80000000U);
    return ux.f;
}

long double copysignl(long double x, long double y) {
    /* Comparing against zero cannot see the sign of a NaN or of -0.0, and
     * copysign copies both, so move the bit itself (see rt_ld_sign_byte). */
    int sb = rt_ld_sign_byte();
    unsigned char *bx = (unsigned char *)&x;
    unsigned char *by = (unsigned char *)&y;
    bx[sb] = (unsigned char)((bx[sb] & 0x7f) | (by[sb] & 0x80));
    return x;
}

double floor(double x) {
    if (x != x) return x;
    if (x == 0.0) return x; /* preserve ±0 */
    if (x >= 9223372036854775807.0 || x <= -9223372036854775807.0) return x;
    if (x > 0.0) return (double)(long long)x;
    long long i = (long long)x;
    if ((double)i == x) return (double)i;
    return (double)(i - 1);
}
float floorf(float x) { return (float)floor((double)x); }

double ceil(double x) {
    if (x != x) return x;
    if (x == 0.0) return x; /* preserve ±0 */
    double f = floor(x);
    if (f == x) return f;
    double r = f + 1.0;
    /* Annex F: ceil of a value in (−1, 0) is −0, not +0 from (−1)+1. */
    if (x < 0.0 && r == 0.0) {
        union { double d; unsigned long long u; } nz;
        nz.u = 0x8000000000000000ULL;
        return nz.d;
    }
    return r;
}

double sqrt(double x) {
    return __builtin_sqrt(x);
}

/* π and its multiples are spelled in hex rather than as the familiar
 * 20-digit decimals.  Each carries the significand the decimal used to name
 * -- 0x1.921fb54442d18 is the double nearest π -- but a decimal has to be
 * folded digit by digit and then scaled by a power of ten, which lands one
 * ULP off here.  Trig range reduction is sensitive to that last bit, and a
 * selfhosted fakecc re-parses these very literals when it compiles itself,
 * so the bootstrap diverges unless the value is assembled bit-exactly. */
static double rt_sin_poly(double r) {
    double r2 = r * r;
    double r4 = r2 * r2;
    double s01 = 0x1.5555555555555p-3 - 0x1.1111111111111p-7 * r2;
    double s23 = 0x1.a01a01a01a01ap-13 - 0x1.71de3a556c734p-19 * r2;
    double s45 = 0x1.ae64567f544e4p-26 - 0x1.6124613a86d09p-33 * r2;
    double p = s01 + r4 * (s23 + r4 * s45);
    return r - (r * r2) * p;
}

static double rt_cos_poly(double r) {
    double r2 = r * r;
    double r4 = r2 * r2;
    double c01 = -0x1.0000000000000p-1 + 0x1.5555555555555p-5 * r2;
    double c23 = -0x1.6c16c16c16c17p-10 + 0x1.a01a01a01a01ap-16 * r2;
    double c45 = -0x1.27e4fb7789f5cp-22 + 0x1.1eed8eff8d898p-29 * r2;
    double p = c01 + r4 * (c23 + r4 * c45);
    return 1.0 + r2 * p;
}

static double rt_trig_reduce(double x, int *quad_out) {
    double inv_pih = 0x1.45f306dc9c883p-1;  /* 2/pi */
    double pih_hi  = 0x1.921fb54400000p+0;  /* pi/2 high 33 bits */
    double pih_lo  = 0x1.0b4611a626331p-34; /* pi/2 low */
    double kf;
    long long k;
    if (x > -0x1.0p+28 && x < 0x1.0p+28) {
        double scaled = x * inv_pih;
        k = (long long)(scaled + (scaled >= 0.0 ? 0.5 : -0.5));
        kf = (double)k;
    } else {
        kf = floor(x * inv_pih + 0.5);
        k = (long long)(kf - 4.0 * floor(kf * 0.25));
    }
    *quad_out = (int)(k & 3);
    return (x - kf * pih_hi) - kf * pih_lo;
}

double sin(double x) {
    if (x == 0.0 || x != x) return x;
    if (x > 0x1.fffffffffffffp+1023 || x < -0x1.fffffffffffffp+1023) {
        union { double d; unsigned long long u; } nanv;
        nanv.u = 0x7ff8000000000000ULL;
        return nanv.d;
    }
    int q = 0;
    double r = rt_trig_reduce(x, &q);
    if (q == 0) return rt_sin_poly(r);
    if (q == 1) return rt_cos_poly(r);
    if (q == 2) return -rt_sin_poly(r);
    return -rt_cos_poly(r);
}
float sinf(float x) {
    if (x == 0.0f || x != x) return x;
    return (float)sin((double)x);
}

double cos(double x) {
    if (x != x) return x;
    if (x > 0x1.fffffffffffffp+1023 || x < -0x1.fffffffffffffp+1023) {
        union { double d; unsigned long long u; } nanv;
        nanv.u = 0x7ff8000000000000ULL;
        return nanv.d;
    }
    int q = 0;
    double r = rt_trig_reduce(x, &q);
    if (q == 0) return rt_cos_poly(r);
    if (q == 1) return -rt_sin_poly(r);
    if (q == 2) return -rt_cos_poly(r);
    return rt_sin_poly(r);
}
float cosf(float x) { return (float)cos((double)x); }

double tan(double x) {
    if (x == 0.0 || x != x) return x;
    return sin(x) / cos(x);
}
float tanf(float x) {
    if (x == 0.0f || x != x) return x;
    return (float)tan((double)x);
}

double atan(double x) {
    if (x == 0.0 || x != x) return x;
    int neg = 0;
    if (x < 0.0) { neg = 1; x = -x; }
    int inv = 0;
    if (x > 1.0) { inv = 1; x = 1.0 / x; }
    double res = 0.0;
    if (x > 0.4142135623730950) {
        double y = (x - 1.0) / (1.0 + x);
        double term = y;
        double y2 = y * y;
        double s = y;
        for (int i = 1; i <= 15; i++) {
            term = -term * y2;
            s = s + term / (double)(2 * i + 1);
        }
        res = 0x1.921fb54442d18p-1 + s;
    } else {
        double term = x;
        double x2 = x * x;
        double s = x;
        for (int i = 1; i <= 15; i++) {
            term = -term * x2;
            s = s + term / (double)(2 * i + 1);
        }
        res = s;
    }
    if (inv) res = 0x1.921fb54442d18p+0 - res;
    if (neg) res = -res;
    return res;
}
float atanf(float x) {
    if (x == 0.0f || x != x) return x;
    return (float)atan((double)x);
}

/* exp / log / pow / atan2 / asin / acos.
 *
 * pow is what the x86 build got from the host libm and a freestanding arm64
 * image has to carry itself: gcc_torture declares it extern and really calls
 * it, and the Mach-O linker turns an unresolved symbol into a hard error
 * instead of deferring to dyld.  exp and log are the pair it is built from.
 *
 * Both need range reduction.  A Taylor series for e^x only converges near
 * the origin, so the exponent is split off and re-applied as an exact power
 * of two; log reduces its argument to [1,2) before using the atanh series,
 * whose argument then stays below 1/3. */

/* 2^k, exact.  Scaling by repeated multiplication would overflow for the k a
 * large argument produces, so write the biased exponent directly; a k below
 * the normal range is built from the smallest normal times the remainder. */
static double rt_pow2(int k) {
    union { double d; unsigned long long u; } v;
    if (k > 1023) {
        v.u = 0x7ff0000000000000ULL;
        return v.d;
    }
    if (k < -1074) return 0.0;
    if (k < -1022) {
        v.u = 0x0010000000000000ULL;          /* 2^-1022 */
        return v.d * rt_pow2(k + 1022);
    }
    v.u = (unsigned long long)(k + 1023) << 52;
    return v.d;
}

static const double rt_exp2_tab[32] = {
    0x1.0000000000000p+0, 0x1.059b0d3158574p+0, 0x1.0b5586cf9890fp+0, 0x1.11301d0125b51p+0,
    0x1.172b83c7d517bp+0, 0x1.1d4873168b9aap+0, 0x1.2387a6e756238p+0, 0x1.29e9df51fdee1p+0,
    0x1.306fe0a31b715p+0, 0x1.371a7373aa9cbp+0, 0x1.3dea64c123422p+0, 0x1.44e086061892dp+0,
    0x1.4bfdad5362a27p+0, 0x1.5342b569d4f82p+0, 0x1.5ab07dd485429p+0, 0x1.6247eb03a5585p+0,
    0x1.6a09e667f3bcdp+0, 0x1.71f75e8ec5f74p+0, 0x1.7a11473eb0187p+0, 0x1.82589994cce13p+0,
    0x1.8ace5422aa0dbp+0, 0x1.93737b0cdc5e5p+0, 0x1.9c49182a3f090p+0, 0x1.a5503b23e255dp+0,
    0x1.ae89f995ad3adp+0, 0x1.b7f76f2fb5e47p+0, 0x1.c199bdd85529cp+0, 0x1.cb720dcef9069p+0,
    0x1.d5818dcfba487p+0, 0x1.dfc97337b9b5fp+0, 0x1.ea4afa2a490dap+0, 0x1.f50765b6e4540p+0,
};

static const double rt_log_inv_tab[64] = {
    0x1.fc07f01fc07f0p-1, 0x1.f44659e4a4271p-1, 0x1.ecc07b301ecc0p-1, 0x1.e573ac901e574p-1,
    0x1.de5d6e3f8868ap-1, 0x1.d77b654b82c34p-1, 0x1.d0cb58f6ec074p-1, 0x1.ca4b3055ee191p-1,
    0x1.c3f8f01c3f8f0p-1, 0x1.bdd2b899406f7p-1, 0x1.b7d6c3dda338bp-1, 0x1.b2036406c80d9p-1,
    0x1.ac5701ac5701bp-1, 0x1.a6d01a6d01a6dp-1, 0x1.a16d3f97a4b02p-1, 0x1.9c2d14ee4a102p-1,
    0x1.970e4f80cb872p-1, 0x1.920fb49d0e229p-1, 0x1.8d3018d3018d3p-1, 0x1.886e5f0abb04ap-1,
    0x1.83c977ab2beddp-1, 0x1.7f405fd017f40p-1, 0x1.7ad2208e0ecc3p-1, 0x1.767dce434a9b1p-1,
    0x1.724287f46debcp-1, 0x1.6e1f76b4337c7p-1, 0x1.6a13cd1537290p-1, 0x1.661ec6a5122f9p-1,
    0x1.623fa77016240p-1, 0x1.5e75bb8d015e7p-1, 0x1.5ac056b015ac0p-1, 0x1.571ed3c506b3ap-1,
    0x1.5390948f40febp-1, 0x1.5015015015015p-1, 0x1.4cab88725af6ep-1, 0x1.49539e3b2d067p-1,
    0x1.460cbc7f5cf9ap-1, 0x1.42d6625d51f87p-1, 0x1.3fb013fb013fbp-1, 0x1.3c995a47babe7p-1,
    0x1.3991c2c187f63p-1, 0x1.3698df3de0748p-1, 0x1.33ae45b57bcb2p-1, 0x1.30d190130d190p-1,
    0x1.2e025c04b8097p-1, 0x1.2b404ad012b40p-1, 0x1.288b01288b013p-1, 0x1.25e22708092f1p-1,
    0x1.23456789abcdfp-1, 0x1.20b470c67c0d9p-1, 0x1.1e2ef3b3fb874p-1, 0x1.1bb4a4046ed29p-1,
    0x1.19453808ca29cp-1, 0x1.16e0689427379p-1, 0x1.1485f0e0acd3bp-1, 0x1.12358e75d3033p-1,
    0x1.0fef010fef011p-1, 0x1.0db20a88f4696p-1, 0x1.0b7e6ec259dc8p-1, 0x1.0953f39010954p-1,
    0x1.073260a47f7c6p-1, 0x1.05197f7d73404p-1, 0x1.03091b51f5e1ap-1, 0x1.0101010101010p-1,
};

static const double rt_log_c_tab[64] = {
    0x1.fe02a6b106789p-8, 0x1.7b91b07d5b11bp-6, 0x1.39e87b9febd60p-5, 0x1.b42dd711971bfp-5,
    0x1.16536eea37ae1p-4, 0x1.51b073f06183fp-4, 0x1.8c345d6319b21p-4, 0x1.c5e548f5bc743p-4,
    0x1.fec9131dbeabbp-4, 0x1.1b72ad52f67a0p-3, 0x1.371fc201e8f74p-3, 0x1.526e5e3a1b438p-3,
    0x1.6d60fe719d21dp-3, 0x1.87fa06520c911p-3, 0x1.a23bc1fe2b563p-3, 0x1.bc286742d8cd6p-3,
    0x1.d5c216b4fbb91p-3, 0x1.ef0adcbdc5936p-3, 0x1.0402594b4d041p-2, 0x1.1058bf9ae4ad5p-2,
    0x1.1c898c16999fbp-2, 0x1.2895a13de86a3p-2, 0x1.347dd9a987d55p-2, 0x1.404308686a7e4p-2,
    0x1.4be5f957778a1p-2, 0x1.5767717455a6cp-2, 0x1.62c82f2b9c795p-2, 0x1.6e08eaa2ba1e4p-2,
    0x1.792a55fdd47a2p-2, 0x1.842d1da1e8b17p-2, 0x1.8f11e873662c7p-2, 0x1.99d958117e08bp-2,
    0x1.a484090e5bb0ap-2, 0x1.af1293247786bp-2, 0x1.b9858969310fbp-2, 0x1.c3dd7a7cdad4dp-2,
    0x1.ce1af0b85f3ebp-2, 0x1.d83e7258a2f3ep-2, 0x1.e24881a7c6c26p-2, 0x1.ec399d2468cc0p-2,
    0x1.f6123fa7028acp-2, 0x1.ffd2e0857f498p-2, 0x1.04bdf9da926d2p-1, 0x1.0986f4f573521p-1,
    0x1.0e44985d1cc8cp-1, 0x1.12f719593efbcp-1, 0x1.179eabbd899a1p-1, 0x1.1c3b81f713c25p-1,
    0x1.20cdcd192ab6ep-1, 0x1.2555bce98f7cbp-1, 0x1.29d37fec2b08bp-1, 0x1.2e47436e40268p-1,
    0x1.32b1339121d71p-1, 0x1.37117b54747b6p-1, 0x1.3b68449fffc23p-1, 0x1.3fb5b84d16f42p-1,
    0x1.43f9fe2f9ce67p-1, 0x1.48353d1ea88dfp-1, 0x1.4c679afccee3ap-1, 0x1.50913cc01686bp-1,
    0x1.54b2467999498p-1, 0x1.58cadb5cd7989p-1, 0x1.5cdb1dc6c1765p-1, 0x1.60e32f44788d9p-1,
};

double exp(double x) {
    if (x != x) return x;
    if (x > 709.7827128933840) {
        union { double d; unsigned long long u; } inf;
        inf.u = 0x7ff0000000000000ULL;
        return inf.d;
    }
    if (x < -745.1332191019411) return 0.0;
    /* Tang 32-entry table: x = (n/32)*ln(2) + r, |r| <= ln(2)/64 < 0.01083. */
    double inv_ln2_32 = 0x1.71547652b82fep+5;  /* 32 / ln(2) */
    double ln2_32_hi  = 0x1.62e42fefa0000p-6;  /* ln(2)/32 high */
    double ln2_32_lo  = 0x1.cf79abc9e3b3ap-45; /* ln(2)/32 low */
    double scaled = x * inv_ln2_32;
    int n = (int)(scaled + (scaled >= 0.0 ? 0.5 : -0.5));
    double nf = (double)n;
    double r = (x - nf * ln2_32_hi) - nf * ln2_32_lo;
    /* Degree-5 Estrin polynomial for exp(r) on |r| <= 0.01083, error < 2^-56. */
    double r2 = r * r;
    double p01 = 1.0 + r;
    double p23 = 0x1.0000000000000p-1 + 0x1.5555555555555p-3 * r;
    double p45 = 0x1.5555555555555p-5 + 0x1.1111111111111p-7 * r;
    double p = p01 + r2 * (p23 + r2 * p45);
    int j = n & 31;
    int k = (n - j) >> 5;
    double s = rt_exp2_tab[j] * p;
    if (k >= -1022 && k <= 1023) {
        union { double d; unsigned long long u; } pw;
        pw.u = (unsigned long long)(k + 1023) << 52;
        return s * pw.d;
    }
    return s * rt_pow2(k);
}

double log(double x) {
    union { double d; unsigned long long u; } v;
    v.d = x;
    unsigned long long ux = v.u;
    int e2 = 0;
    /* Fast single-branch check for normal positive doubles. */
    if ((ux - 0x0010000000000000ULL) >= 0x7fe0000000000000ULL) {
        if (x != x) return x;
        if (x > 0x1.fffffffffffffp+1023) return x;
        if (x == 0.0) {
            v.u = 0xfff0000000000000ULL;
            return v.d;
        }
        if (x < 0.0) {
            v.u = 0x7ff8000000000000ULL;
            return v.d;
        }
        v.d = x * 0x1.0p+52;
        ux = v.u;
        e2 = -52;
    }
    e2 = e2 + (int)((ux >> 52) & 0x7ffULL) - 1023;
    int idx = (int)((ux >> 46) & 63ULL);
    v.u = (ux & 0x000fffffffffffffULL) | (1023ULL << 52);
    double m = v.d; /* [1, 2) */
    /* c = 1 + (2*idx + 1)/128 is exact; |u| <= 1/128 < 0.00782, zero division. */
    double c = 1.0 + (double)(2 * idx + 1) * 0x1.0p-7;
    double u = (m - c) * rt_log_inv_tab[idx];
    double u2 = u * u;
    double u4 = u2 * u2;
    /* log(1+u) = u - u^2/2 + u^3/3 - u^4/4 + u^5/5 - u^6/6 + u^7/7, error < 2^-58. */
    double q01 = u - 0x1.0000000000000p-1 * u2;
    double q23 = 0x1.5555555555555p-2 - 0x1.0000000000000p-2 * u;
    double q45 = 0x1.999999999999ap-3 - 0x1.5555555555555p-3 * u;
    double q6  = 0x1.2492492492492p-3;
    double poly = q01 + (u * u2) * (q23 + u2 * (q45 + q6 * u2));
    double ln2_hi = 0x1.62e42fefa0000p-1;
    double ln2_lo = 0x1.cf79abc9e3b3ap-40;
    return (double)e2 * ln2_hi + ((double)e2 * ln2_lo + (rt_log_c_tab[idx] + poly));
}

double log10(double x) {
    return log(x) * 0x1.bcb7b1526e50ep-2;
}

double pow(double x, double y) {
    if (y == 0.0) return 1.0;
    if (x != x) return x;
    if (y != y) return y;
    if (x == 1.0) return 1.0;
    /* An integral exponent is exact under repeated squaring, and it is the
     * only case where a negative base has a real result at all. */
    if (y > -1024.0 && y < 1024.0 && y == floor(y)) {
        long long n = (long long)y;
        int neg = 0;
        if (n < 0) { neg = 1; n = -n; }
        double base = x;
        double r = 1.0;
        while (n > 0) {
            if (n & 1) r = r * base;
            base = base * base;
            n = n >> 1;
        }
        if (neg) r = 1.0 / r;
        return r;
    }
    if (x == 0.0) {
        union { double d; unsigned long long u; } v;
        v.u = y > 0.0 ? 0x0000000000000000ULL : 0x7ff0000000000000ULL;
        return v.d;
    }
    if (x < 0.0) {
        union { double d; unsigned long long u; } v;
        v.u = 0x7ff8000000000000ULL;
        return v.d;
    }
    if (x > 0x1.fffffffffffffp+1023) return y > 0.0 ? x : 0.0;
    return exp(y * log(x));
}

double atan2(double y, double x) {
    if (x != x || y != y) {
        union { double d; unsigned long long u; } v;
        v.u = 0x7ff8000000000000ULL;
        return v.d;
    }
    double pi = 0x1.921fb54442d18p+1;
    double pi_half = 0x1.921fb54442d18p+0;
    if (x > 0.0) return atan(y / x);
    if (x < 0.0) {
        if (y >= 0.0) return atan(y / x) + pi;
        return atan(y / x) - pi;
    }
    if (y > 0.0) return pi_half;
    if (y < 0.0) return -pi_half;
    return 0.0;
}

double asin(double x) {
    if (x != x) return x;
    if (x > 1.0 || x < -1.0) {
        union { double d; unsigned long long u; } v;
        v.u = 0x7ff8000000000000ULL;
        return v.d;
    }
    double pi_half = 0x1.921fb54442d18p+0;
    if (x == 1.0) return pi_half;
    if (x == -1.0) return -pi_half;
    /* atan2(x, sqrt(1-x*x)) rather than atan(x / sqrt(...)): the quotient
     * has no quadrant, and (1-x)*(1+x) keeps the cancellation away from
     * x = 1, where 1-x*x has already lost half its digits. */
    return atan2(x, sqrt((1.0 - x) * (1.0 + x)));
}

double acos(double x) {
    if (x != x) return x;
    return 0x1.921fb54442d18p+0 - asin(x);
}

/* setjmp / longjmp.
 *
 * Saving the frame pointer and the return address is not expressible in the
 * language, so the backend lowers __builtin_setjmp / __builtin_longjmp
 * itself (IR_FRAME_ADDR / IR_RETURN_ADDR / IR_LONGJMP, all of which cg64
 * implements) and the libc names are one-line wrappers.  jmp_buf belongs to
 * the caller: an array of long large enough for the saved frame, fp, lr and
 * the callee-saved registers. */
int setjmp(long *env) {
    return __builtin_setjmp((void *)env);
}
void longjmp(long *env, int val) {
    __builtin_longjmp((void *)env, val);
}

/* gcc_torture's link-time assertion.  A case calls link_error() only on a
 * path that is supposed to be unreachable -- dead after constant folding, or
 * guarded by a condition the optimiser must prove false -- and on ELF the
 * unresolved symbol is what reports failure: the link breaks if the call
 * survives.
 *
 * A static Mach-O link has nowhere to defer an undefined symbol to, so it
 * would reject every such case whether or not the compiler got it right.
 * Give the name the body the idiom already implies instead: reaching it *is*
 * the failure, and abort() says so.  The two cases this unblocks still fail
 * if their guard is ever taken. */
void link_error(void) {
    abort();
}


/* Shared body of the strto* family: parses [ws][sign][base prefix][digits] and
 * returns the magnitude, with the sign reported through *neg.  On overflow
 * *ovf is set and the returned magnitude is ULLONG_MAX (glibc saturates). */
static unsigned long long strtou_body(const char *s, char **end, int base,
                                      int *neg, int *ovf) {
    const char *nptr = s;
    *ovf = 0;
    while (isspace((unsigned char)*s)) s = s + 1;
    *neg = 0;
    if (*s == '+') s = s + 1;
    else if (*s == '-') {
        *neg = 1;
        s = s + 1;
    }
    if (base != 0 && (base < 2 || base > 36)) {
        if (end) *end = (char *)nptr;
        return 0;
    }
    if (base == 0) {
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X') && isxdigit((unsigned char)s[2])) {
            base = 16;
            s = s + 2;
        } else if (s[0] == '0') base = 8;
        else base = 10;
    } else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')
               && isxdigit((unsigned char)s[2])) {
        s = s + 2;
    }
    unsigned long long v = 0;
    unsigned long long ubase = (unsigned long long)base;
    unsigned long long umax = 18446744073709551615ULL;
    int any = 0;
    while (1) {
        int d;
        char c = *s;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'Z') d = c - 'A' + 10;
        else break;
        if (d >= base) break;
        any = 1;
        if (!*ovf) {
            if (v > umax / ubase || (v == umax / ubase && (unsigned long long)d > umax % ubase))
                *ovf = 1;
            else
                v = v * ubase + (unsigned long long)d;
        }
        s = s + 1;
    }
    if (!any) {
        if (end) *end = (char *)nptr;
        return 0;
    }
    if (end) *end = (char *)s;
    if (*ovf) return umax;
    return v;
}

long strtol(const char *s, char **end, int base) {
    int neg;
    int ovf;
    unsigned long long v = strtou_body(s, end, base, &neg, &ovf);
    unsigned long long lim_pos = 9223372036854775807ULL;
    unsigned long long lim_neg = 9223372036854775808ULL;
    if (ovf || (!neg && v > lim_pos) || (neg && v > lim_neg)) {
        errno = 34;
        if (neg) return -9223372036854775807L - 1L;
        return 9223372036854775807L;
    }
    if (neg) return -(long)v;
    return (long)v;
}

long long strtoll(const char *s, char **end, int base) {
    return (long long)strtol(s, end, base);
}

unsigned long long strtoull(const char *s, char **end, int base) {
    int neg;
    int ovf;
    unsigned long long v = strtou_body(s, end, base, &neg, &ovf);
    if (ovf) {
        errno = 34;
        return 18446744073709551615ULL;
    }
    if (neg) return 0ULL - v;
    return v;
}

unsigned long strtoul(const char *s, char **end, int base) {
    return (unsigned long)strtoull(s, end, base);
}

int atoi(const char *s) {
    return (int)strtol(s, 0, 10);
}

long atol(const char *s) {
    return strtol(s, 0, 10);
}

/* 10^k as an exact long double, for k <= LD_POW10_EXACT.  10^27 = 2^27 * 5^27
 * and 5^27 < 2^64, so every power up to that fits the x87 64-bit mantissa with
 * no rounding; the loop below therefore only multiplies exact values. */
static long double pow10_exact(int k) {
    long double p = 1.0L;
    while (k > 0) {
        p = p * 10.0L;
        k = k - 1;
    }
    return p;
}

/* Parse a decimal floating literal by accumulating the digits as an exact
 * integer mantissa and applying the decimal exponent in as few scalings as
 * possible.  Scaling digit by digit (v += 0.1 * d, place *= 0.1) instead
 * compounds the representation error of 0.1 across every fraction digit, so
 * "7.125" — a value with an exact binary form — came back as 7.12499...  The
 * compiler parses every float literal in its input through here, so that error
 * would land in the constants of every program the self-hosted compiler builds.
 *
 * Only integer-valued literals appear below, which parse exactly under both
 * this implementation and the host's, keeping the bootstrap a fixed point. */
static int hex_char_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* True when `v` converts to a double without rounding: a 53-bit significand
 * holds exactly the values whose odd part is below 2^53, whatever the power
 * of two attached to it (2^63 included). */
static int fp_int_exact(unsigned long long v) {
    if (v == 0) return 1;
    while ((v & 1) == 0) v = v >> 1;
    return v < (1ULL << 53);
}

static long double strtofp_body(const char *s, char **end) {
    const char *start = s;
    while (isspace((unsigned char)*s)) s = s + 1;
    int neg = 0;
    if (*s == '+') s = s + 1;
    else if (*s == '-') {
        neg = 1;
        s = s + 1;
    }

    /* INF / INFINITY / NAN (C99).  Case-insensitive.  Never read past NUL. */
    {
        char c0 = s[0];
        char c1 = c0 ? s[1] : 0;
        char c2 = c1 ? s[2] : 0;
        if (c0 >= 'A' && c0 <= 'Z') c0 = (char)(c0 - 'A' + 'a');
        if (c1 >= 'A' && c1 <= 'Z') c1 = (char)(c1 - 'A' + 'a');
        if (c2 >= 'A' && c2 <= 'Z') c2 = (char)(c2 - 'A' + 'a');
        if (c0 == 'i' && c1 == 'n' && c2 == 'f') {
            s = s + 3;
            /* optional "inity" */
            char w0 = s[0];
            char w1 = w0 ? s[1] : 0;
            char w2 = w1 ? s[2] : 0;
            char w3 = w2 ? s[3] : 0;
            char w4 = w3 ? s[4] : 0;
            if (w0 >= 'A' && w0 <= 'Z') w0 = (char)(w0 - 'A' + 'a');
            if (w1 >= 'A' && w1 <= 'Z') w1 = (char)(w1 - 'A' + 'a');
            if (w2 >= 'A' && w2 <= 'Z') w2 = (char)(w2 - 'A' + 'a');
            if (w3 >= 'A' && w3 <= 'Z') w3 = (char)(w3 - 'A' + 'a');
            if (w4 >= 'A' && w4 <= 'Z') w4 = (char)(w4 - 'A' + 'a');
            if (w0 == 'i' && w1 == 'n' && w2 == 'i' && w3 == 't' && w4 == 'y')
                s = s + 5;
            if (end) *end = (char *)s;
            /* long double is 80-bit on x86-64 but the same 64 bits as double
             * on arm64, so a fixed bit pattern cannot serve both.  Dividing
             * a non-zero by zero raises the trap the hardware defines, which
             * every target agrees on. */
            {
                long double one = 1.0L;
                long double inf = one / 0.0L;
                return neg ? -inf : inf;
            }
        }
        if (c0 == 'n' && c1 == 'a' && c2 == 'n') {
            s = s + 3;
            if (*s == '(') {
                const char *p = s + 1;
                while (*p && *p != ')') p = p + 1;
                if (*p == ')') s = p + 1;
                /* else leave s at '(' so endptr is after "nan", matching C99 */
            }
            if (end) *end = (char *)s;
            {
                long double zero = 0.0L;
                long double nan = zero / zero;
                return neg ? -nan : nan;
            }
        }
    }

    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        const char *h = s + 2;
        int hex_ok = 0;
        if (hex_char_val(*h) >= 0) hex_ok = 1;
        else if (*h == '.' && hex_char_val(h[1]) >= 0) hex_ok = 1;
        if (!hex_ok) {
            /* "0x" without a hex digit is a decimal 0, remainder at 'x'. */
        } else {
        s = s + 2;
        long double mant = 0.0L;
        int any = 0;
        int shift_bits = 0;
        for (;;) {
            int v = hex_char_val(*s);
            if (v < 0) break;
            any = 1;
            mant = mant * 16.0L + (long double)v;
            s = s + 1;
        }
        if (*s == '.') {
            s = s + 1;
            for (;;) {
                int v = hex_char_val(*s);
                if (v < 0) break;
                any = 1;
                mant = mant * 16.0L + (long double)v;
                shift_bits = shift_bits - 4;
                s = s + 1;
            }
        }
        if (!any) {
            if (end) *end = (char *)start;
            return 0.0L;
        }
        int bin_exp = 0;
        if (*s == 'p' || *s == 'P') {
            const char *ppos = s;
            s = s + 1;
            int pneg = 0;
            if (*s == '+') s = s + 1;
            else if (*s == '-') {
                pneg = 1;
                s = s + 1;
            }
            if (isdigit((unsigned char)*s)) {
                while (isdigit((unsigned char)*s)) {
                    if (bin_exp < 100000) bin_exp = bin_exp * 10 + (*s - '0');
                    s = s + 1;
                }
                if (pneg) bin_exp = -bin_exp;
            } else {
                s = ppos;
            }
        }
        if (end) *end = (char *)s;
        int total_exp = bin_exp + shift_bits;
        while (total_exp >= 32) {
            mant = mant * 4294967296.0L;
            total_exp = total_exp - 32;
        }
        while (total_exp > 0) {
            mant = mant * 2.0L;
            total_exp = total_exp - 1;
        }
        while (total_exp <= -32) {
            mant = mant / 4294967296.0L;
            total_exp = total_exp + 32;
        }
        while (total_exp < 0) {
            mant = mant / 2.0L;
            total_exp = total_exp + 1;
        }
        if (neg) mant = -mant;
        return mant;
        }
    }

    /* Fold the significand into a 64-bit integer alongside the floating
     * accumulator, which keeps its original form.  Integer folding is exact
     * on every target; folding into `long double` assumes the x86-64 80-bit
     * format, whose 64-bit significand holds 20 decimal digits.  On arm64
     * long double *is* double (53-bit significand), so folding the 19 digits
     * of 2^63 rounds up to 2^63+2^11 -- self-hosted fakecc then embeds a
     * wrong literal for ast.c's 9223372036854775808.0L and the bootstrap
     * never reaches a fixed point. */
    long double mant = 0.0L;
    unsigned long long acc = 0;
    int in_acc = 1;
    int zeros = 0;      /* fractional zeros held back; see below */
    int any = 0;
    int ndig = 0;   /* digits folded into mant; 80-bit ld is exact to 2^64 */
    int dexp = 0;   /* power of ten still to apply to mant */
    while (isdigit((unsigned char)*s)) {
        any = 1;
        /* Cap at 21 digits (not 19): 2^64 is 20 digits and must stay exact.
         * Extra digits beyond that become a power of ten, like rounding zeros. */
        if (ndig < 21) {
            mant = mant * 10.0L + (long double)(*s - '0');
            ndig = ndig + 1;
        } else {
            dexp = dexp + 1;
        }
        if (in_acc) {
            unsigned digit = (unsigned)(*s - '0');
            if (acc <= (~(unsigned long long)0 - digit) / 10)
                acc = acc * 10 + digit;
            else
                in_acc = 0;
        }
        s = s + 1;
    }
    if (*s == '.') {
        s = s + 1;
        while (isdigit((unsigned char)*s)) {
            any = 1;
            if (ndig < 21) {
                mant = mant * 10.0L + (long double)(*s - '0');
                ndig = ndig + 1;
                dexp = dexp - 1;
            }
            if (in_acc) {
                unsigned digit = (unsigned)(*s - '0');
                if (digit == 0) {
                    /* Hold the zero back.  A trailing zero after the point
                     * does not change the value, and folding it in would
                     * inflate acc past double's 53-bit significand, so that
                     * 9007199254740993.0 would round once to fit and again
                     * on the /10 that cancels it -- landing on 2^53+2
                     * instead of 2^53.  A later non-zero digit applies the
                     * held zeros first. */
                    zeros = zeros + 1;
                } else {
                    while (zeros > 0) {
                        if (acc > (~(unsigned long long)0) / 10) {
                            in_acc = 0;
                            break;
                        }
                        acc = acc * 10;
                        zeros = zeros - 1;
                    }
                    if (in_acc) {
                        if (acc <= (~(unsigned long long)0 - digit) / 10)
                            acc = acc * 10 + digit;
                        else
                            in_acc = 0;
                    }
                }
            }
            s = s + 1;
        }
    }
    if (!any) {
        if (end) *end = (char *)start;
        return 0.0L;
    }

    if (*s == 'e' || *s == 'E') {
        const char *epos = s;
        s = s + 1;
        int eneg = 0;
        if (*s == '+') s = s + 1;
        else if (*s == '-') {
            eneg = 1;
            s = s + 1;
        }
        if (isdigit((unsigned char)*s)) {
            int exp = 0;
            while (isdigit((unsigned char)*s)) {
                if (exp < 100000) exp = exp * 10 + (*s - '0');
                s = s + 1;
            }
            if (eneg) dexp = dexp - exp;
            else dexp = dexp + exp;
        } else {
            s = epos;   /* no digits after 'e': the exponent is not part of it */
        }
    }
    if (end) *end = (char *)s;

    /* Take the exact integer significand when it survived and converts
     * without rounding: with no power of ten left to apply a single
     * conversion rounds correctly once, and otherwise the value must itself
     * be representable so the scaling division cannot round a second time.
     * Its decimal exponent is the floating one plus the zeros held back. */
    if (in_acc) {
        int iexp = dexp + zeros;
        if (iexp == 0 || fp_int_exact(acc)) {
            mant = (long double)acc;
            dexp = iexp;
        }
    }

    /* Scale by powers of ten without leaping past the finite range into
     * +inf.  Near LDBL_MAX (~1.19e4932), mant*10^27 can round up to
     * infinity even when the mathematical value is still finite — then
     * self-hosted fakecc embeds LDBL_MAX literals as inf (ieee/pr36332).
     * Clamp that rounding overflow to the finite max; only a clearly
     * out-of-range mantissa becomes ±inf. */
    {
        long double ld_max = 0xf.fffffffffffffffp+16380L;
        long double pos_inf = 1.0L / 0.0L;
        while (dexp > 0) {
            int step = dexp;
            if (step > 27) step = 27;
            long double factor = pow10_exact(step);
            long double next = mant * factor;
            if (next > ld_max) {
                /* ld_max/factor rounds down, and prior *10^27 steps add a
                 * ULP or two, so an in-range LDBL_MAX input can look
                 * slightly past the limit.  Pad by ~2^-60 relatively. */
                long double lim = ld_max / factor;
                long double lim_pad = lim + lim * 0x1p-60L;
                if (mant > lim_pad)
                    mant = pos_inf;
                else
                    mant = ld_max;
                dexp = 0;
                break;
            }
            mant = next;
            dexp = dexp - step;
        }
        while (dexp < 0) {
            int step = -dexp;
            if (step > 27) step = 27;
            mant = mant / pow10_exact(step);
            dexp = dexp + step;
        }
    }

    if (neg) mant = -mant;
    return mant;
}

static const double rt_pow10_dbl[23] = {
    1e0,  1e1,  1e2,  1e3,  1e4,  1e5,  1e6,  1e7,
    1e8,  1e9,  1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
    1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22
};

double strtod(const char *s, char **end) {
    /* Clinger's exact IEEE-754 double fast path: when significand <= 15
     * decimal digits (< 2^53) and |exp10| <= 22, both the integer and
     * 10^|exp10| are exact in double, so one mul/div is 0.5-ULP exact
     * without touching x87 long double. */
    const char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'
           || *p == '\f' || *p == '\v')
        p = p + 1;
    int neg = 0;
    if (*p == '-') { neg = 1; p = p + 1; }
    else if (*p == '+') { p = p + 1; }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
        return (double)strtofp_body(s, end);
    unsigned long long acc = 0;
    int sig = 0;
    int any = 0;
    int dexp = 0;
    while (*p >= '0' && *p <= '9') {
        any = 1;
        unsigned int d = (unsigned int)(*p - '0');
        if (sig > 0 || d != 0) {
            if (sig < 15 || (sig == 15 && acc < 900719925474099ULL)) {
                acc = acc * 10ULL + (unsigned long long)d;
                sig = sig + 1;
            } else {
                return (double)strtofp_body(s, end);
            }
        }
        p = p + 1;
    }
    if (*p == '.') {
        p = p + 1;
        while (*p >= '0' && *p <= '9') {
            any = 1;
            unsigned int d = (unsigned int)(*p - '0');
            if (sig > 0 || d != 0) {
                if (sig < 15 || (sig == 15 && acc < 900719925474099ULL)) {
                    acc = acc * 10ULL + (unsigned long long)d;
                    sig = sig + 1;
                } else {
                    return (double)strtofp_body(s, end);
                }
            }
            dexp = dexp - 1;
            p = p + 1;
        }
    }
    if (!any)
        return (double)strtofp_body(s, end);
    if (*p == 'e' || *p == 'E') {
        const char *epos = p;
        p = p + 1;
        int eneg = 0;
        if (*p == '+') p = p + 1;
        else if (*p == '-') { eneg = 1; p = p + 1; }
        if (*p >= '0' && *p <= '9') {
            int e = 0;
            while (*p >= '0' && *p <= '9') {
                if (e < 10000) e = e * 10 + (*p - '0');
                p = p + 1;
            }
            dexp = eneg ? (dexp - e) : (dexp + e);
        } else {
            p = epos;
        }
    }
    if (acc == 0) {
        if (end) *end = (char *)p;
        return neg ? -0.0 : 0.0;
    }
    if (dexp >= -22 && dexp <= 22) {
        double val = (double)acc;
        if (dexp > 0) val = val * rt_pow10_dbl[dexp];
        else if (dexp < 0) val = val / rt_pow10_dbl[-dexp];
        if (neg) val = -val;
        if (end) *end = (char *)p;
        return val;
    }
    return (double)strtofp_body(s, end);
}

float strtof(const char *s, char **end) {
    return (float)strtofp_body(s, end);
}

long double strtold(const char *s, char **end) {
    return strtofp_body(s, end);
}

static void qsort_swap(char *a, char *b, size_t sz) {
    char tmp[64];
    size_t left = sz;
    while (left > 0) {
        size_t n = left;
        if (n > 64) n = 64;
        memcpy(tmp, a, n);
        memcpy(a, b, n);
        memcpy(b, tmp, n);
        a = a + n;
        b = b + n;
        left = left - n;
    }
}

static void qsort_rec(char *base, size_t n, size_t sz,
                      int (*cmp)(const void *, const void *)) {
    /* Lomuto partition: pivot = last element.  Every element left of the
     * final pivot slot is < pivot, every element right is >= pivot, so the
     * pivot lands at a strictly interior index and both sides are smaller
     * than n — the old Hoare scheme could return mid == n on a sorted pair
     * (pivot == max), recursing on (base, n) forever.  Tail-call the larger
     * partition so stack depth stays O(log n). */
    while (n > 1) {
        char *pivot = base + (n - 1) * sz;
        size_t i;
        size_t store = 0;
        for (i = 0; i < n - 1; i = i + 1) {
            if (cmp(base + i * sz, pivot) < 0) {
                if (i != store) qsort_swap(base + i * sz, base + store * sz, sz);
                store = store + 1;
            }
        }
        if (store != n - 1) qsort_swap(base + store * sz, pivot, sz);
        if (store < n - store - 1) {
            qsort_rec(base, store, sz, cmp);
            base = base + (store + 1) * sz;
            n = n - store - 1;
        } else {
            qsort_rec(base + (store + 1) * sz, n - store - 1, sz, cmp);
            n = store;
        }
    }
}

void qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *)) {
    if (base == 0 || n < 2 || sz == 0 || cmp == 0) return;
    qsort_rec((char *)base, n, sz, cmp);
}

double fmod(double x, double y) {
    double q;
    double t;
    union { double d; unsigned long long u; } nanv;
    if (y == 0.0 || x != x || y != y) {
        nanv.u = 0x7ff8000000000000ULL;
        return nanv.d;
    }
    q = x / y;
    if (q >= 0.0) t = floor(q);
    else t = ceil(q);
    return x - t * y;
}

double sinh(double x) {
    if (x > 700.0) return exp(x) / 2.0;
    if (x < -700.0) return -exp(-x) / 2.0;
    return (exp(x) - exp(-x)) / 2.0;
}

double cosh(double x) {
    double a;
    if (x > 700.0 || x < -700.0) {
        a = x < 0.0 ? -x : x;
        return exp(a) / 2.0;
    }
    return (exp(x) + exp(-x)) / 2.0;
}

/* glibc TYPE_3 random(): 31-word additive generator, separation 3.
 * Matches glibc rand() after srand(), including the 310-step warmup, so a
 * network that was tuned against glibc (genann's XOR trainer) converges.
 * The simple 1103515245 LCG does not. */
static int rt_rand_st[31];
static int rt_rand_f;
static int rt_rand_r;
static int rt_rand_ready;

static void rt_rand_step(int *out) {
    unsigned int val = (unsigned int)rt_rand_st[rt_rand_f] + (unsigned int)rt_rand_st[rt_rand_r];
    int nstate = 31;
    rt_rand_st[rt_rand_f] = (int)val;
    *out = (int)((val >> 1) & 0x7fffffffu);
    rt_rand_f = rt_rand_f + 1;
    if (rt_rand_f >= nstate) {
        rt_rand_f = 0;
        rt_rand_r = rt_rand_r + 1;
    } else {
        rt_rand_r = rt_rand_r + 1;
        if (rt_rand_r >= nstate) rt_rand_r = 0;
    }
}

void srand(unsigned int seed) {
    int i;
    int kc;
    int discard;
    long word;
    long hi;
    long lo;
    if (seed == 0) seed = 1;
    rt_rand_st[0] = (int)seed;
    word = (long)seed;
    for (i = 1; i < 31; i = i + 1) {
        hi = word / 127773;
        lo = word % 127773;
        word = 16807 * lo - 2836 * hi;
        if (word < 0) word = word + 2147483647;
        rt_rand_st[i] = (int)word;
    }
    rt_rand_f = 3;
    rt_rand_r = 0;
    kc = 310;
    while (kc > 0) {
        kc = kc - 1;
        rt_rand_step(&discard);
    }
    rt_rand_ready = 1;
}

int rand(void) {
    int r;
    if (!rt_rand_ready) srand(1);
    rt_rand_step(&r);
    return r;
}

double tanh(double x) {
    double e;
    if (x > 20.0) return 1.0;
    if (x < -20.0) return -1.0;
    e = exp(2.0 * x);
    return (e - 1.0) / (e + 1.0);
}

/* chmod() and getenv() are platform-specific:
 *   - Linux builds use the raw syscall numbers / /proc/self/environ
 *     (see stdlib_linux.c);
 *   - Darwin builds leave the names undefined so the arm64 backend emits
 *     its own chmod syscall and the envp-scanning getenv builtin.
 * Keeping the Linux bodies here would be selected on every target (this
 * file is un-suffixed) and shadow the correct Darwin implementations. */

/* The va_copy helper is target-specific and lives in stdlib_darwin.c /
 * stdlib_linux.c: a va_list is 24 bytes on x86-64 but a single pointer on
 * arm64, so the copy width cannot be shared. */
