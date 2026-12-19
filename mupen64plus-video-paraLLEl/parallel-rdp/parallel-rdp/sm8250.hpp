#pragma once
#include <cstring>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

namespace RDP
{
// SM8250, including the Retroid Pocket 5. Older Android images can lack ro.soc.model.
// Match the platform plus GPU in that case, never a bare "650" substring.
inline bool is_865(const char *soc, const char *platform, const char *gpu)
{
	if (!strcmp(soc, "SM8250") || !strcmp(soc, "sm8250"))
		return true;
	if (*soc && strcmp(soc, "unknown"))
		return false;
	return !strcmp(platform, "kona") && strstr(gpu, "Adreno") &&
	       (strstr(gpu, "(TM) 650") || strstr(gpu, "Adreno 650"));
}

inline bool use_sample_planes(const char *gpu)
{
#ifdef __ANDROID__
	char soc[PROP_VALUE_MAX] = {}, platform[PROP_VALUE_MAX] = {};
	__system_property_get("ro.soc.model", soc);
	__system_property_get("ro.board.platform", platform);
	return is_865(soc, platform, gpu);
#else
	(void)gpu;
	return false;
#endif
}
}
