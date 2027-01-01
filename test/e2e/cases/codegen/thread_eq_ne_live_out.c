// expect: 0
package main;

/* Regression test for opt_thread_known_eq_ne bypassing a middle block whose
 * instructions define values used outside that block (e.g., a loop-entry phi
 * IR_COPY created by loop-header copying).  When the pre-loop guard
 * (c == -1) threads directly past the loop header's (c != -1) test into the
 * loop body, skipping the header's phi copy leaves the loop body reading an
 * uninitialized register/spill slot on the first iteration. */

static const char *g_data = "line1\nline2\n";
static int g_pos = 0;

__attribute__((noinline))
static int next_char(void) {
    if (!g_data[g_pos]) return -1;
    return (unsigned char)g_data[g_pos++];
}

static char g_buf[64];
static int g_len = 0;

__attribute__((noinline))
static void push_ch(char ch) {
    g_buf[g_len++] = ch;
}

__attribute__((noinline))
static int read_line(int keep_nl) {
    g_len = 0;
    int c = next_char();
    if (c == -1) return -1;
    while (c != -1) {
        if (c == '\n') {
            if (keep_nl) push_ch('\n');
            break;
        }
        push_ch((char)c);
        c = next_char();
    }
    g_buf[g_len] = 0;
    return g_len;
}

static int eq_str(const char *a, const char *b) {
    int i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == b[i];
}

int main(void) {
    int n1 = read_line(0);
    if (n1 != 5 || !eq_str(g_buf, "line1")) return 1;
    int n2 = read_line(0);
    if (n2 != 5 || !eq_str(g_buf, "line2")) return 2;
    int n3 = read_line(0);
    if (n3 != -1) return 3;
    return 0;
}
