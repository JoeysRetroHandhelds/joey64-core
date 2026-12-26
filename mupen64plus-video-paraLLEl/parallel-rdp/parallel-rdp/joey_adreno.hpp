// Joey64: rules by Adreno model. No Vulkan here, so joey/tests/adreno_rules_test.cpp runs them on a PC.
#pragma once
#include <ctype.h>
#include <string.h>

namespace RDP
{
// The model number in a Vulkan device name ("Adreno (TM) 613" from Qualcomm's driver, "Turnip Adreno (TM) 740" from
// Turnip): the first run of digits after "Adreno". 0 when the name has none.
static inline int joey_adreno_model(const char *name)
{
	const char *p = name ? strstr(name, "Adreno") : nullptr;
	if (!p)
		return 0;
	p += 6;
	while (*p && (*p < '0' || *p > '9'))
		p++;
	int model = 0;
	while (*p >= '0' && *p <= '9')
		model = model * 10 + (*p++ - '0');
	return model;
}

// Keep the existing 710 and 722 checks. For the 720, match the model at the first
// number (FD720 or Adreno (TM) 720), never a longer number or a later driver version.
static inline bool joey_push_wait_gpu(const char *name)
{
	if (!name)
		return false;
	if (strstr(name, "710") || strstr(name, "722"))
		return true;
	const char *model = name + strcspn(name, "0123456789");
	return strncmp(model, "720", 3) == 0 && !isalnum(static_cast<unsigned char>(model[3]));
}

// Whether the depth blend of upscaled passes reads the dither of native-resolution primitives by sample. Off on the
// Adreno 613, where it costs a fifth of the speed at 2x: the shader needs 28 registers instead of 16 and only 32 fit, so
// one thread group runs at a time instead of two. Off on the others with as few registers too: 608 and 612 (32), 605
// and 610 (48).
static inline bool joey_fine_dither_gpu(const char *name)
{
	switch (joey_adreno_model(name))
	{
	case 605:
	case 608:
	case 610:
	case 612:
	case 613:
		return false;
	default:
		return true;
	}
}
}
