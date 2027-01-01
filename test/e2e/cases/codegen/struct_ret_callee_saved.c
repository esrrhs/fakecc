// expect: 0
// Regression test: collect_callee_saved() must mark IR_CALL secondary return
// values (in->b/c/d, e.g. RDX of a 16-byte INTEGER-class struct return) as
// emitted when skip_body/fused_skip is active, so callee-saved registers
// holding those return words are properly saved and restored.
package main;

typedef struct {
    int type;
    int flag;
    long long raw;
} CVar;

typedef struct {
    long long pad[7];
    CVar tbl;
} State;

static volatile long long g_sink = 0;

CVar make_nil(void) {
    CVar v;
    v.type = 0;
    v.flag = 0;
    v.raw = g_sink;
    return v;
}

CVar make_key(State *s, long long tag) {
    CVar v;
    v.type = 4;
    v.flag = (int)(tag & 7);
    v.raw = (long long)s + tag * 131 + g_sink;
    return v;
}

long long unwrap_tbl(CVar v) {
    g_sink += 0;
    return v.raw ^ (long long)v.type;
}

CVar table_lookup(long long tbl, CVar key) {
    CVar out;
    out.type = key.type;
    out.flag = key.flag;
    out.raw = tbl + key.raw + g_sink;
    return out;
}

CVar get_global(State *s, long long tag) {
    if (!s || tag == 0) return make_nil();
    CVar k = make_key(s, tag);
    return table_lookup(unwrap_tbl(s->tbl), k);
}

int main(void) {
    State st;
    st.tbl.type = 5;
    st.tbl.flag = 0;
    st.tbl.raw = 0x12345678LL;

    long long a = 10 + g_sink;
    long long b = 20 + g_sink;
    long long c = 30 + g_sink;
    long long d = 40 + g_sink;
    long long e = 50 + g_sink;
    long long f = 60 + g_sink;

    for (long long i = 1; i <= 5; i++) {
        CVar r = get_global(&st, i);
        if (r.type != 4) return 1;
        long long expected = (st.tbl.raw ^ 5) + ((long long)&st + i * 131);
        if (r.raw != expected) return 2;
        if (a != 10 || b != 20 || c != 30 || d != 40 || e != 50 || f != 60)
            return 3;
    }
    return 0;
}
