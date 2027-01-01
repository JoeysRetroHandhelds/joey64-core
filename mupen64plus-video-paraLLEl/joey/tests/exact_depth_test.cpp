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
	assert(select(0x13b5, nullptr, false, false) == Disabled);
	assert(select(0x13b5, "Mali-G52", false, false) == Narrow);
	assert(select(0x13b5, "Mali-G52", true, false) == Disabled);
	assert(select(0x13b5, "Mali-G52", false, true) == Disabled);
	assert(select(0x13b5, "Mali-G52 MC2", false, false) == Narrow);
	assert(select(0x13b5, "Mali-G520", false, false) == Disabled);
	assert(select(0x1010, "PowerVR", false, false) == Disabled);
	assert(select(0x5143, "Turnip Adreno (TM) 610", true, false) == Wide);
	assert(select(0x5143, "Adreno 613", true, true) == Coherent);
	assert(select(0x5143, "Adreno 613", true, false) == Disabled);
	assert(select(0x5143, "Adreno 610", true, true) == Disabled);
	assert(select(0x5143, "Adreno 650", true, false) == Disabled);

	assert(select(0x13b5, "Mali-G615 MC6", false, false) == Disabled);
	assert(select(0x13b5, "Mali-G6150", false, false) == Disabled);
	assert(select(0x5143, "Turnip Adreno (TM) 735", false, false) == Disabled);
	assert(select(0x5143, "Adreno 740", false, false) == Disabled);
	assert(select(0x5143, "Adreno 830", false, false) == Disabled);
	assert(scaled(Narrow) == ScaledNarrow);
	assert(scaled(Wide) == ScaledWide && scaled(Coherent) == ScaledCoherent);
	assert(allowed(ScaledWide, 3) && !allowed(ScaledCoherent, 3));
	assert(allowed(ScaledCoherent, 6) && !allowed(ScaledCoherent, Count));
	assert(scaled(Disabled) == Disabled);
	for (unsigned s = 0; s < 9; s++)
	{
		assert(select_scaled(0x13b5, "Mali-G615 MC6", s) == (s >= 4 ? ScaledMerged : Disabled));
		assert(select_scaled(0x5143, "Turnip Adreno (TM) 740", s) == (s >= 2 ? ScaledNo8 : Disabled));
		assert(select_scaled(0x5143, "Adreno (TM) 830", s) == (s >= 2 ? ScaledNo8 : Disabled));
		assert(select_scaled(0x5143, "Turnip Adreno (TM) 650", s) == (s >= 2 ? ScaledPlanes : Disabled));
		assert(select_scaled(0x5143, "Turnip Adreno (TM) 722", s) == (s == 4 ? ScaledTight : Disabled));
	}
	assert(select_scaled(0x13b5, "Mali-G6150", 4) == Disabled && select_scaled(0x13b5, "Mali-G52", 4) == Disabled);
	assert(select_scaled(0x5143, "Adreno 735", 4) == Disabled && select_scaled(0x1010, "Adreno 740", 4) == Disabled);
	assert(select_scaled(0x5143, nullptr, 4) == Disabled);
	assert(!merges(ScaledNarrow) && !merges(ScaledWide) && merges(ScaledCoherent) && merges(ScaledPlanes));

	assert(select_scaled(0x1010, "Turnip Adreno (TM) 722", 4) == Disabled);
	assert(select_scaled(0x5143, "Adreno 750", 4) == Disabled);
	assert(merges(ScaledTight));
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
		list.seal(ScaledTight);
		assert(list.valid(ScaledTight) == (i < TightCount));
		assert(!list.valid(ScaledNo8));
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
