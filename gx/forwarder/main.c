/*
 * NX2: a website's own tile in hbmenu.
 *
 * OunceWEB writes a copy of this program for each site added from its menu
 * (Home, "Add to hbmenu"): the copy's name and icon are the site's, and the
 * site is in nx2_site below, after its marker. The copy starts OunceWEB with
 * it (--site, gx/launcher/main.c), which opens the browser on that page.
 * Started as built, with no site in it, it says so.
 *
 * nx2_site: "NX2SITE1" then "<flags>\t<url>", zero-ended; the flags are
 * letters (F full screen, R portrait, T YouTube's TV version) or "-". See gx/nx2_forwarder.c.
 */
#include <switch.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define MARKER "NX2SITE1"
#define SITE_ROOM 2048

#ifdef __SWITCH2__
#define OUNCEWEB "sdmc:/switch/ounceweb/ounceweb.nro"
#else
#define OUNCEWEB "sdmc:/switch/ounceweb/ounceweb-switch1.nro"
#endif

/* Read through a volatile pointer: the compiler must not take it for the
 * marker alone, which is all it holds as built. */
__attribute__((used, aligned(16))) const char nx2_site[SITE_ROOM] = MARKER;

static void say(const char *what)
{
	PadState pad;

	consoleInit(NULL);
	padConfigureInput(8, HidNpadStyleSet_NpadStandard);
	padInitializeAny(&pad);
	printf("\n  %s\n\n  Press + to go back.\n", what);
	while (appletMainLoop()) {
		padUpdate(&pad);
		if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
			break;
		consoleUpdate(NULL);
	}
	consoleExit(NULL);
}

int main(int argc, char **argv)
{
	static char site[SITE_ROOM], args[SITE_ROOM + 256];
	const volatile char *p = nx2_site;
	char *tab;

	for (int i = 0; i < SITE_ROOM - 1; i++)
		site[i] = p[i];
	if (strncmp(site, MARKER, 8) || !site[8] || !(tab = strchr(site + 8, '\t'))) {
		say("This is OunceWEB's tile for a website, with no website in it yet.\n"
		    "  Add one from OunceWEB: + menu, Home, Add to hbmenu.");
		return 0;
	}
	*tab = 0;
	if (access(OUNCEWEB, F_OK)) {
		say("OunceWEB is not on the SD card (" OUNCEWEB ").");
		return 0;
	}
	/* hbmenu's way of starting a program after this one. */
	snprintf(args, sizeof(args), "%s --site %s %s", OUNCEWEB, site + 8, tab + 1);
	if (R_FAILED(envSetNextLoad(OUNCEWEB, args)))
		say("The Homebrew loader would not start OunceWEB.");
	return 0;
}
