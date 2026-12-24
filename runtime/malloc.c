/* mmap-backed freelist allocator — FakeCC dialect.
 *
 * free() used to walk an address-ordered list to coalesce. A self-hosted
 * compile frees millions of blocks and that walk was the whole profile.
 * Chunks carry a footer and a doubly-linked size-class bin, so free finds
 * the physical neighbours and unlinks them in constant time. Small blocks
 * (<= 256 bytes) additionally use bounded per-size singly-linked fastbins
 * to avoid split/coalesce traffic on hot malloc/free pairs. malloc still
 * returns zeroed memory: a self-hosted compiler must not observe leftover
 * bytes from a recycled block. */
package runtime;

struct chunk {
    size_t size;             /* usable bytes; multiple of 16 */
    size_t user_size;
    struct chunk *next_free;
    struct chunk *prev_free;
    size_t state;            /* 0 allocated, 1 on coalescing bin, 2 on small fastbin */
    size_t pad;              /* header is 48 bytes, so the user pointer is 16-aligned */
};

/* 16, 32, ... and a final bin for everything >= 16MB. */
static struct chunk *bins[21];
static unsigned int bins_mask;

/* Bounded O(1) segregated fastbins for 16..256 byte blocks (16-byte steps). */
static struct chunk *fastbins[16];
static size_t fastbin_count[16];

static size_t __fakecc_alloc_align16(size_t n) {
    if (n > ((size_t)-16)) return (size_t)-16;
    return (n + 15) & ~((size_t)15);
}

static int __fakecc_alloc_floor_bin(size_t sz) {
    int b;
    if (sz <= 16) return 0;
    b = 59 - __builtin_clzll((unsigned long long)sz);
    if (b > 20) return 20;
    return b;
}

static void __fakecc_alloc_zero_small(void *p, size_t n) {
    unsigned long long *zp = (unsigned long long *)p;
    zp[0] = 0;
    zp[1] = 0;
    if (n > 16) {
        size_t words = n >> 3;
        size_t wi = 2;
        while (wi < words) {
            zp[wi] = 0;
            zp[wi + 1] = 0;
            wi = wi + 2;
        }
    }
}

static void *map_anon(size_t n) {
    long p = __syscall(9, 0, (long)n, 3, __fakecc_map_private_anon, -1, 0);
    if (p < 0) return 0;
    return (void *)p;
}

static size_t *__fakecc_alloc_footer_of(struct chunk *c) {
    return (size_t *)((char *)c + sizeof(struct chunk) + c->size);
}

static void __fakecc_alloc_write_footer(struct chunk *c) {
    *__fakecc_alloc_footer_of(c) = c->size;
}

static struct chunk *__fakecc_alloc_phys_next(struct chunk *c) {
    return (struct chunk *)((char *)__fakecc_alloc_footer_of(c) + 16);
}

static struct chunk *__fakecc_alloc_phys_prev(struct chunk *c) {
    size_t prev_sz = *(size_t *)((char *)c - 16);
    if (prev_sz == 0) return 0;
    return (struct chunk *)((char *)c - 16 - prev_sz - sizeof(struct chunk));
}

static void __fakecc_alloc_bin_unlink(struct chunk *c) {
    int b = __fakecc_alloc_floor_bin(c->size);
    if (c->prev_free) c->prev_free->next_free = c->next_free;
    else {
        bins[b] = c->next_free;
        if (bins[b] == 0) bins_mask = bins_mask & ~(1u << b);
    }
    if (c->next_free) c->next_free->prev_free = c->prev_free;
    c->next_free = 0;
    c->prev_free = 0;
    c->state = 0;
}

static void __fakecc_alloc_bin_push(struct chunk *c) {
    int b = __fakecc_alloc_floor_bin(c->size);
    c->prev_free = 0;
    c->next_free = bins[b];
    if (bins[b]) bins[b]->prev_free = c;
    bins[b] = c;
    bins_mask = bins_mask | (1u << b);
    c->state = 1;
    __fakecc_alloc_write_footer(c);
}

static void heap_grow(size_t need) {
    /* Overhead in a fresh mapping: 16-byte leading dummy footer + chunk header
     * + 16-byte chunk footer + end sentinel header. */
    size_t extra = 2 * sizeof(struct chunk) + 32;
    size_t region;
    char *p;
    struct chunk *c;
    struct chunk *end;
    if (need > ((size_t)-1) - extra - 4095) return;
    region = need + extra;
    region = (region + 4095) & ~((size_t)4095);
    if (region < 1048576) region = 1048576;
    p = (char *)map_anon(region);
    if (p == 0) return;
    if (__fakecc_asan_active) __asan_unpoison_memory_region(p, region);
    /* 16-byte dummy footer so the first chunk has no physical predecessor. */
    *(size_t *)p = 0;
    c = (struct chunk *)(p + 16);
    end = (struct chunk *)(p + region - sizeof(struct chunk));
    c->size = (size_t)((char *)end - ((char *)c + sizeof(struct chunk)) - 16);
    c->user_size = 0;
    c->pad = 0;
    end->size = 0;
    end->user_size = 0;
    end->next_free = 0;
    end->prev_free = 0;
    end->state = 0; /* sentinel: allocated, so free() never coalesces past the mapping */
    end->pad = 0;
    __fakecc_alloc_bin_push(c);
}

static struct chunk *__fakecc_alloc_take_fit(size_t n) {
    int b = __fakecc_alloc_floor_bin(n);
    struct chunk *c = bins[b];
    int steps = 0;
    unsigned int higher;
    if (b == 20) {
        while (c) {
            if (c->size >= n) return c;
            c = c->next_free;
        }
        return 0;
    }
    while (c && steps < 8) {
        if (c->size >= n) return c;
        c = c->next_free;
        steps = steps + 1;
    }
    higher = bins_mask & ((~0u) << (b + 1));
    if (higher == 0) return 0;
    return bins[__builtin_ctz(higher)];
}

__attribute__((noinline)) static void *__fakecc_malloc_slow(size_t n) {
    size_t req = n ? n : 1;
    struct chunk *c;
    void *ret;
    n = __fakecc_alloc_align16(req);
    if (n <= 256) {
        size_t idx = (n >> 4) - 1;
        c = fastbins[idx];
        if (c) {
            fastbins[idx] = c->next_free;
            fastbin_count[idx] = fastbin_count[idx] - 1;
            c->next_free = 0;
            c->state = 0;
            c->user_size = req;
            ret = (char *)c + sizeof(struct chunk);
            if (__fakecc_asan_active) __asan_unpoison_memory_region(ret, n);
            __fakecc_alloc_zero_small(ret, n);
            return ret;
        }
    }
    c = __fakecc_alloc_take_fit(n);
    if (c == 0) {
        heap_grow(n);
        c = __fakecc_alloc_take_fit(n);
        if (c == 0) return 0;
    }
    __fakecc_alloc_bin_unlink(c);
    if (c->size >= n + sizeof(struct chunk) + 32) {
        size_t old = c->size;
        struct chunk *rest;
        c->size = n;
        rest = (struct chunk *)((char *)c + sizeof(struct chunk) + n + 16);
        rest->size = old - n - sizeof(struct chunk) - 16;
        rest->user_size = 0;
        rest->pad = 0;
        __fakecc_alloc_write_footer(c);
        __fakecc_alloc_bin_push(rest);
    }
    c->state = 0;
    c->user_size = req;
    ret = (char *)c + sizeof(struct chunk);
    if (__fakecc_asan_active) __asan_unpoison_memory_region(ret, n);
    if (n <= 64) __fakecc_alloc_zero_small(ret, n);
    else memset(ret, 0, n);
    return ret;
}

void *malloc(size_t n) {
    if (n != 0 && n <= 256 && __fakecc_asan_active == 0) {
        size_t idx = (n - 1) >> 4;
        struct chunk *c = fastbins[idx];
        if (c) {
            void *ret = (char *)c + sizeof(struct chunk);
            fastbins[idx] = c->next_free;
            fastbin_count[idx] = fastbin_count[idx] - 1;
            c->state = 0;
            c->user_size = n;
            __fakecc_alloc_zero_small(ret, (idx + 1) << 4);
            return ret;
        }
    }
    return __fakecc_malloc_slow(n);
}

__attribute__((noinline)) static void __fakecc_free_slow(void *p) {
    struct chunk *c;
    struct chunk *n;
    struct chunk *left;
    c = (struct chunk *)((char *)p - sizeof(struct chunk));
    if (c->state != 0) return;
    if (__fakecc_asan_active) __asan_poison_memory_region(p, c->size);
    if (c->size <= 256) {
        size_t idx = (c->size >> 4) - 1;
        if (fastbin_count[idx] < 64) {
            c->state = 2;
            c->user_size = 0;
            c->next_free = fastbins[idx];
            fastbins[idx] = c;
            fastbin_count[idx] = fastbin_count[idx] + 1;
            return;
        }
    }
    n = __fakecc_alloc_phys_next(c);
    if (n->state == 1) {
        __fakecc_alloc_bin_unlink(n);
        c->size = c->size + 16 + sizeof(struct chunk) + n->size;
    }
    left = __fakecc_alloc_phys_prev(c);
    if (left && left->state == 1) {
        __fakecc_alloc_bin_unlink(left);
        left->size = left->size + 16 + sizeof(struct chunk) + c->size;
        left->user_size = 0;
        __fakecc_alloc_bin_push(left);
        return;
    }
    c->user_size = 0;
    __fakecc_alloc_bin_push(c);
}

void free(void *p) {
    if (p == 0) return;
    if (__fakecc_asan_active == 0) {
        struct chunk *c = (struct chunk *)((char *)p - sizeof(struct chunk));
        size_t sz = c->size;
        if (c->state == 0 && sz <= 256) {
            size_t idx = (sz >> 4) - 1;
            size_t cnt = fastbin_count[idx];
            if (cnt < 64) {
                c->state = 2;
                c->next_free = fastbins[idx];
                fastbins[idx] = c;
                fastbin_count[idx] = cnt + 1;
                return;
            }
        }
    }
    __fakecc_free_slow(p);
}

void *calloc(size_t n, size_t m) {
    size_t total;
    if (m != 0 && n > ((size_t)-1) / m) return 0;
    total = n * m;
    /* malloc() already zeroes the returned region. */
    return malloc(total);
}

void *realloc(void *p, size_t n) {
    struct chunk *c;
    void *q;
    size_t copy;
    if (p == 0) return malloc(n);
    if (n == 0) {
        free(p);
        return 0;
    }
    c = (struct chunk *)((char *)p - sizeof(struct chunk));
    if (c->size >= n) {
        if (__fakecc_asan_active) {
            __asan_poison_memory_region(p, c->size);
            __asan_unpoison_memory_region(p, n);
        }
        c->user_size = n;
        return p;
    }
    q = malloc(n);
    if (q == 0) return 0;
    copy = c->user_size;
    if (copy == 0 || copy > c->size) copy = c->size;
    if (copy > n) copy = n;
    memcpy(q, p, copy);
    free(p);
    return q;
}
