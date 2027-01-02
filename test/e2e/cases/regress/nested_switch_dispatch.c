// expect: 0
// Nested switches must preserve dispatch and values computed by intermediate blocks.
package main;

__attribute__((noinline)) static int dispatch(unsigned x, int *side) {
    int t;
    switch (x & 31) {
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7:
        switch ((x & 31) & 7) {
        case 0: return 10;
        case 1: return 11;
        case 2: return 12;
        case 3: return 13;
        case 4: return 14;
        case 5: return 15;
        case 6: return 16;
        case 7: return 17;
        }
        break;
    case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15:
        t = (int)(x & 31) - 8;
        switch (t) {
        case 0: case 1: return 20 + t;
        case 2: case 3: return 30 + t;
        case 4: case 5: return 40 + t;
        case 6: case 7: return 50 + t;
        }
        break;
    case 16: case 17: case 18: case 19:
        *side = *side + 1;
        switch ((x & 3)) {
        case 0: return 60;
        case 1: return 61;
        case 2: return 62;
        case 3: return 63;
        }
        break;
    }
    return -1;
}

int main(void) {
    int side = 0;
    for (unsigned x = 0; x < 96; x++) {
        int k = (int)(x & 31);
        int want = -1;
        if (k < 8) want = 10 + k;
        else if (k < 16) want = 20 + 10 * ((k - 8) / 2) + (k - 8);
        else if (k < 20) want = 60 + (k & 3);
        if (dispatch(x, &side) != want) return 1;
    }
    return side == 12 ? 0 : 2;
}
