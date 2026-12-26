// Joey64: joey_adreno.hpp's rules on a PC. sh adreno_rules_test.sh
#include "../../parallel-rdp/parallel-rdp/joey_adreno.hpp"
#include <stdio.h>

static int failed;

static void fine(const char *name, bool want)
{
	if (RDP::joey_fine_dither_gpu(name) == want)
		return;
	printf("FAILED: %s should be %s\n", name ? name : "(no name)", want ? "on" : "off");
	failed++;
}

static void push(const char *name, bool want)
{
	if (RDP::joey_push_wait_gpu(name) == want)
		return;
	printf("FAILED: push wait for %s should be %s\n", name ? name : "(no name)", want ? "on" : "off");
	failed++;
}

int main()
{
	static const char *const makers[] = { "Adreno (TM) %d", "Turnip Adreno (TM) %d" };
	static const int off[] = { 605, 608, 610, 612, 613 };
	static const int on[] = { 615, 616, 618, 619, 620, 621, 630, 640, 642, 643, 644, 650, 660, 663, 680, 690,
	                          702, 710, 720, 722, 725, 730, 735, 740, 750, 830, 840 };
	char name[64];
	for (const char *maker : makers)
	{
		for (int model : off)
			snprintf(name, sizeof(name), maker, model), fine(name, false);
		for (int model : on)
			snprintf(name, sizeof(name), maker, model), fine(name, true);
	}
	for (int model : on)
	{
		const bool wait = model == 710 || model == 720 || model == 722;
		for (const char *maker : makers)
			snprintf(name, sizeof(name), maker, model), push(name, wait);
		snprintf(name, sizeof(name), "FD%d", model);
		push(name, wait);
	}
	push("Turnip FD720 (Mesa)", true);
	push("FD1720", false);
	push("FD720X", false);
	push("Adreno (TM) 7200", false);
	push("Adreno (TM) 740 driver 720", false);
	push("", false);
	push(nullptr, false);
	fine("Adreno (TM) 642L", true);
	fine("Mali-G52", true);
	fine("Mali-G610", true);
	fine("PowerVR Rogue GE8300", true);
	fine("", true);
	fine(nullptr, true);
	printf(failed ? "%d failed\n" : "adreno rules: all right\n", failed);
	return failed != 0;
}
