// Joey64 texture packs on parallel-RDP: GLideNHQ (GLideN64's pack reader) wrapped for rdp.cpp. Call from one thread.
#pragma once
#include <stdint.h>
#include <vector>

// dir holds <ROM name>_HIRESTEXTURES.hts (or a GLideN64 PNG pack folder named after the ROM). romname as GLideN64's
// RSP.romname: the header name with trailing spaces removed.
bool texpack_ghq_init(const char *dir, const char *romname);
void texpack_ghq_shutdown();
// Whether the pack shows (joey64_rdp_pack): off while the game's own textures are picked with the pack still in memory.
void texpack_ghq_show(bool on);
// The pack's texture for a GLideN64 key (Rice CRC: palette CRC << 32 | texture CRC; N64 format and size), as RGBA8
// (R in the low byte). palette: GLideN64's TexFilterPalette (512 entries), used for true CI pack textures.
void texpack_ghq_fmtstats(bool on);
void texpack_ghq_fmtstats_line(char *buf, size_t len);
bool texpack_ghq_lookup(uint64_t crc, unsigned fmt, unsigned siz, const uint16_t *palette, std::vector<uint32_t> &out,
                        unsigned &width, unsigned &height);
// GLideN64's second key (TxUtil::checksum64strong: XXH3, palette part << 32 | texture part), tried when the Rice key
// isn't in the pack (_loadHiresTexture); packs dumped with GLideN64's strong CRC option are keyed by it. Any thread.
// Whether the pack's index has a replacement for this key (the keys texpack_ghq_lookup tries), without reading it.
// Safe beside a lookup on another thread once init has returned: the index isn't changed after loading.
bool texpack_ghq_has(uint64_t crc, unsigned fmt, unsigned siz);
// Whether the index has this key itself, without the palette-only and texture-only fallbacks texpack_ghq_has also
// tries (telling which of two keys a pack was dumped with). Same threading as texpack_ghq_has.
bool texpack_ghq_has_exact(uint64_t crc, unsigned fmt, unsigned siz);
uint64_t texpack_ghq_strong(const uint8_t *src, int width, int height, int size, int rowStride, const uint8_t *palette);
// Colour for fully transparent texels next to visible ones (alpha stays 0), so filtering doesn't pull a dark fringe in;
// lookup does it to every replacement, the worker to every mip level it makes. Any thread.
void texpack_ghq_bleed(std::vector<uint32_t> &px, unsigned w, unsigned h);
