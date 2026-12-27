/* SRAM sizes: a 256 Kbit cart mirrors every 32 KB whatever the game does; only a ROM known to need it gets 128 KB. */
#include "device/cart/sram.c"
#include <stdio.h>
#include <stdlib.h>

static uint8_t mem[0x28000], ram[0x20000];
static int bad;
static uint8_t* data_(const void* s) { (void)s; return mem; }
static size_t size_(const void* s) { (void)s; return SRAM_SIZE; }
static size_t from_, len_;
static int saves_;
static void save_(void* s, size_t a, size_t n) { (void)s; from_ = a; len_ = n; ++saves_; }
static const struct storage_backend_interface ops = { data_, size_, save_ };
static struct rdram rd;
static struct sram sr;
#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); bad = 1; } } while (0)

static void start(int keep, int large)
{
    if (!keep) memset(mem, 0xff, sizeof mem);
    rd.dram = (uint32_t*)ram; rd.dram_size = sizeof ram; saves_ = 0;
    memset(&sr, 0x5a, sizeof sr); init_sram(&sr, NULL, &ops, &rd); CHECK(!sr.large);
    sr.large = large;
}
static void fill(uint8_t x) { for (size_t i = 0; i < sizeof ram; ++i) ram[i] = (uint8_t)(i * 7 + (i >> 8) + x); }
static int all(const uint8_t* p, size_t n, uint8_t v) { for (size_t i = 0; i < n; ++i) if (p[i] != v) return 0; return 1; }
static int above(void) { return all(mem + SRAM_SIZE, sizeof mem - SRAM_SIZE, 0xff); }

int main(void)
{
    static uint8_t want[0x20000], low[0x8000];
    uint32_t v = 0;

    /* 256 Kbit: 32 KB written, then loaded from 0x20 on: wraps at the end (WrestleMania 2000 loads like this) */
    start(0, 0); fill(1);
    sram_dma_read(&sr, ram, 0, 0x08000000, 0x8000); CHECK(from_ == 0 && len_ == 0x8000);
    memcpy(want, ram, 0x8000); memset(ram, 0, sizeof ram);
    sram_dma_write(&sr, ram, 0, 0x08000020, 0x8000);
    for (uint32_t i = 0; i < 0x8000; ++i) if (ram[i ^ S8] != want[((i + 0x20) & 0x7fff) ^ S8]) { CHECK(!"wrap"); break; }
    CHECK(above());

    /* 256 Kbit: a mirror probe, by word and by DMA, sees the first 32 KB, and so does everything after it */
    start(0, 0); memset(mem, 0x11, SRAM_SIZE);
    read_sram(&sr, 0x08008000, &v); CHECK(v == 0x11111111);
    memset(ram, 0, 64); sram_dma_write(&sr, ram, 0, 0x08008000, 32); CHECK(all(ram, 32, 0x11));
    memset(ram, 0, 64); sram_dma_write(&sr, ram, 0, 0x08007ff0, 32); CHECK(all(ram, 32, 0x11));
    memset(ram, 0, sizeof ram); sram_dma_write(&sr, ram, 0, 0x08000000, 0xfc10); CHECK(all(ram, 0xfc10, 0x11));
    CHECK(saves_ == 0 && above());

    /* 256 Kbit: a write across the line wraps to the start, never into what lies behind it in the save file */
    memset(ram, 0x22, 64); sram_dma_read(&sr, ram, 0, 0x08007ff0, 32);
    CHECK(all(mem, 16, 0x22) && all(mem + 16, 0x7fe0, 0x11) && all(mem + 0x7ff0, 16, 0x22) && above());
    CHECK(from_ == 0 && len_ == SRAM_SIZE);
    write_sram(&sr, 0x08008004, 0x33333333, ~0u); CHECK(all(mem + 4, 4, 0x33) && above());

    /* a transfer clipped to nothing changes nothing */
    memcpy(low, mem, sizeof low); saves_ = 0;
    sram_dma_read(&sr, ram, sizeof ram, 0x08008000, 0x10000); sram_dma_write(&sr, ram, sizeof ram, 0x08008000, 0x10000);
    CHECK(saves_ == 0 && !sr.large && !memcmp(low, mem, sizeof low) && above());

    /* a state loaded after a fresh start: the same access gives the same answer before and after it */
    start(1, 0); read_sram(&sr, 0x08008004, &v); CHECK(v == 0x33333333); CHECK(!memcmp(low, mem, sizeof low));

    /* the large one: 0xfc10 bytes from 0x20, read back after a new start, a short access above 32 KB first */
    start(0, 1); fill(2); memcpy(want, ram, 0xfc10);
    sram_dma_read(&sr, ram, 0, 0x08000020, 0xfc10); CHECK(from_ == 0x20 && len_ == 0xfc10);
    start(1, 1); memset(ram, 0, sizeof ram);
    sram_dma_write(&sr, ram, 0, 0x08000020, 0xe510); CHECK(!memcmp(ram, want, 0xe510));
    start(1, 1); fill(3); memcpy(low, mem, sizeof low);
    sram_dma_read(&sr, ram, 0, 0x0800e530, 0x80);
    CHECK(!memcmp(low, mem, sizeof low)); CHECK(!memcmp(mem + 0xe530, ram, 0x80));

    /* single words, and nothing past 128 KB */
    write_sram(&sr, 0x0800f000, 0x12345678, ~0u); read_sram(&sr, 0x0800f000, &v); CHECK(v == 0x12345678);
    memset(mem + 0x20000, 0x5a, 0x8000); sram_dma_read(&sr, ram, 0, 0x0801fff0, 0x100);
    CHECK(all(mem + 0x20000, 0x8000, 0x5a));

    puts(bad ? "FAILED" : "sram sizes ok");
    return bad;
}
