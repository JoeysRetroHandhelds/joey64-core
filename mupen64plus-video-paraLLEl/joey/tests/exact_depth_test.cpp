#include "../../parallel-rdp/parallel-rdp/exact_depth.hpp"
#include <cassert>

using namespace RDP::ExactDepth;

static bool accepts(List list, size_t length, bool extra, Variant variant)
{
	FILE *file = tmpfile();
	assert(file);
	assert(fwrite(&list, 1, length, file) == length);
	if (extra)
		fputc(0, file);
	rewind(file);
	List result = {};
	bool ok = result.read(file, variant);
	fclose(file);
	if (!ok)
		assert(!result.bits[0] && !result.bits[1] && !result.bits[2]);
	return ok;
}

int main()
{
	const unsigned char normal[] = "NWO", tennis[] = "NM8", conker[] = "NFU", kong[] = "NDO";
	assert(select(0x13b5, "Mali-G52", normal, false, false) == Narrow);
	assert(select(0x13b5, "Mali-G52 MC2", normal, false, false) == Narrow);
	assert(select(0x13b5, "Mali-G520", normal, false, false) == Disabled);
	assert(select(0x13b5, "Mali-G52", tennis, false, false) == Disabled);
	assert(select(0x13b5, "Mali-G52", conker, false, false) == Disabled);
	assert(select(0x13b5, "Mali-G52", kong, false, false) == Disabled);
	assert(select(0x1010, "PowerVR", normal, false, false) == Disabled);
	assert(select(0x5143, "Turnip Adreno (TM) 610", normal, true, false) == Wide);
	assert(select(0x5143, "Adreno 613", tennis, true, true) == Coherent);
	assert(select(0x5143, "Adreno 613", kong, true, true) == Disabled);
	assert(select(0x5143, "Adreno 613", normal, true, false) == Disabled);
	assert(select(0x5143, "Adreno 610", normal, true, true) == Disabled);
	assert(select(0x5143, "Adreno 650", normal, true, false) == Disabled);

	List list = {};
	list.bits[0] = 1;
	list.bits[2] = 1u << 15;
	list.seal(Coherent);
	assert(accepts(list, sizeof(list), false, Coherent));
	assert(!accepts(list, sizeof(list), false, Wide));
	assert(!accepts(list, sizeof(list), true, Coherent));
	for (size_t n = 0; n < sizeof(list); n++)
	{
		assert(!accepts(list, n, false, Coherent));
		List damaged = list;
		reinterpret_cast<unsigned char *>(&damaged)[n] ^= 1;
		assert(!accepts(damaged, sizeof(list), false, Coherent));
	}
	list.version--;
	assert(!list.valid(Coherent));
	for (unsigned i = 0; i < 96; i++)
	{
		list = {};
		list.bits[i / 32] |= 1u << (i % 32);
		list.seal(Coherent);
		assert(list.valid(Coherent) == (i < 80 && i != 6 && i != 11 && i != 13 && i != 63 && i != 69));
		list.seal(Wide);
		assert(list.valid(Wide) == (i < 80));
	}

	Key key = {};
	uint32_t blend[4] = { 1, 2, 3, 4 };
	key.add(0, 0, 10, blend);
	key.add(1, 1, 255, nullptr);
	assert(key.count == 2 && key.mask == 1024 && key.modes == 3 && key.words[43] == 4);
	key.add(2, 0, 11, blend);
	assert(key.modes == ~0u);
	key.add(0, 2, 0, nullptr);
	assert(key.count == 1 && !key.mask && !key.words[43] && key.modes == 4);
	key.add(2, 0, 1, blend);
	assert(key.modes == ~0u);
}
