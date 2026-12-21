/*
 * overlay - the panel + opens over the browser: full screen, the way the
 * pad is used, the keyboard, quitting. See overlay.c.
 */
#ifndef GX_OVERLAY_H
#define GX_OVERLAY_H

#include <stdint.h>

/* What the user chose. */
enum {
	OVERLAY_NONE,
	OVERLAY_CLOSE,         /* the panel goes away, nothing else */
	OVERLAY_FULL_SCREEN,   /* full screen on or off */
	OVERLAY_ORIENTATION,   /* landscape or portrait, the other way */
	OVERLAY_KEYBOARD,      /* text to type into the page */
	OVERLAY_COPY,          /* what is selected, to the clipboard (Ctrl+C) */
	OVERLAY_PASTE,         /* the clipboard, where the text cursor is (Ctrl+V) */
	OVERLAY_QUIT,
	OVERLAY_LAUNCHER,      /* quit, and the launcher again */
	OVERLAY_PICKED,       /* a file was chosen in the file picker: overlay_picked() */
	OVERLAY_DOWNLOAD_YES, /* "Download this file?": yes */
	OVERLAY_DOWNLOAD_NO,  /* and no */
	/* NX2: the keyboard and Home; the overlay stays open after the first
	 * two. */
	OVERLAY_TYPE,         /* text to type now: overlay_typed() */
	OVERLAY_PRESS,        /* a key to press now, by Linux's number: overlay_key() */
	OVERLAY_ADDRESS,      /* to the address bar (the keyboard is open) */
	OVERLAY_GO,           /* to a page: overlay_url() */
	/* NX2: a website's tile for hbmenu (Home, "Add to hbmenu"). */
	OVERLAY_SITE_ASK,     /* the page's address, name and icon wanted: cdp_site_ask() */
	OVERLAY_SITE_ADD,     /* write the tile: overlay_site_name(), overlay_site_full() */
};

/* NX2: the keyboard, which types into the page as its keys are pressed, and
 * Home (the launcher's home screen, in the browser). */
void overlay_keyboard_open(void);
int overlay_keyboard_is_open(void);
const char *overlay_typed(void);
int overlay_key(void);
void overlay_home_open(void);
const char *overlay_url(void);
/* NX2: the card for a website's tile in hbmenu. Opened by Home (while the
 * page is asked, "Making..."), then given what the page said (icon: 256 x
 * 256, RGBA bytes, or NULL), then what came of writing it. */
void overlay_site_ready(const char *name, const char *url, const uint8_t *icon);
void overlay_site_result(int ok, const char *message);
const char *overlay_site_name(void);
const char *overlay_site_colour(void);   /* the theme's, for an icon: CSS */
/* NX2: the download ring in the page's top right corner: shown or not, the
 * downloads' progress (0..1000, -1 if not known) and the tick when they are
 * done. Returns 1 if the picture changed (to be shown). */
int overlay_download_badge(int shown, int permille, int ticked);
int overlay_site_full(void);
int overlay_site_tv(void);   /* YouTube's TV version */
/* Whether a finger put down there is the overlay's (the keyboard leaves the
 * rest of the screen to the page). */
int overlay_takes_touch(int x, int y);
/* The Settings page's speeds: 1 as they were. */
float overlay_pointer_speed(void);
float overlay_scroll_speed(void);
/* NX2: whether ad and tracker sites are blocked (Settings). */
int overlay_adblock(void);
/* NX2: the SD folder new downloads are saved in ("/switch/ounceweb/Downloads"). */
const char *overlay_save_dir(void);

/* nx2dl (downloads.c): the list of downloads, which the panel opens too, and
 * the question asked before each one. overlay_tick() keeps the list moving
 * while it is open; call it as often as the pad is read. */
void overlay_downloads_open(void);
void overlay_confirm_open(const char *name, const char *from);
void overlay_tick(void);
/* NX2: the first-start tour, unless it was seen (overlay.c). */
void overlay_tutorial_start(void);

/* The file picker, for a page that asks for a file: the SD card's folders
 * and files. Open, overlay_is_open() is 1 and overlay_pad() and
 * overlay_touch() are its; the file chosen is a path of the card
 * ("sdmc:/..."). */
void overlay_picker_open(void);
const char *overlay_picked(void);

/* Called from the thread that reads the pad. full_screen: whether the window
 * fills the screen now. */
void overlay_open(int full_screen);
void overlay_close(void);
int overlay_is_open(void);
/* Buttons just pressed (libnx's HidNpadButton_*), or a finger put down at
 * (x, y): what they chose. */
int overlay_pad(uint64_t down);
int overlay_touch(int x, int y);
/* The window filled the screen or stopped: drawn again if it changed. */
void overlay_full_screen(int full_screen);
/* What the pad is for the page, chosen in the panel. */
enum {
	OVERLAY_BROWSER,      /* touch, and the pad to move between links */
	OVERLAY_KEYBOARD_MOUSE, /* a keyboard and a mouse, by the bindings */
	OVERLAY_CONTROLLER,   /* a game controller (the Gamepad API) */
};
int overlay_mode(void);
void overlay_set_mode(int mode);
/* The keyboard and mouse mode's bindings, to show them: a key per input of
 * keys.h (GX_INPUTS of them). */
void overlay_bindings(const int *keys);

/* The mouse pointer's picture (an arrow, its tip at the top left corner). */
const uint32_t *overlay_cursor(int *width, int *height);

/* For glwin.c (struct glwin_host): the picture, while the panel is open. */
const uint32_t *overlay_picture(int *x, int *y, int *width, int *height, unsigned *serial);

#endif
