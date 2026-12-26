// smart_words.h: which bytes an RDRAM access shares with a drawing. RDRAM is kept in word-swapped 32-bit words, so a drawing
// that ends inside a word (an odd count of 16-bit pixels) has its last pixel in the word's other half: the access's range is
// taken out to whole words before it is compared with the drawing's.
#ifndef JOEY64_SMART_WORDS_H
#define JOEY64_SMART_WORDS_H
#include <stdint.h>

namespace RDP
{
static inline uint32_t smart_word_start(uint32_t offset) { return offset & ~UINT32_C(3); }
static inline uint32_t smart_word_end(uint32_t end) { return (end + 3) & ~UINT32_C(3); }
}
#endif
