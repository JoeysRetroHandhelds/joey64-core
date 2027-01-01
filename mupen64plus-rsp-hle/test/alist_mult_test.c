/* From mupen64plus-rsp-hle:
 * gcc -std=c99 -O2 -flto -fwhole-program test/alist_mult_test.c src/alist.c -o alist_mult_test
 */
#include <assert.h>
#include <limits.h>
#include "../src/alist_nead.c"

static int16_t saturate(int32_t x)
{
    if (x > INT16_MAX) return INT16_MAX;
    if (x < INT16_MIN) return INT16_MIN;
    return (int16_t)x;
}

static void check(int table, uint32_t w1, uint32_t w2, unsigned start, unsigned bytes, unsigned coefficients)
{
    struct hle_t actual = {0}, expected;
    for (unsigned i = 0; i < sizeof(actual.alist_buffer); ++i)
        actual.alist_buffer[i] = (uint8_t)(i * 43 + i / 7);
    memcpy(&expected, &actual, sizeof(actual));
    for (unsigned i = 0; i < bytes / 2; ++i) {
        uint8_t *ptr = expected.alist_buffer + start + 2 * i;
        int16_t sample;
        memcpy(&sample, ptr, 2);
        if (table) {
            int16_t factor;
            unsigned addr = coefficients + 2 * (i % 32);
            for (unsigned j = 0; j < 2; ++j)
                ((uint8_t *)&factor)[j] = expected.alist_buffer[(addr + j) % 4096];
            sample = saturate(sample * factor);
        } else {
            sample = saturate((sample * ((int)(w1 >> 16) & 255)) >> 4);
        }
        memcpy(ptr, &sample, 2);
    }
    if (table)
        MULT_TABLE(&actual, w1, w2);
    else
        HILOGAIN(&actual, w1, w2);
    assert(memcmp(&expected, &actual, sizeof(actual)) == 0);
}

int main(void)
{
    /* Normal blocks, including zero counts, gain saturation and a repeating table. */
    for (unsigned gain = 0; gain <= 255; ++gain) {
        for (unsigned n = 0; n < 16; ++n) {
            unsigned bytes = 32 * (n + 1);
            check(0, (gain << 16) | (bytes - 7), 0x02400000, 0x240, bytes, 0);
            check(1, (gain << 16) | (2 * bytes - 3), 0x02400800, 0x240, 2 * bytes, 0x800 + gain);
        }
    }
    check(0, 0x00200000, 0x00400000, 64, 32, 0);
    check(1, 0, 0x01000200, 256, 64, 512);
    check(0, 0x0020f001, 0xa0100000, 16, 32, 0);
    check(0, 0x00800fff, 0x0ff90000, 4089, 6, 0);
    check(0, 0x00400001, 0xffff0000, 4095, 0, 0);
    check(1, 0x00020040, 0xe010fffd, 16, 64, 4095);
    check(1, 0x0002ffff, 0xfffef000, 4094, 2, 2);
    check(1, 0x000000c0, 0x02000200, 512, 192, 512);
    return 0;
}
