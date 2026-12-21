/*
 * overlay - the panel + opens over the browser.
 *
 * Drawn by the processor, with the console's system font (FreeType), into a
 * picture the size of the screen: the page dimmed, and a panel in the middle
 * with what can be done. glwin.c lays that picture over the windows each time
 * it draws the screen, and the page is made to draw itself at every frame
 * while the panel is open (cdp_repaint()), or a page that does not change
 * would never show it.
 *
 * Everything here but overlay_picture() runs on the thread that reads the pad
 * (wl.c's). The picture is drawn into one of two buffers and then handed
 * over, so that the thread that draws the screen does not take one half
 * drawn.
 */
#include <switch.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include "overlay.h"
#include "downloads.h"
#include "keys.h"
#include "wl.h"
#include "version.h"

/* The screen as the page has it, in the window's units: landscape or
 * portrait (wl.h). Everything is laid out in those units and drawn at the
 * screen's own size, wl_scale pixels to the unit (1920 x 1080 on a TV and
 * on the Switch 2): the shapes and the text at that size, sharp, rather than
 * a picture of 1280 x 720 made larger. The buffers hold the largest. */
#define W wl_width
#define H wl_height
#define MAX_SCALE 1.5f
#define PIXELS ((int)(WL_SCREEN_WIDTH * MAX_SCALE) * (int)(WL_SCREEN_HEIGHT * MAX_SCALE))

/* RGBA in memory, R first; colours multiplied by their opacity. */
#define RGB(r, g, b) (0xFF000000u | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))

/* ---------- themes (NX2) ---------- */

#include "nx2_theme.h"
#include "nx2_logo.h"

/* The colours everything here is drawn in: the theme's. */
static uint32_t SURFACE, SURFACE_HI, BUTTON, TEXT, TEXT_DIM, ACCENT, ACCENT_DARK, LINE;
static int theme, launcher_at_start, settings_read;
/* Settings (the menu's Settings page): the pointer's and the scroll's speed,
 * 1 to 10 (5 as it was), and whether the keyboard opens at the top. */
static int pointer_level = 5, scroll_level = 5, keyboard_top;
/* And whether ad and tracker sites are blocked (host_nx.c, NX2_BLOCKED). */
static int adblock = 1;
/* NX2: where downloads are saved, an SD path; the download question can change it. */
static char save_dir[512] = "/switch/ounceweb/Downloads";

static uint32_t mix(uint32_t a, uint32_t b, int t)
{
	uint32_t out = 0xFF000000u;

	for (int s = 0; s < 24; s += 8)
		out |= ((((a >> s) & 0xFF) * (255 - t) + ((b >> s) & 0xFF) * t) / 255) << s;
	return out;
}

static void apply_theme(int i)
{
	const struct theme *t = &themes[i >= 0 && i < THEMES ? i : 0];

	SURFACE = t->bg;
	SURFACE_HI = t->hi;
	BUTTON = t->button;
	TEXT = t->text;
	TEXT_DIM = t->dim;
	ACCENT = t->accent;
	ACCENT_DARK = t->on_accent;
	LINE = mix(t->bg, t->text, 28);
}

/* The theme, and whether the launcher comes first: shared with the launcher
 * (launcher/main.c reads launcher=). */

static void settings_load(void)
{
	if (settings_read)
		return;
	settings_read = 1;
	nx2_settings_read(&theme, &launcher_at_start);
	{
		FILE *f = fopen(NX2_SETTINGS, "r");
		char l[600];

		while (f && fgets(l, sizeof(l), f)) {
			l[strcspn(l, "\r\n")] = 0;
			if (!strncmp(l, "pointer=", 8))
				pointer_level = atoi(l + 8);
			else if (!strncmp(l, "scroll=", 7))
				scroll_level = atoi(l + 7);
			else if (!strncmp(l, "keyboard_top=", 13))
				keyboard_top = atoi(l + 13) != 0;
			else if (!strncmp(l, "adblock=", 8))
				adblock = atoi(l + 8) != 0;
			else if (!strncmp(l, "save_dir=/", 10))
				snprintf(save_dir, sizeof(save_dir), "%s", l + 9);
		}
		if (f)
			fclose(f);
	}
	if (pointer_level < 1 || pointer_level > 10)
		pointer_level = 5;
	if (scroll_level < 1 || scroll_level > 10)
		scroll_level = 5;
	apply_theme(theme);
}

float overlay_pointer_speed(void)
{
	settings_load();
	return pointer_level / 5.0f;
}

const char *overlay_save_dir(void)
{
	settings_load();
	return save_dir;
}

int overlay_adblock(void)
{
	settings_load();
	return adblock;
}

float overlay_scroll_speed(void)
{
	settings_load();
	return scroll_level / 5.0f;
}

static void settings_save(void)
{
	FILE *f;

	mkdir("sdmc:/switch", 0777);
	mkdir("sdmc:/switch/ounceweb", 0777);
	if ((f = fopen(NX2_SETTINGS, "w"))) {
		fprintf(f, "theme=%d\nlauncher=%d\npointer=%d\nscroll=%d\nkeyboard_top=%d\nadblock=%d\nsave_dir=%s\n",
			theme, launcher_at_start, pointer_level, scroll_level, keyboard_top, adblock, save_dir);
		fclose(f);
	}
}

/* Where touches go: what was drawn there, the last on top. */
struct spot {
	int x, y, w, h, id;
};
#define SPOTS 96
static struct spot spots[SPOTS];
static int spot_count;

static void spot(int x, int y, int w, int h, int id)
{
	if (spot_count < SPOTS)
		spots[spot_count++] = (struct spot){ x, y, w, h, id };
}

static int spot_at(int x, int y)
{
	for (int i = spot_count - 1; i >= 0; i--)
		if (x >= spots[i].x && y >= spots[i].y && x < spots[i].x + spots[i].w && y < spots[i].y + spots[i].h)
			return spots[i].id;
	return -1;
}

static uint32_t *buffers[2], *pixels;
static uint32_t dim = 0x99000000u;   /* the page under the picture: black at 60% */
static int buffer_w[2], buffer_h[2];   /* each one's picture, in pixels */
static uint32_t *shown;            /* what overlay_picture() hands out; NULL when closed */
static unsigned serial;

/* The picture being drawn: pixels to the unit, and its size in pixels. */
static float scale = 1;
static int pw, ph;

/* ---------- drawing ---------- */

/* Starts a picture in the buffer not shown, at the screen's scale, the page
 * under it dimmed: black at 60%. */
static void begin_picture(void)
{
	int b = shown == buffers[0];

	settings_load();

	scale = wl_scale < 1 ? 1 : wl_scale > MAX_SCALE ? MAX_SCALE : wl_scale;
	pw = (int)(W * scale + 0.5f);
	ph = (int)(H * scale + 0.5f);
	pixels = buffers[b];
	buffer_w[b] = pw;
	buffer_h[b] = ph;
	for (int i = 0; i < pw * ph; i++)
		pixels[i] = dim;
	spot_count = 0;
}

/* A pixel of the picture. */
static inline void blend_px(int x, int y, uint32_t c, int a)
{
	uint32_t d, out = 0;

	if (x < 0 || y < 0 || x >= pw || y >= ph || a <= 0)
		return;
	if (a >= 255) {
		pixels[y * pw + x] = c;
		return;
	}
	d = pixels[y * pw + x];
	for (int s = 0; s < 32; s += 8)
		out |= ((((c >> s) & 0xFF) * a + ((d >> s) & 0xFF) * (255 - a)) / 255) << s;
	pixels[y * pw + x] = out;
}

/* In pixels, a length in units. */
static inline int px(int v)
{
	return (int)(v * scale + 0.5f);
}

static void rrect(int x, int y, int w, int h, int r, uint32_t c)
{
	/* In units; the pixels it covers, its corners as much larger. */
	w = px(x + w) - px(x);
	h = px(y + h) - px(y);
	x = px(x);
	y = px(y);
	r = px(r);
	if (r * 2 > h)
		r = h / 2;
	if (r * 2 > w)
		r = w / 2;
	for (int j = 0; j < h; j++)
		for (int i = 0; i < w; i++) {
			int dx = i < r ? r - i : i >= w - r ? i - (w - r - 1) : 0;
			int dy = j < r ? r - j : j >= h - r ? j - (h - r - 1) : 0;
			int a = 255;

			if (dx && dy) {
				float d = sqrtf((dx - 0.5f) * (dx - 0.5f) + (dy - 0.5f) * (dy - 0.5f));

				if (d > r)
					continue;
				if (d > r - 1)
					a = (int)((r - d) * 255);
			}
			blend_px(x + i, y + j, c, a);
		}
}

/* In units; drawn in pixels. */
static void circle(float cx, float cy, float r, uint32_t c)
{
	cx *= scale;
	cy *= scale;
	r *= scale;
	for (int y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
		for (int x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++) {
			float d = sqrtf((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));

			if (d < r + 0.5f)
				blend_px(x, y, c, d < r - 0.5f ? 255 : (int)((r + 0.5f - d) * 255));
		}
}

/* Filled; in units. */
static void ellipse(float cx, float cy, float rx, float ry, uint32_t c)
{
	cx *= scale;
	cy *= scale;
	rx *= scale;
	ry *= scale;
	for (int y = (int)(cy - ry - 1); y <= (int)(cy + ry + 1); y++)
		for (int x = (int)(cx - rx - 1); x <= (int)(cx + rx + 1); x++) {
			float dx = (x + 0.5f - cx) / rx, dy = (y + 0.5f - cy) / ry;
			float d = (sqrtf(dx * dx + dy * dy) - 1) * (rx < ry ? rx : ry);

			if (d < 0.5f)
				blend_px(x, y, c, d < -0.5f ? 255 : (int)((0.5f - d) * 255));
		}
}

/* ---------- text ---------- */

static FT_Library ft;
static FT_Face face;
static int have_font = -1;   /* not tried yet */

struct glyph {
	int size;
	uint32_t cp;
	int w, h, left, top, adv;
	unsigned char *bits;
};
#define GLYPHS 512
static struct glyph glyphs[GLYPHS];

static int font(void)
{
	PlFontData data;

	if (have_font < 0)
		have_font = R_SUCCEEDED(plInitialize(PlServiceType_User)) &&
			    R_SUCCEEDED(plGetSharedFontByType(&data, PlSharedFontType_Standard)) &&
			    !FT_Init_FreeType(&ft) && !FT_New_Memory_Face(ft, data.address, data.size, 0, &face);
	return have_font;
}

static struct glyph *glyph(uint32_t cp, int size)
{
	unsigned h = (cp * 31 + size * 131) % GLYPHS;

	if (!font())
		return NULL;
	for (int i = 0; i < GLYPHS; i++, h = (h + 1) % GLYPHS) {
		struct glyph *g = &glyphs[h];

		if (g->size == size && g->cp == cp)
			return g;
		if (!g->size) {
			FT_Set_Pixel_Sizes(face, 0, size);
			if (FT_Load_Char(face, cp, FT_LOAD_RENDER))
				return NULL;
			g->bits = malloc(face->glyph->bitmap.width * face->glyph->bitmap.rows + 1);
			if (!g->bits)
				return NULL;
			g->size = size;
			g->cp = cp;
			g->w = face->glyph->bitmap.width;
			g->h = face->glyph->bitmap.rows;
			g->left = face->glyph->bitmap_left;
			g->top = face->glyph->bitmap_top;
			g->adv = face->glyph->advance.x >> 6;
			for (int y = 0; y < g->h; y++)
				memcpy(g->bits + y * g->w, face->glyph->bitmap.buffer + y * face->glyph->bitmap.pitch,
				       g->w);
			return g;
		}
	}
	return NULL;
}

/* The next character of UTF-8 (file names have any). */
static uint32_t next_cp(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	uint32_t cp = *p++;

	if (cp >= 0xF0 && p[0] && p[1] && p[2]) {
		cp = ((cp & 7) << 18) | ((p[0] & 63) << 12) | ((p[1] & 63) << 6) | (p[2] & 63);
		p += 3;
	} else if (cp >= 0xE0 && p[0] && p[1]) {
		cp = ((cp & 15) << 12) | ((p[0] & 63) << 6) | (p[1] & 63);
		p += 2;
	} else if (cp >= 0xC0 && p[0]) {
		cp = ((cp & 31) << 6) | (p[0] & 63);
		p++;
	}
	*s = (const char *)p;
	return cp;
}

/* In pixels, the text made at size in units. */
static int text_width_px(const char *s, int size)
{
	int w = 0;

	size = px(size);
	while (*s) {
		struct glyph *g = glyph(next_cp(&s), size);

		if (g)
			w += g->adv;
	}
	return w;
}

/* In units. */
static int text_width(const char *s, int size)
{
	return (int)(text_width_px(s, size) / scale + 0.99f);
}

enum { LEFT, CENTER, RIGHT };

/* y is the baseline; in units, the text made in pixels at its size. */
static void text(int x, int y, int size, uint32_t c, int align, const char *s)
{
	int w = align != LEFT ? text_width_px(s, size) : 0;

	x = px(x);
	y = px(y);
	size = px(size);
	if (align != LEFT)
		x -= align == CENTER ? w / 2 : w;
	while (*s) {
		struct glyph *g = glyph(next_cp(&s), size);

		if (!g)
			continue;
		for (int j = 0; j < g->h; j++)
			for (int i = 0; i < g->w; i++)
				blend_px(x + g->left + i, y - g->top + j, c, g->bits[j * g->w + i]);
		x += g->adv;
	}
}

/* ---------- the panel ---------- */

enum { R_HOME, R_FULL_SCREEN, R_SCREEN, R_CONTROLS, R_KEYBOARD, R_CLIPBOARD, R_DOWNLOADS, R_THEMES, R_SETTINGS, R_QUIT, ROWS };

/* A sheet down the right side of the screen (all of its width in portrait),
 * the page to its left. */
#define SHEET_W (W < 900 ? W : 520)
#define SHEET_X (W - SHEET_W)
#define HEAD_H 104
#define ROW_H 54
#define FOOT_H 60

static int open_now, focus, full_screen, mode;
static int clip_focus;   /* the Clipboard row's button: 0 Copy, 1 Paste */
/* NX2: the last row has one button, Quit to hbmenu. The program cannot hand
 * the loader back its process (Chromium's threads cannot be stopped), so it
 * restarts the title hbmenu came from, and kaiHEN opens hbmenu in its place
 * when R is held as it starts. So the button asks for R first, and goes when
 * R goes down (quit_wait), and the person keeps holding it. On the Switch 1
 * the button goes back to the launcher. */
static int quit_wait;
#ifdef __SWITCH2__
#define QUIT_BUTTON "Quit to hbmenu"
#define LEAVE_TEXT "Close OunceWEB"
#else
#define QUIT_BUTTON "Launcher"
#define LEAVE_TEXT "Back to the launcher"
#endif
static int bindings[GX_INPUTS];
/* NX2's first-start tour (see "the tour" below): 0 none, 1 "Press + for
 * menu", 2 the steps. */
static int tut, tut_step;
static int themes_open, theme_focus, settings_open, settings_focus, home_open, kb_open;
void overlay_keyboard_open(void);
void overlay_home_open(void);
static void draw_settings(void);

static const char *const controller_help[] = {
	"Pages see the pad as a game controller, Xbox style:",
	"B, A, Y and X are its A, B, X and Y.",
	"Hold + to open this menu (a short press is Start).",
};
#define CONTROLLER_LINES 3
/* The key and mouse help: the right stick first, then what can be bound. */
#define HELP_ITEMS (GX_INPUTS + 1)

static int row_y(int i)
{
	return HEAD_H + 8 + i * ROW_H;
}

/* A line, as a row of dots r thick. */
static void line(float x0, float y0, float x1, float y1, float r, uint32_t c)
{
	int n = (int)((fabsf(x1 - x0) + fabsf(y1 - y0)) / (r > 1 ? r : 1)) + 1;

	for (int i = 0; i <= n; i++)
		circle(x0 + (x1 - x0) * i / n, y0 + (y1 - y0) * i / n, r, c);
}

/* < or >, its point at (x, y). */
static void chevron(int x, int y, int dir, uint32_t c)
{
	line(x - dir * 5, y - 7, x, y, 1.3f, c);
	line(x, y, x - dir * 5, y + 7, 1.3f, c);
}

/* A button of the pad, its centre at (x, y). */
static void pad_glyph(int x, int y, const char *key, uint32_t c, uint32_t on)
{
	circle(x, y, 12, c);
	if (key[0] == '<' || key[0] == '>')
		chevron(x + (key[0] == '<' ? -3 : 3), y, key[0] == '<' ? -1 : 1, on);
	else
		text(x, y + 6, 16, on, CENTER, key);
}

/* "(A) Select  (B) Close", centred at x on the baseline y. */
static void hints(int x, int y, int n, const char *const *keys, const char *const *labels)
{
	int w = 0;

	for (int i = 0; i < n; i++)
		w += 32 + text_width(labels[i], 18) + (i ? 36 : 0);
	x -= w / 2;
	for (int i = 0; i < n; i++) {
		pad_glyph(x + 12, y - 6, keys[i], TEXT, SURFACE);
		text(x + 32, y, 18, TEXT, LEFT, labels[i]);
		x += 32 + text_width(labels[i], 18) + 36;
	}
}

/* The app's icon, its middle at (cx, cy), r across from there. */
static void logo(int cx, int cy, int r)
{
	int size = px(2 * r), x0 = px(cx - r), y0 = px(cy - r);

	for (int y = 0; y < size; y++)
		for (int x = 0; x < size; x++) {
			int a;
			uint32_t c = nx2_logo_px(x, y, size, &a);

			blend_px(x0 + x, y0 + y, c, a);
		}
}

static void sheet(void)
{
	int x = SHEET_X;

	rrect(x, 0, SHEET_W, H, 0, SURFACE);
	if (W >= 900)
		rrect(x, 0, 1, H, 0, LINE);
	logo(x + 58, 54, 32);
	text(x + 104, 52, 28, TEXT, LEFT, "OunceWEB");
	text(x + 104, 78, 16, TEXT_DIM, LEFT, "v" OUNCEWEB_VERSION);
	rrect(x + 24, HEAD_H, SHEET_W - 48, 1, 0, LINE);
	rrect(x + 24, H - FOOT_H, SHEET_W - 48, 1, 0, LINE);
}

/* A row: lit when it has the focus, a line under it otherwise. */
static void row_box(int y, int h, int lit, int last, int id)
{
	int x = SHEET_X;

	if (lit) {
		rrect(x + 12, y + 1, SHEET_W - 24, h - 2, 14, ACCENT);
		rrect(x + 15, y + 4, SHEET_W - 30, h - 8, 11, SURFACE_HI);
	} else if (!last)
		rrect(x + 30, y + h - 1, SHEET_W - 60, 1, 0, LINE);
	spot(x, y, SHEET_W, h, id);
}

static void row(int i, const char *title, const char *sub)
{
	int x = SHEET_X, y = row_y(i);

	row_box(y, ROW_H, focus == i, i == ROWS - 1 || focus == i + 1, 100 + i);
	text(x + 36, y + 25, 20, TEXT, LEFT, title);
	text(x + 36, y + 44, 15, TEXT_DIM, LEFT, sub);
}

static int right_edge(void)
{
	return SHEET_X + SHEET_W - 36;
}

/* < value >, at the right of row i. */
static void value_choice(int i, const char *v)
{
	int r = right_edge(), y = row_y(i) + ROW_H / 2;

	chevron(r, y, 1, TEXT_DIM);
	text(r - 16, y + 7, 19, TEXT, RIGHT, v);
	chevron(r - 32 - text_width(v, 19), y, -1, TEXT_DIM);
}

/* value >: another page. */
static void value_open(int i, const char *v)
{
	int r = right_edge(), y = row_y(i) + ROW_H / 2;

	chevron(r, y, 1, TEXT_DIM);
	text(r - 16, y + 7, 19, TEXT, RIGHT, v);
}

static void toggle(int x, int y, int on)
{
	rrect(x, y, 50, 28, 14, on ? ACCENT : BUTTON);
	circle(on ? x + 36 : x + 14, y + 14, 10, on ? RGB(0xFF, 0xFF, 0xFF) : TEXT_DIM);
}

static void button(int x, int y, int w, const char *label, int on, int id)
{
	rrect(x, y, w, 34, 10, on ? ACCENT : BUTTON);
	text(x + w / 2, y + 23, 17, on ? ACCENT_DARK : TEXT, CENTER, label);
	spot(x, y, w, 34, id);
}

/* The keys of the Keyboard & mouse and Controller modes: a card left of the
 * sheet (under the rows in portrait). */
static void help_card(void)
{
	int narrow = W < 900, cols = narrow ? 2 : 3;
	int lines_n = mode == OVERLAY_KEYBOARD_MOUSE ? (HELP_ITEMS + cols - 1) / cols : CONTROLLER_LINES;
	int w = narrow ? W - 48 : SHEET_X - 48, h = 84 + lines_n * 26;
	int x = 24, y = narrow ? row_y(ROWS) + 16 : H - 24 - h;

	rrect(x, y, w, h, 18, SURFACE);
	if (mode == OVERLAY_KEYBOARD_MOUSE) {
		text(x + 28, y + 40, 20, TEXT, LEFT, "Keyboard & mouse keys");
		text(x + w - 28, y + 40, 15, TEXT_DIM, RIGHT, "Change them in the launcher");
		for (int i = 0; i < HELP_ITEMS; i++) {
			int cx = x + 28 + i % cols * ((w - 56) / cols), cy = y + 76 + i / cols * 26;

			text(cx, cy, 16, TEXT_DIM, LEFT, i ? gx_inputs[i - 1].name : "R stick");
			text(cx + 100, cy, 16, TEXT, LEFT, i ? gx_key_name(bindings[i - 1]) : "Mouse");
		}
	} else {
		text(x + 28, y + 40, 20, TEXT, LEFT, "Controller");
		for (int i = 0; i < CONTROLLER_LINES; i++)
			text(x + 28, y + 76 + i * 26, 16, TEXT_DIM, LEFT, controller_help[i]);
	}
}

static void draw_themes(void)
{
	int x = SHEET_X, top = HEAD_H + 50, rh = 50;
	static const char *const keys[] = { "A", "B" }, *const labels[] = { "Choose", "Back" };

	text(x + 36, HEAD_H + 34, 21, TEXT, LEFT, "Theme");
	text(x + SHEET_W - 36, HEAD_H + 34, 15, TEXT_DIM, RIGHT, "The menu changes as you move");
	for (int i = 0; i < THEMES; i++) {
		const struct theme *t = &themes[i];
		int y = top + i * rh;

		row_box(y, rh, theme_focus == i, i == THEMES - 1 || theme_focus == i + 1, 400 + i);
		/* Its colours: the background, the accent and the text. */
		circle(x + 46, y + rh / 2, 12, LINE);
		circle(x + 46, y + rh / 2, 11, t->bg);
		circle(x + 62, y + rh / 2, 12, t->accent);
		circle(x + 78, y + rh / 2, 12, t->text);
		text(x + 104, y + 23, 19, TEXT, LEFT, t->name);
		text(x + 104, y + 41, 14, TEXT_DIM, LEFT, t->note);
		if (i == theme) {
			int cx = right_edge() - 8, cy = y + rh / 2;

			line(cx - 9, cy, cx - 3, cy + 6, 1.6f, ACCENT);
			line(cx - 3, cy + 6, cx + 8, cy - 6, 1.6f, ACCENT);
		}
	}
	hints(x + SHEET_W / 2, H - 24, 2, keys, labels);
}

static void tour_card(void);

/* NX2: Quit to hbmenu's question, beside the sheet (under the rows in
 * portrait): R goes, B or Cancel stays. */
static void quit_card(void)
{
	int narrow = W < 900, w = narrow ? W - 48 : SHEET_X - 160, h = 230;
	int x = narrow ? 24 : (SHEET_X - w) / 2, y = narrow ? row_y(ROWS) + 16 : (H - h) / 2;

	rrect(x, y, w, h, 22, SURFACE);
	circle(x + 70, y + 84, 34, ACCENT);
	text(x + 70, y + 98, 36, ACCENT_DARK, CENTER, "R");
	text(x + 130, y + 72, 28, TEXT, LEFT, "Hold R");
	text(x + 130, y + 104, 17, TEXT_DIM, LEFT, "and keep holding it until hbmenu opens.");
	text(x + 36, y + 158, 16, TEXT_DIM, LEFT, "OunceWEB closes first. Downloads keep going.");
	button(x + w - 36 - 120, y + h - 34 - 22, 120, "Cancel", 0, 212);
	pad_glyph(x + 48, y + h - 39, "B", BUTTON, TEXT);
	text(x + 68, y + h - 33, 16, TEXT_DIM, LEFT, "Cancel");
}

static void draw(void)
{
	int r = right_edge();
	static const char *const keys[] = { "A", "B" }, *const labels[] = { "Select", "Close" };

	begin_picture();
	sheet();
	if (themes_open) {
		draw_themes();
		goto done;
	}
	if (settings_open) {
		draw_settings();
		goto done;
	}
	row(R_HOME, "Home", "Search, your sites, YouTube and more");
	value_open(R_HOME, "Open");
	row(R_FULL_SCREEN, "Full screen", full_screen ? "The page fills the screen" : "With the address bar");
	toggle(r - 50, row_y(R_FULL_SCREEN) + 13, full_screen);
	row(R_SCREEN, "Screen", wl_portrait() ? "Turned, its left side up" : "As the console is held");
	value_choice(R_SCREEN, wl_portrait() ? "Portrait" : "Landscape");
	{
		static const char *const mode_text[][2] = {
			{ "Touch, and the pad for links", "Browser" },
			{ "For web games: keys and a mouse", "Keys & mouse" },
			{ "For web games: a game pad", "Controller" },
		};

		row(R_CONTROLS, "Controls", mode_text[mode][0]);
		value_choice(R_CONTROLS, mode_text[mode][1]);
	}
	row(R_KEYBOARD, "Keyboard", "Type text into the page");
	value_open(R_KEYBOARD, "Open");
	row(R_CLIPBOARD, "Clipboard", "Copy or paste text");
	for (int i = 0; i < 2; i++)
		button(r - 88 - (1 - i) * 96, row_y(R_CLIPBOARD) + 10, 88, i ? "Paste" : "Copy",
		       focus == R_CLIPBOARD && clip_focus == i, 200 + i);
	{
		int running = 0;
		uint32_t speed = 0;
		int jobs = dl_summary(&running, &speed);
		char sub[96], rate[32];

		if (jobs < 0)
			snprintf(sub, sizeof(sub), "The downloader is not running");
		else if (running) {
			dl_format_size(rate, sizeof(rate), speed);
			snprintf(sub, sizeof(sub), "%d downloading, %s/s", running, rate);
		} else
			snprintf(sub, sizeof(sub), jobs ? "See and manage your downloads" : "Nothing downloaded yet");
		row(R_DOWNLOADS, "Downloads", sub);
		value_open(R_DOWNLOADS, "Open");
	}
	row(R_THEMES, "Theme", "Colours of the menus");
	value_open(R_THEMES, themes[theme].name);
	row(R_SETTINGS, "Settings", "Pointer speed, keyboard and more");
	value_open(R_SETTINGS, "Open");
	row(R_QUIT, "Leave", LEAVE_TEXT);
	button(r - 168, row_y(R_QUIT) + 10, 168, QUIT_BUTTON, focus == R_QUIT, 210);
	if (quit_wait)
		quit_card();
	if (tut != 2) {
		hints(SHEET_X + SHEET_W / 2, H - 24, 2, keys, labels);
		if (mode != OVERLAY_BROWSER)
			help_card();
	} else
		tour_card();
done:
	/* Handed over: the other buffer is the next to draw in. */
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

void overlay_open(int now_full_screen)
{
	if (!buffers[0]) {
		buffers[0] = malloc(PIXELS * 4);
		buffers[1] = malloc(PIXELS * 4);
		if (!buffers[0] || !buffers[1]) {
			free(buffers[0]);
			free(buffers[1]);
			buffers[0] = buffers[1] = NULL;
			return;
		}
	}
	open_now = 1;
	focus = 0;
	quit_wait = 0;
	themes_open = settings_open = home_open = kb_open = 0;
	full_screen = now_full_screen;
	draw();
}

static int picker_open, downloads_open, confirm_open, site_open;
/* The picker choosing a folder to save a download in (then back to the question). */
static int pick_folder;

void cdp_download_answer(int yes);   /* cdp.c */
static void tour_end(void);

void overlay_close(void)
{
	if (tut)
		tour_end();
	if (themes_open)
		apply_theme(theme);   /* only looked at */
	themes_open = 0;
	settings_open = 0;
	home_open = 0;
	kb_open = 0;
	/* The question shut without an answer is a no: the download is not
	 * left waiting. */
	if (confirm_open || pick_folder)
		cdp_download_answer(0);
	pick_folder = 0;
	open_now = 0;
	picker_open = 0;
	downloads_open = 0;
	confirm_open = 0;
	site_open = 0;
	__atomic_store_n(&shown, NULL, __ATOMIC_SEQ_CST);
}

int overlay_is_open(void)
{
	return open_now || picker_open || downloads_open || confirm_open || tut || home_open || kb_open || site_open;
}

int overlay_mode(void)
{
	return mode;
}

void overlay_set_mode(int m)
{
	if (m >= OVERLAY_BROWSER && m <= OVERLAY_CONTROLLER)
		mode = m;
}

void overlay_bindings(const int *keys)
{
	memcpy(bindings, keys, sizeof(bindings));
}

void overlay_full_screen(int now)
{
	if (open_now && !!now != full_screen) {
		full_screen = !!now;
		draw();
	}
}

void overlay_downloads_open(void);

/* step: which way the Controls row turns (left -1, else 1). */
static int choose(int i, int step)
{
	switch (i) {
	case R_FULL_SCREEN:
		return OVERLAY_FULL_SCREEN;
	case R_SCREEN:
		return OVERLAY_ORIENTATION;
	case R_CLIPBOARD:
		return clip_focus ? OVERLAY_PASTE : OVERLAY_COPY;
	case R_CONTROLS:
		mode = (mode + 3 + step) % 3;
		draw();
		return OVERLAY_NONE;
	case R_KEYBOARD:
		overlay_keyboard_open();
		return OVERLAY_NONE;
	case R_HOME:
		overlay_home_open();
		return OVERLAY_NONE;
	case R_DOWNLOADS:
		overlay_downloads_open();
		return OVERLAY_NONE;
	case R_THEMES:
		themes_open = 1;
		theme_focus = theme;
		draw();
		return OVERLAY_NONE;
	case R_SETTINGS:
		settings_open = 1;
		settings_focus = 0;
		draw();
		return OVERLAY_NONE;
	case R_QUIT:
#ifdef __SWITCH2__
		quit_wait = 1;
		draw();
		return OVERLAY_NONE;
#else
		return OVERLAY_LAUNCHER;
#endif
	}
	return OVERLAY_NONE;
}

/* ---------- the file picker ---------- */

#define MAX_ENTRIES 512
#define PICK_ROW 56

static struct entry {
	char name[256];
	int folder;
	long long size;
} entries[MAX_ENTRIES];
static int entry_count, pick_focus, pick_scroll;
static char pick_dir[768] = "sdmc:/switch/ounceweb/Downloads", picked[1024];

static int at_root(void)
{
	return !strcmp(pick_dir, "sdmc:/");
}

static int entry_order(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;

	if (x->folder != y->folder)
		return y->folder - x->folder;
	return strcasecmp(x->name, y->name);
}

/* The folder's entries: ".." first unless at the root, folders, then files. */
static int load_entries(void)
{
	DIR *d = opendir(pick_dir);
	struct dirent *e;

	if (!d)
		return -1;
	entry_count = 0;
	if (pick_folder) {   /* the folder itself, first */
		strcpy(entries[0].name, "\x01");
		entries[0].folder = 1;
		entry_count = 1;
	}
	if (!at_root()) {
		strcpy(entries[entry_count].name, "..");
		entries[entry_count].folder = 1;
		entry_count++;
	}
	while ((e = readdir(d)) && entry_count < MAX_ENTRIES) {
		char path[1100];
		struct stat st;
		struct entry *n = &entries[entry_count];

		if (e->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s%s%s", pick_dir, at_root() ? "" : "/", e->d_name);
		if (stat(path, &st) || (pick_folder && !S_ISDIR(st.st_mode)))
			continue;
		snprintf(n->name, sizeof(n->name), "%s", e->d_name);
		n->folder = S_ISDIR(st.st_mode);
		n->size = st.st_size;
		entry_count++;
	}
	closedir(d);
	{
		int fixed = !at_root() + pick_folder;   /* "Save here" and ".." stay first */

		qsort(entries + fixed, entry_count - fixed, sizeof(entries[0]), entry_order);
	}
	pick_focus = pick_scroll = 0;
	return 0;
}

static int picker_rows(void)
{
	return (H - 80 - 110 - 70) / PICK_ROW;
}

static const char *fit(const char *s, int size, int width)
{
	static char out[300];
	size_t n = strlen(s);

	snprintf(out, sizeof(out), "%s", s);
	while (n > 1 && text_width(out, size) > width) {
		while (n > 1 && ((unsigned char)s[n - 1] & 0xC0) == 0x80)
			n--;
		n--;
		snprintf(out, sizeof(out), "%.*s...", (int)n, s);
	}
	return out;
}

static void draw_picker(void)
{
	int x = 40, y = 40, w = W - 80, h = H - 80, rows = picker_rows();
	char size[32];

	begin_picture();
	rrect(x, y, w, h, 28, SURFACE);
	text(x + 36, y + 52, 30, TEXT, LEFT, pick_folder ? "Save downloads in" : "Choose a file");
	text(x + 36, y + 86, 18, TEXT_DIM, LEFT, fit(pick_dir + 5, 18, w - 72));
	if (pick_focus < pick_scroll)
		pick_scroll = pick_focus;
	if (pick_focus >= pick_scroll + rows)
		pick_scroll = pick_focus - rows + 1;
	if (!entry_count)
		text(x + w / 2, y + 200, 22, TEXT_DIM, CENTER, "This folder is empty");
	for (int i = pick_scroll; i < entry_count && i < pick_scroll + rows; i++) {
		int ry = y + 110 + (i - pick_scroll) * PICK_ROW;
		const struct entry *e = &entries[i];

		if (i == pick_focus)
			rrect(x + 16, ry, w - 32, PICK_ROW - 6, 14, SURFACE_HI);
		/* A folder: a tab and a body; a file: a page. */
		if (e->name[0] == 1) {
			/* "Save in this folder": drawn below */
		} else if (e->folder) {
			rrect(x + 36, ry + 15, 14, 8, 3, RGB(0xF2, 0xC9, 0x4C));
			rrect(x + 36, ry + 19, 28, 20, 4, RGB(0xF2, 0xC9, 0x4C));
		} else {
			rrect(x + 40, ry + 12, 20, 28, 3, TEXT_DIM);
		}
		if (e->name[0] == 1) {   /* the folder shown: save here */
			rrect(x + 36, ry + 13, 28, 28, 14, ACCENT);
			line(x + 43, ry + 27, x + 48, ry + 33, 1.6f, ACCENT_DARK);
			line(x + 48, ry + 33, x + 57, ry + 21, 1.6f, ACCENT_DARK);
			text(x + 80, ry + 34, 22, TEXT, LEFT, "Save in this folder");
			continue;
		}
		text(x + 80, ry + 34, 22, TEXT, LEFT,
		     fit(strcmp(e->name, "..") ? e->name : "Up a folder", 22, w - (e->folder ? 140 : 260)));
		if (!e->folder) {
			if (e->size < 1024)
				snprintf(size, sizeof(size), "%lld B", e->size);
			else if (e->size < (1LL << 20))
				snprintf(size, sizeof(size), "%.0f KB", e->size / 1024.0);
			else
				snprintf(size, sizeof(size), "%.1f MB", e->size / 1048576.0);
			text(x + w - 40, ry + 34, 18, TEXT_DIM, RIGHT, size);
		}
	}
	text(x + w / 2, y + h - 24, 18, TEXT_DIM, CENTER, pick_folder
	     ? "A  Open      B  Up a folder      +  Use this folder      -  Cancel"
	     : "A  Open        B  Up a folder        +  Cancel");
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

void overlay_picker_open(void)
{
	if (!buffers[0]) {
		buffers[0] = malloc(PIXELS * 4);
		buffers[1] = malloc(PIXELS * 4);
		if (!buffers[0] || !buffers[1]) {
			free(buffers[0]);
			free(buffers[1]);
			buffers[0] = buffers[1] = NULL;
			return;
		}
	}
	open_now = 0;
	if (load_entries()) {
		strcpy(pick_dir, "sdmc:/");
		load_entries();
	}
	picker_open = 1;
	draw_picker();
}

const char *overlay_picked(void)
{
	return picked;
}

static void picker_up(void)
{
	char *slash = strrchr(pick_dir, '/'), came_from[256];

	if (at_root() || !slash)
		return;
	snprintf(came_from, sizeof(came_from), "%s", slash + 1);
	if (slash - pick_dir <= 5)   /* "sdmc:/x" goes to "sdmc:/" */
		slash[1] = 0;
	else
		*slash = 0;
	load_entries();
	for (int i = 0; i < entry_count; i++)
		if (!strcmp(entries[i].name, came_from))
			pick_focus = i;
}

static int folder_done(void);

static int picker_choose(int i)
{
	const struct entry *e;

	if (i < 0 || i >= entry_count)
		return OVERLAY_NONE;
	e = &entries[i];
	if (e->name[0] == 1) {   /* this folder: back to the question */
		snprintf(save_dir, sizeof(save_dir), "%s", at_root() ? "/" : pick_dir + 5);
		settings_save();
		return folder_done();
	}
	if (!strcmp(e->name, "..")) {
		picker_up();
	} else if (e->folder) {
		char was[768];

		snprintf(was, sizeof(was), "%s", pick_dir);
		snprintf(pick_dir + strlen(pick_dir), sizeof(pick_dir) - strlen(pick_dir), "%s%s",
			 at_root() ? "" : "/", e->name);
		if (load_entries()) {
			strcpy(pick_dir, was);
			load_entries();
		}
	} else {
		snprintf(picked, sizeof(picked), "%s%s%s", pick_dir, at_root() ? "" : "/", e->name);
		picker_open = 0;
		__atomic_store_n(&shown, NULL, __ATOMIC_SEQ_CST);
		return OVERLAY_PICKED;
	}
	draw_picker();
	return OVERLAY_NONE;
}

static int picker_pad(uint64_t down)
{
	int rows = picker_rows();

	/* NX2: choosing where downloads go, + saves in the folder shown and
	 * - goes back without changing it. */
	if (pick_folder && (down & HidNpadButton_Plus)) {
		snprintf(save_dir, sizeof(save_dir), "%s", at_root() ? "/" : pick_dir + 5);
		settings_save();
		return folder_done();
	}
	if (down & (HidNpadButton_Plus | HidNpadButton_Minus))
		return pick_folder ? folder_done() : OVERLAY_CLOSE;
	if (down & HidNpadButton_A)
		return picker_choose(pick_focus);
	if (down & HidNpadButton_B) {
		if (at_root())
			return pick_folder ? folder_done() : OVERLAY_CLOSE;
		picker_up();
	} else if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp)) {
		pick_focus = pick_focus > 0 ? pick_focus - 1 : 0;
	} else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown)) {
		pick_focus = pick_focus + 1 < entry_count ? pick_focus + 1 : pick_focus;
	} else if (down & (HidNpadButton_L | HidNpadButton_AnyLeft)) {
		pick_focus = pick_focus > rows ? pick_focus - rows : 0;
	} else if (down & (HidNpadButton_R | HidNpadButton_AnyRight)) {
		pick_focus = pick_focus + rows < entry_count ? pick_focus + rows : (entry_count ? entry_count - 1 : 0);
	} else {
		return OVERLAY_NONE;
	}
	draw_picker();
	return OVERLAY_NONE;
}

static int picker_touch(int x, int y)
{
	int rows = picker_rows(), top = 40 + 110;

	if (y >= top && y < top + rows * PICK_ROW && x >= 40 && x < W - 40) {
		int i = pick_scroll + (y - top) / PICK_ROW;

		if (i < entry_count) {
			pick_focus = i;
			return picker_choose(i);
		}
	}
	return OVERLAY_NONE;
}

static int downloads_pad(uint64_t down);
static int downloads_touch(int x, int y);
static int confirm_pad(uint64_t down);
static int confirm_touch(int x, int y);
static int tour_pad(uint64_t down);
static int tour_touch(int x, int y);

/* The themes, in the sheet: moving through them shows each; A keeps the
 * one shown, B goes back to the one kept. */
static int themes_back(void)
{
	themes_open = 0;
	apply_theme(theme);
	focus = R_THEMES;
	draw();
	return OVERLAY_NONE;
}

static int themes_pad(uint64_t down)
{
	if (down & HidNpadButton_Plus)
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_B)
		return themes_back();
	if (down & HidNpadButton_A) {
		theme = theme_focus;
		settings_save();
	} else if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp))
		theme_focus = (theme_focus + THEMES - 1) % THEMES;
	else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown))
		theme_focus = (theme_focus + 1) % THEMES;
	else
		return OVERLAY_NONE;
	apply_theme(theme_focus);
	draw();
	return OVERLAY_NONE;
}

static int themes_touch(int x, int y)
{
	int id = spot_at(x, y);

	if (x < SHEET_X)
		return themes_back();
	if (id >= 400 && id < 400 + THEMES) {
		theme = theme_focus = id - 400;
		settings_save();
		apply_theme(theme);
		draw();
	}
	return OVERLAY_NONE;
}

static int settings_pad(uint64_t down);
static int settings_touch(int x, int y);
static int kb_pad(uint64_t down);
static int kb_touch(int x, int y);
static int home_pad(uint64_t down);
static int home_touch(int x, int y);
static int site_pad(uint64_t down);
static int site_touch(int x, int y);

int overlay_pad(uint64_t down)
{
	if (tut)
		return tour_pad(down);
	if (confirm_open)
		return confirm_pad(down);
	if (site_open)
		return site_pad(down);
	if (downloads_open)
		return downloads_pad(down);
	if (picker_open)
		return picker_pad(down);
	if (home_open)
		return home_pad(down);
	if (!open_now)
		return kb_open ? kb_pad(down) : OVERLAY_NONE;
	if (themes_open)
		return themes_pad(down);
	if (settings_open)
		return settings_pad(down);
	if (quit_wait) {
		if (down & HidNpadButton_R)
			return OVERLAY_LAUNCHER;   /* held on as the title starts */
		if (down & (HidNpadButton_B | HidNpadButton_Plus)) {
			quit_wait = 0;
			draw();
		}
		return OVERLAY_NONE;
	}
	if (down & (HidNpadButton_B | HidNpadButton_Plus))
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_A)
		return choose(focus, 1);
	if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp)) {
		focus = (focus + ROWS - 1) % ROWS;
		draw();
	} else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown)) {
		focus = (focus + 1) % ROWS;
		draw();
	} else if ((down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) && focus == R_CLIPBOARD) {
		clip_focus = !!(down & HidNpadButton_AnyRight);
		draw();
	} else if ((down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) && focus == R_SCREEN) {
		return OVERLAY_ORIENTATION;
	} else if ((down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) && focus == R_CONTROLS) {
		return choose(R_CONTROLS, (down & HidNpadButton_AnyLeft) ? -1 : 1);
	}
	return OVERLAY_NONE;
}

int overlay_touch(int x, int y)
{
	if (tut)
		return tour_touch(x, y);
	if (confirm_open)
		return confirm_touch(x, y);
	if (site_open)
		return site_touch(x, y);
	if (downloads_open)
		return downloads_touch(x, y);
	if (picker_open)
		return picker_touch(x, y);
	if (home_open)
		return home_touch(x, y);
	if (!open_now)
		return kb_open ? kb_touch(x, y) : OVERLAY_NONE;
	if (themes_open)
		return themes_touch(x, y);
	if (settings_open)
		return settings_touch(x, y);
	{
		int id = spot_at(x, y);

		if (x < SHEET_X)
			return OVERLAY_CLOSE;   /* the page, beside the sheet */
		if (id == 200 || id == 201) {
			focus = R_CLIPBOARD;
			clip_focus = id - 200;
			return choose(R_CLIPBOARD, 1);
		}
		if (quit_wait) {
			if (id == 212) {   /* Cancel */
				quit_wait = 0;
				draw();
			}
			return OVERLAY_NONE;
		}
		if (id == 210) {
			focus = R_QUIT;
			return choose(R_QUIT, 1);
		}
		if (id >= 100 && id < 100 + ROWS) {
			focus = id - 100;
			draw();
			/* The rows with buttons do only what their buttons do. */
			if (focus == R_CLIPBOARD || focus == R_QUIT)
				return OVERLAY_NONE;
			return choose(focus, 1);
		}
	}
	return OVERLAY_NONE;
}

/* ---------- downloads (nx2dl) ---------- */

#define DL_MAX 64
#define DL_ROW 84

static struct dl_item dl_items[DL_MAX];
static int dl_count, dl_focus, dl_scroll, dl_plugin;
static uint64_t dl_drawn_at;

static int buffers_ready(void)
{
	if (!buffers[0]) {
		buffers[0] = malloc(PIXELS * 4);
		buffers[1] = malloc(PIXELS * 4);
		if (!buffers[0] || !buffers[1]) {
			free(buffers[0]);
			free(buffers[1]);
			buffers[0] = buffers[1] = NULL;
			return 0;
		}
	}
	return 1;
}

static int dl_rows(void)
{
	return (H - 80 - 110 - 70) / DL_ROW;
}

static const char *dl_state_text(const struct dl_item *d, char *out, int size)
{
	char done[32], total[32], rate[32];

	dl_format_size(done, sizeof(done), d->done);
	if (d->size >= 0)
		dl_format_size(total, sizeof(total), (uint64_t)d->size);
	switch (d->state) {
	case 0:
		snprintf(out, size, "Waiting");
		break;
	case 1:
		snprintf(out, size, "Starting");
		break;
	case 2:
		dl_format_size(rate, sizeof(rate), d->speed);
		if (d->size > 0)
			snprintf(out, size, "%s of %s, %s/s", done, total, rate);
		else
			snprintf(out, size, "%s, %s/s", done, rate);
		break;
	case 3:
		snprintf(out, size, d->size > 0 ? "Paused at %s of %s" : "Paused at %s", done, total);
		break;
	case 4:
		snprintf(out, size, "Done, %s", d->size >= 0 ? total : done);
		break;
	default: {
		char why[64];

		dl_error(d->id, why, sizeof(why));
		snprintf(out, size, "Failed: %s", why[0] ? why : "unknown error");
	}
	}
	return out;
}

static void draw_downloads(void)
{
	int x = 40, y = 40, w = W - 80, h = H - 80, rows = dl_rows();
	char line[160];

	begin_picture();
	rrect(x, y, w, h, 28, SURFACE);
	text(x + 36, y + 52, 30, TEXT, LEFT, "Downloads");
	text(x + 36, y + 86, 18, TEXT_DIM, LEFT,
	     dl_plugin ? "They keep going after you close the browser, and in games"
		       : "The downloader (nx2dl.nso in /kaihen/plugins) is not running");
	if (dl_focus >= dl_count)
		dl_focus = dl_count ? dl_count - 1 : 0;
	if (dl_focus < dl_scroll)
		dl_scroll = dl_focus;
	if (dl_focus >= dl_scroll + rows)
		dl_scroll = dl_focus - rows + 1;
	if (!dl_count)
		text(x + w / 2, y + 220, 22, TEXT_DIM, CENTER, "Nothing downloaded yet");
	for (int i = dl_scroll; i < dl_count && i < dl_scroll + rows; i++) {
		const struct dl_item *d = &dl_items[i];
		int ry = y + 110 + (i - dl_scroll) * DL_ROW, bar_w = w - 112;

		if (i == dl_focus)
			rrect(x + 16, ry, w - 32, DL_ROW - 6, 14, SURFACE_HI);
		text(x + 40, ry + 30, 22, TEXT, LEFT, fit(d->name, 22, w - 340));
		text(x + w - 40, ry + 30, 18, d->state == 5 ? RGB(0xF2, 0x8B, 0x82) : TEXT_DIM, RIGHT,
		     fit(dl_state_text(d, line, sizeof(line)), 18, 420));
		/* The bar: how much is there. */
		rrect(x + 40, ry + 48, bar_w, 10, 5, BUTTON);
		if (d->size > 0 && d->done) {
			int fill = (int)((double)d->done / (double)d->size * bar_w);

			if (fill > bar_w)
				fill = bar_w;
			if (fill >= 10)
				rrect(x + 40, ry + 48, fill, 10, 5, d->state == 4 ? RGB(0x81, 0xC9, 0x95) : ACCENT);
		}
	}
	{
		const char *a = "A  Pause / resume";
		const char *xb = "X  Cancel";

		if (dl_count && dl_items[dl_focus].state == 4) {
			a = "";
			xb = "X  Remove from the list (the file stays)";
		} else if (dl_count && dl_items[dl_focus].state == 5) {
			a = "A  Try again";
		}
		snprintf(line, sizeof(line), "%s%s%s        B  Back", a, a[0] ? "        " : "", dl_count ? xb : "");
		text(x + w / 2, y + h - 24, 18, TEXT_DIM, CENTER, line);
	}
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
	dl_drawn_at = armGetSystemTick();
}

static void dl_reload(void)
{
	dl_plugin = dl_available();
	dl_count = dl_plugin ? dl_list(dl_items, DL_MAX) : 0;
}

void overlay_downloads_open(void)
{
	if (!buffers_ready())
		return;
	open_now = 0;
	downloads_open = 1;
	dl_focus = dl_scroll = 0;
	dl_reload();
	/* The newest first in view: the list is oldest first. */
	dl_focus = dl_count ? dl_count - 1 : 0;
	draw_downloads();
}

void overlay_tick(void)
{
	if (downloads_open && armTicksToNs(armGetSystemTick() - dl_drawn_at) > 500000000ULL) {
		dl_reload();
		draw_downloads();
	}
}

static void dl_act(int which)
{
	const struct dl_item *d;

	if (!dl_count)
		return;
	d = &dl_items[dl_focus];
	if (which == 'A') {
		if (d->state == 3 || d->state == 5)
			dl_resume(d->id);
		else if (d->state <= 2)
			dl_pause(d->id);
	} else if (which == 'X') {
		if (d->state == 4)
			dl_remove(d->id);
		else
			dl_cancel(d->id);
	}
	svcSleepThread(50000000ULL);
	dl_reload();
}

static int back_to_panel(void)
{
	downloads_open = 0;
	open_now = 1;
	focus = R_DOWNLOADS;
	draw();
	return OVERLAY_NONE;
}

static int downloads_pad(uint64_t down)
{
	if (down & HidNpadButton_Plus)
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_B)
		return back_to_panel();
	if (down & HidNpadButton_A)
		dl_act('A');
	else if (down & HidNpadButton_X)
		dl_act('X');
	else if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp))
		dl_focus = dl_focus > 0 ? dl_focus - 1 : 0;
	else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown))
		dl_focus = dl_focus + 1 < dl_count ? dl_focus + 1 : dl_focus;
	else
		return OVERLAY_NONE;
	draw_downloads();
	return OVERLAY_NONE;
}

static int downloads_touch(int x, int y)
{
	int top = 40 + 110, rows = dl_rows();

	if (x < 40 || x >= W - 40 || y < 40 || y >= H - 40)
		return back_to_panel();
	if (y >= top && y < top + rows * DL_ROW) {
		int i = dl_scroll + (y - top) / DL_ROW;

		if (i < dl_count) {
			if (i == dl_focus)
				dl_act('A');   /* a second touch: pause or resume */
			dl_focus = i;
			draw_downloads();
		}
	}
	return OVERLAY_NONE;
}

/* ---------- "Download this file?" ---------- */

static char confirm_name[160], confirm_from[160];
static int confirm_focus;   /* 0 Download, 1 Cancel, 2 the folder */

#define CONFIRM_W (W < 900 ? W - 40 : 760)
#define CONFIRM_H 380
#define SAVE_ROW_Y 176   /* "Save to": below the name, above the buttons */
#define SAVE_ROW_H 64

static void draw_confirm(void)
{
	int x = (W - CONFIRM_W) / 2, y = (H - CONFIRM_H) / 2;

	begin_picture();
	rrect(x, y, CONFIRM_W, CONFIRM_H, 28, SURFACE);
	text(x + 40, y + 60, 30, TEXT, LEFT, "Download this file?");
	text(x + 40, y + 112, 24, TEXT, LEFT, fit(confirm_name, 24, CONFIRM_W - 80));
	text(x + 40, y + 148, 18, TEXT_DIM, LEFT, fit(confirm_from, 18, CONFIRM_W - 80));
	{
		/* Where it goes: A (or a touch) chooses another folder. */
		int rx = x + 40, ry = y + SAVE_ROW_Y, rw = CONFIRM_W - 80, on = confirm_focus == 2;

		rrect(rx, ry, rw, SAVE_ROW_H, 16, on ? SURFACE_HI : BUTTON);
		if (on)
			rrect(rx, ry, 5, SAVE_ROW_H, 2, ACCENT);
		rrect(rx + 20, ry + 20, 14, 8, 3, RGB(0xF2, 0xC9, 0x4C));
		rrect(rx + 20, ry + 24, 28, 20, 4, RGB(0xF2, 0xC9, 0x4C));
		text(rx + 64, ry + 26, 15, TEXT_DIM, LEFT, "Save to");
		text(rx + 64, ry + 50, 20, TEXT, LEFT, fit(save_dir, 20, rw - 64 - 120));
		text(rx + rw - 44, ry + 40, 18, on ? ACCENT : TEXT_DIM, RIGHT, "Change");
		chevron(rx + rw - 22, ry + SAVE_ROW_H / 2, 1, on ? ACCENT : TEXT_DIM);
	}
	for (int i = 0; i < 2; i++) {
		int bw = 200, bx = x + CONFIRM_W - 40 - (2 - i) * (bw + 16) + 16, by = y + CONFIRM_H - 90;
		int on = confirm_focus == i;

		rrect(bx, by, bw, 50, 25, on ? ACCENT : BUTTON);
		text(bx + bw / 2, by + 33, 22, on ? ACCENT_DARK : TEXT, CENTER, i ? "Cancel" : "Download");
	}
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

void overlay_confirm_open(const char *name, const char *from)
{
	if (!buffers_ready())
		return;
	open_now = picker_open = downloads_open = 0;
	snprintf(confirm_name, sizeof(confirm_name), "%s", name && name[0] ? name : "A file");
	snprintf(confirm_from, sizeof(confirm_from), "From %s", from && from[0] ? from : "this page");
	/* Cancel has the focus: a page cannot get a file onto the card
	 * by someone pressing A out of habit. */
	confirm_focus = 1;
	confirm_open = 1;
	settings_load();
	draw_confirm();
}

/* The folder picker, for where the download goes. */
static void folder_open(void)
{
	char made[600];

	confirm_open = 0;
	pick_folder = 1;
	snprintf(made, sizeof(made), "sdmc:%s", save_dir);
	mkdir(made, 0777);   /* the default, the first time */
	snprintf(pick_dir, sizeof(pick_dir), "%s", made);
	if (load_entries()) {
		strcpy(pick_dir, "sdmc:/");
		load_entries();
	}
	picker_open = 1;
	draw_picker();
}

/* Back to the question from the folder picker, chosen or not. */
static int folder_done(void)
{
	pick_folder = 0;
	picker_open = 0;
	confirm_open = 1;
	confirm_focus = 2;
	draw_confirm();
	return OVERLAY_NONE;
}

static int confirm_answer(int yes)
{
	confirm_open = 0;
	__atomic_store_n(&shown, NULL, __ATOMIC_SEQ_CST);
	return yes ? OVERLAY_DOWNLOAD_YES : OVERLAY_DOWNLOAD_NO;
}

static int confirm_pad(uint64_t down)
{
	if (down & (HidNpadButton_B | HidNpadButton_Plus))
		return confirm_answer(0);
	if (down & HidNpadButton_A) {
		if (confirm_focus == 2) {
			folder_open();
			return OVERLAY_NONE;
		}
		return confirm_answer(confirm_focus == 0);
	}
	if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp))
		confirm_focus = 2;
	else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown))
		confirm_focus = confirm_focus == 2 ? 1 : confirm_focus;
	else if (down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight))
		confirm_focus = confirm_focus == 2 ? 2 : !!(down & HidNpadButton_AnyRight);
	else
		return OVERLAY_NONE;
	draw_confirm();
	return OVERLAY_NONE;
}

static int confirm_touch(int tx, int ty)
{
	int x = (W - CONFIRM_W) / 2, y = (H - CONFIRM_H) / 2;

	if (tx >= x + 40 && tx < x + CONFIRM_W - 40 && ty >= y + SAVE_ROW_Y && ty < y + SAVE_ROW_Y + SAVE_ROW_H) {
		folder_open();
		return OVERLAY_NONE;
	}
	for (int i = 0; i < 2; i++) {
		int bw = 200, bx = x + CONFIRM_W - 40 - (2 - i) * (bw + 16) + 16, by = y + CONFIRM_H - 90;

		if (tx >= bx && tx < bx + bw && ty >= by && ty < by + 50)
			return confirm_answer(i == 0);
	}
	return OVERLAY_NONE;
}

/* An arrow, white with a black edge, drawn once. */
#define CURSOR_W 20
#define CURSOR_H 30

/* Drawn at the screen's scale (wl_scale pixels to the unit), to be shown
 * pixel for pixel: made at 1280 x 720's size and shown larger, it was
 * blurred. */
const uint32_t *overlay_cursor(int *width, int *height)
{
	/* Room for MAX_SCALE (1.5). */
	static uint32_t arrow[(CURSOR_W * 3 / 2 + 1) * (CURSOR_H * 3 / 2 + 1)];
	static float made;
	static int w, h;
	static const float pts[][2] = { { 1, 1 }, { 1, 24 }, { 6.5f, 19 }, { 10.5f, 28 }, { 14, 26.5f },
					{ 10, 17.5f }, { 17, 17.5f } };
	const int n = sizeof(pts) / sizeof(pts[0]);
	float s = wl_scale > MAX_SCALE ? MAX_SCALE : wl_scale < 1 ? 1 : wl_scale;

	if (made != s) {
		w = (int)(CURSOR_W * s + 0.5f);
		h = (int)(CURSOR_H * s + 0.5f);
		memset(arrow, 0, sizeof(arrow));
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				/* In the unit's coordinates, distances in pixels. */
				float px = (x + 0.5f) / s, py = (y + 0.5f) / s, d = 1e9f;
				int in = 0;

				for (int i = 0, j = n - 1; i < n; j = i++) {
					float ax = pts[j][0], ay = pts[j][1], bx = pts[i][0], by = pts[i][1];
					float vx = bx - ax, vy = by - ay, len2 = vx * vx + vy * vy;
					float k = fmaxf(0, fminf(1, ((px - ax) * vx + (py - ay) * vy) / len2));
					float dx = px - ax - k * vx, dy = py - ay - k * vy;

					d = fminf(d, sqrtf(dx * dx + dy * dy) * s);
					if ((ay > py) != (by > py) && px < ax + (py - ay) * vx / vy)
						in = !in;
				}
				/* A black edge of 1.3 units, the edge's last pixel
				 * blended into the white (and outside, into the page). */
				if (in) {
					float e = 1.3f * s;
					float k = d >= e ? 1 : d <= e - 1 ? 0 : d - (e - 1);
					uint32_t v = (uint32_t)(k * 255);

					arrow[y * w + x] = 0xFF000000u | v << 16 | v << 8 | v;
				} else if (d < 1.0f) {
					arrow[y * w + x] = (uint32_t)((1.0f - d) * 255) << 24;
				}
			}
		made = s;
	}
	*width = w;
	*height = h;
	return arrow;
}

/* ---------- the download ring (NX2) ----------
 * While files download, a ring in the top right corner of the page fills
 * with their progress, as a desktop browser's does; a tick when they are
 * done, for a moment. Its own small picture, shown when nothing else is. */
#define BADGE 48          /* units */
#define BADGE_MARGIN 14
static uint32_t *badge_buf[2];
static const uint32_t *badge_shown;
static int badge_px, badge_which;
static unsigned badge_serial;

static void badge_draw(int permille, int ticked, int turn)
{
	uint32_t *keep = pixels;
	int keep_w = pw, keep_h = ph;
	float c, r_out, r_in;

	scale = wl_scale < 1 ? 1 : wl_scale > MAX_SCALE ? MAX_SCALE : wl_scale;
	badge_px = px(BADGE);
	if (!badge_buf[0]) {
		int most = (int)(BADGE * MAX_SCALE + 1);

		badge_buf[0] = malloc(most * most * 4);
		badge_buf[1] = malloc(most * most * 4);
		if (!badge_buf[0] || !badge_buf[1])
			return;
	}
	badge_which = !badge_which;
	pixels = badge_buf[badge_which];
	pw = ph = badge_px;
	memset(pixels, 0, pw * ph * 4);
	circle(BADGE / 2.0f, BADGE / 2.0f, BADGE / 2.0f, SURFACE);
	/* The ring: its track, and the part done (from the top, clockwise). */
	c = badge_px / 2.0f;
	r_out = px(BADGE / 2 - 5);
	r_in = r_out - px(4);
	for (int y = 0; y < ph; y++)
		for (int x = 0; x < pw; x++) {
			float dx = x + 0.5f - c, dy = y + 0.5f - c, d = sqrtf(dx * dx + dy * dy);
			float a = atan2f(dx, -dy) / (2 * (float)M_PI);   /* 0 at the top, 0..1 clockwise */
			int on, edge;

			if (d > r_out + 0.5f || d < r_in - 0.5f)
				continue;
			if (a < 0)
				a += 1;
			if (permille < 0)   /* size not known: a quarter going round */
				on = fmodf(a - turn / 12.0f + 1, 1) < 0.25f;
			else
				on = a * 1000 < permille || ticked;
			edge = d > r_out - 0.5f ? (int)((r_out + 0.5f - d) * 255)
			     : d < r_in + 0.5f ? (int)((d - r_in + 0.5f) * 255) : 255;
			blend_px(x, y, on ? ACCENT : BUTTON, edge);
		}
	if (ticked) {
		line(BADGE / 2 - 8, BADGE / 2 + 1, BADGE / 2 - 2, BADGE / 2 + 7, 1.6f, ACCENT);
		line(BADGE / 2 - 2, BADGE / 2 + 7, BADGE / 2 + 9, BADGE / 2 - 6, 1.6f, ACCENT);
	} else {
		/* A download arrow over a line. */
		line(BADGE / 2, BADGE / 2 - 9, BADGE / 2, BADGE / 2 + 4, 1.5f, TEXT);
		line(BADGE / 2 - 6, BADGE / 2 - 2, BADGE / 2, BADGE / 2 + 4, 1.5f, TEXT);
		line(BADGE / 2 + 6, BADGE / 2 - 2, BADGE / 2, BADGE / 2 + 4, 1.5f, TEXT);
		line(BADGE / 2 - 8, BADGE / 2 + 9, BADGE / 2 + 8, BADGE / 2 + 9, 1.5f, TEXT);
	}
	pixels = keep;
	pw = keep_w;
	ph = keep_h;
	__atomic_store_n(&badge_shown, badge_buf[badge_which], __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&badge_serial, 1, __ATOMIC_SEQ_CST);
}

int overlay_download_badge(int shown_now, int permille, int ticked)
{
	static int last_permille = -2, last_ticked, last_turn = -1, last_on;
	int turn = (int)(armTicksToNs(armGetSystemTick()) / 100000000ULL) % 12;

	settings_load();
	if (!shown_now) {
		if (!last_on)
			return 0;
		last_on = 0;
		last_permille = -2;
		__atomic_store_n(&badge_shown, NULL, __ATOMIC_SEQ_CST);
		__atomic_add_fetch(&badge_serial, 1, __ATOMIC_SEQ_CST);
		return 1;
	}
	if (last_on && permille == last_permille && ticked == last_ticked && (permille >= 0 || turn == last_turn))
		return 0;
	last_on = 1;
	last_permille = permille;
	last_ticked = ticked;
	last_turn = turn;
	badge_draw(permille, ticked, turn);
	return 1;
}

const uint32_t *overlay_picture(int *x, int *y, int *width, int *height, unsigned *serial_out)
{
	const uint32_t *picture = __atomic_load_n(&shown, __ATOMIC_SEQ_CST);
	int b = picture == buffers[1];

	if (!picture && (picture = __atomic_load_n(&badge_shown, __ATOMIC_SEQ_CST))) {
		/* The ring alone, in the top right corner (where, in units: glwin.c
		 * scales it; its size in pixels). */
		*width = *height = badge_px;
		*x = W - BADGE - BADGE_MARGIN;
		*y = BADGE_MARGIN;
		*serial_out = 0x80000000u | __atomic_load_n(&badge_serial, __ATOMIC_SEQ_CST);
		return picture;
	}

	/* At (0, 0), in pixels already: the size it was drawn at
	 * (begin_picture()), which glwin.c lays as it is. */
	*x = *y = 0;
	*width = buffer_w[b];
	*height = buffer_h[b];
	*serial_out = __atomic_load_n(&serial, __ATOMIC_SEQ_CST);
	return picture;
}

/* ---------- the Settings page (NX2), in the sheet ---------- */

enum { SET_POINTER, SET_SCROLL, SET_KEYBOARD, SET_ADBLOCK, SET_LAUNCHER, SET_TUTORIAL, SET_ROWS };
static void tour_restart(void);

static void level_value(int y, int level)
{
	int r = right_edge(), cy = y + ROW_H / 2, w = 110, bx = r - 24 - w;

	chevron(r, cy, 1, TEXT_DIM);
	chevron(bx - 14, cy, -1, TEXT_DIM);
	rrect(bx, cy - 3, w, 6, 3, BUTTON);
	rrect(bx, cy - 3, w * level / 10, 6, 3, ACCENT);
	circle(bx + w * level / 10, cy, 8, ACCENT);
}

static void draw_settings(void)
{
	int x = SHEET_X, top = HEAD_H + 50;
	static const char *const keys[] = { "A", "B" }, *const labels[] = { "Change", "Back" };
	static const char *const titles[SET_ROWS] = { "Pointer speed", "Scroll speed", "Keyboard opens at",
						      "Block ads and trackers", "Launcher at start", "Tutorial" };
	char sub[64];

	text(x + 36, HEAD_H + 34, 21, TEXT, LEFT, "Settings");
	for (int i = 0; i < SET_ROWS; i++) {
		int y = top + i * 62, r = right_edge();

		row_box(y, 62, settings_focus == i, i == SET_ROWS - 1 || settings_focus == i + 1, 600 + i);
		switch (i) {
		case SET_POINTER:
			snprintf(sub, sizeof(sub), "%d of 10: the left stick's pointer", pointer_level);
			break;
		case SET_SCROLL:
			snprintf(sub, sizeof(sub), "%d of 10: the right stick's scrolling", scroll_level);
			break;
		case SET_KEYBOARD:
			snprintf(sub, sizeof(sub), "Where the keyboard first shows");
			break;
		case SET_ADBLOCK:
			snprintf(sub, sizeof(sub), "Pages load faster. From the next start");
			break;
		case SET_LAUNCHER:
			snprintf(sub, sizeof(sub), launcher_at_start ? "Opens first, from the next start" :
								  "Straight into the browser");
			break;
		default:
			snprintf(sub, sizeof(sub), "See the first-start tour again");
		}
		text(x + 36, y + 28, 20, TEXT, LEFT, titles[i]);
		text(x + 36, y + 49, 15, TEXT_DIM, LEFT, sub);
		if (i == SET_POINTER || i == SET_SCROLL)
			level_value(y + 4, i == SET_POINTER ? pointer_level : scroll_level);
		else if (i == SET_KEYBOARD) {
			int cy = y + 31;

			chevron(r, cy, 1, TEXT_DIM);
			text(r - 16, cy + 7, 19, TEXT, RIGHT, keyboard_top ? "Top" : "Bottom");
			chevron(r - 32 - text_width(keyboard_top ? "Top" : "Bottom", 19), cy, -1, TEXT_DIM);
		} else if (i == SET_LAUNCHER || i == SET_ADBLOCK)
			toggle(r - 50, y + 17, i == SET_LAUNCHER ? launcher_at_start : adblock);
		else
			button(r - 88, y + 14, 88, "Show", settings_focus == i, 610);
	}
	hints(x + SHEET_W / 2, H - 24, 2, keys, labels);
}

static int settings_back(void)
{
	settings_open = 0;
	focus = R_SETTINGS;
	draw();
	return OVERLAY_NONE;
}

/* Row i changed, step -1 or 1 (A: 1). */
static int settings_change(int i, int step)
{
	switch (i) {
	case SET_POINTER:
		pointer_level = pointer_level + step < 1 ? 1 : pointer_level + step > 10 ? 10 : pointer_level + step;
		break;
	case SET_SCROLL:
		scroll_level = scroll_level + step < 1 ? 1 : scroll_level + step > 10 ? 10 : scroll_level + step;
		break;
	case SET_KEYBOARD:
		keyboard_top = !keyboard_top;
		break;
	case SET_LAUNCHER:
		launcher_at_start = !launcher_at_start;
		break;
	case SET_ADBLOCK:
		adblock = !adblock;
		break;
	case SET_TUTORIAL:
		settings_open = 0;
		tour_restart();
		return OVERLAY_NONE;
	}
	settings_save();
	draw();
	return OVERLAY_NONE;
}

static int settings_pad(uint64_t down)
{
	if (down & HidNpadButton_Plus)
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_B)
		return settings_back();
	if (down & HidNpadButton_A)
		return settings_change(settings_focus, 1);
	if (down & (HidNpadButton_AnyLeft | HidNpadButton_AnyRight)) {
		if (settings_focus != SET_TUTORIAL)
			return settings_change(settings_focus, (down & HidNpadButton_AnyLeft) ? -1 : 1);
		return OVERLAY_NONE;
	}
	if (down & (HidNpadButton_AnyUp | HidNpadButton_StickRUp))
		settings_focus = (settings_focus + SET_ROWS - 1) % SET_ROWS;
	else if (down & (HidNpadButton_AnyDown | HidNpadButton_StickRDown))
		settings_focus = (settings_focus + 1) % SET_ROWS;
	else
		return OVERLAY_NONE;
	draw();
	return OVERLAY_NONE;
}

static int settings_touch(int x, int y)
{
	int id = spot_at(x, y);

	if (x < SHEET_X)
		return settings_back();
	if (id == 610)
		return settings_change(SET_TUTORIAL, 1);
	if (id >= 600 && id < 600 + SET_ROWS) {
		settings_focus = id - 600;
		/* The speeds: the left half of the row slower, the right faster. */
		if (settings_focus == SET_POINTER || settings_focus == SET_SCROLL)
			return settings_change(settings_focus, x < right_edge() - 80 ? -1 : 1);
		if (settings_focus != SET_TUTORIAL)
			return settings_change(settings_focus, 1);
		draw();
	}
	return OVERLAY_NONE;
}

/* ---------- the keyboard (NX2) ----------
 *
 * Over the page, which stays seen and takes touches outside it: each key
 * goes to the page as it is pressed (OVERLAY_TYPE, OVERLAY_PRESS), the way a
 * keyboard's would. SteamOS's look, across the whole screen, in the theme's
 * colours (Steam's own in the Steam theme), its keys on a straight grid. The
 * pad moves between the keys, keeping to its column going up and down; Y is
 * Backspace, X Space, ZL Shift, the left stick pressed Caps Lock, ZR Enter,
 * L and R the text cursor, + moves the keyboard and B hides it.
 */

enum { K_CHAR, K_BACK, K_TAB, K_CAPS, K_ENTER, K_SHIFT, K_COPY, K_SPACE, K_LEFT, K_UP, K_DOWN, K_RIGHT,
       K_PASTE, K_MOVE };

struct kb_key {
	const char *ch, *sh;   /* K_CHAR: what it types, and with Shift or Caps */
	float w;               /* in keys; 15 make a row */
	int kind;
};

#define KB_ROWS 5
#define KB_COLS 16
/* A straight grid of 14 columns, every key one or more whole columns: up
 * and down stay in the same column. */
#define KB_UNITS 14
static const struct kb_key kb_layout[KB_ROWS][KB_COLS] = {
	{ { "`", "~", 1, 0 }, { "1", "!", 1, 0 }, { "2", "@", 1, 0 }, { "3", "#", 1, 0 }, { "4", "$", 1, 0 },
	  { "5", "%", 1, 0 }, { "6", "^", 1, 0 }, { "7", "&", 1, 0 }, { "8", "*", 1, 0 }, { "9", "(", 1, 0 },
	  { "0", ")", 1, 0 }, { "-", "_", 1, 0 }, { "=", "+", 1, 0 }, { NULL, NULL, 1, K_BACK } },
	{ { NULL, NULL, 1, K_TAB }, { "q", "Q", 1, 0 }, { "w", "W", 1, 0 }, { "e", "E", 1, 0 },
	  { "r", "R", 1, 0 }, { "t", "T", 1, 0 }, { "y", "Y", 1, 0 }, { "u", "U", 1, 0 }, { "i", "I", 1, 0 },
	  { "o", "O", 1, 0 }, { "p", "P", 1, 0 }, { "[", "{", 1, 0 }, { "]", "}", 1, 0 }, { "\\", "|", 1, 0 } },
	{ { NULL, NULL, 1, K_CAPS }, { "a", "A", 1, 0 }, { "s", "S", 1, 0 }, { "d", "D", 1, 0 },
	  { "f", "F", 1, 0 }, { "g", "G", 1, 0 }, { "h", "H", 1, 0 }, { "j", "J", 1, 0 }, { "k", "K", 1, 0 },
	  { "l", "L", 1, 0 }, { ";", ":", 1, 0 }, { "'", "\"", 1, 0 }, { NULL, NULL, 2, K_ENTER } },
	{ { NULL, NULL, 1, K_SHIFT }, { "z", "Z", 1, 0 }, { "x", "X", 1, 0 }, { "c", "C", 1, 0 },
	  { "v", "V", 1, 0 }, { "b", "B", 1, 0 }, { "n", "N", 1, 0 }, { "m", "M", 1, 0 }, { ",", "<", 1, 0 },
	  { ".", ">", 1, 0 }, { "/", "?", 1, 0 }, { NULL, NULL, 3, K_SHIFT } },
	/* Up and Down one above the other, in one column. */
	{ { NULL, NULL, 1, K_COPY }, { " ", " ", 6, K_SPACE }, { NULL, NULL, 1, K_LEFT },
	  { NULL, NULL, 1, K_UP }, { NULL, NULL, 0, K_DOWN }, { NULL, NULL, 1, K_RIGHT },
	  { NULL, NULL, 2, K_PASTE }, { NULL, NULL, 2, K_MOVE } },
};
static int kb_row_len[KB_ROWS] = { 14, 14, 13, 12, 8 };
/* Where across the pad is, kept while moving up and down. */
static int kb_gx = -1;

static int kb_top, kb_shift, kb_caps, kb_row = 2, kb_col = 5, kb_key_code;
static char kb_typed[8];

#define KB_PAD 4
#define KB_GAP 4
#define KB_KEY_H 54
#define KB_W W
#define KB_H (KB_PAD * 2 + KB_ROWS * KB_KEY_H + (KB_ROWS - 1) * KB_GAP)

static int kb_y(void)
{
	return kb_top ? 0 : H - KB_H;
}

/* Key (row, col): where it is. */
static void kb_rect(int row, int col, int *x, int *y, int *w, int *h)
{
	float unit = (W - 2 * KB_PAD + KB_GAP) / (float)KB_UNITS, at = 0;
	const struct kb_key *k = &kb_layout[row][col];

	for (int i = 0; i < col; i++)
		at += kb_layout[row][i].w;
	if (k->kind == K_DOWN)
		at -= kb_layout[row][col - 1].w;   /* under Up */
	*x = KB_PAD + (int)(at * unit + 0.5f);
	*y = kb_y() + KB_PAD + row * (KB_KEY_H + KB_GAP);
	*w = col == kb_row_len[row] - 1 ? W - KB_PAD - *x : (int)((at + (k->w ? k->w : 1)) * unit + 0.5f) - KB_GAP - (int)(at * unit + 0.5f);
	*h = KB_KEY_H;
	if (k->kind == K_UP || k->kind == K_DOWN) {
		*h = (KB_KEY_H - KB_GAP) / 2;
		if (k->kind == K_DOWN)
			*y += KB_KEY_H - *h;
	}
}

static int kb_shifted(void)
{
	return kb_shift || kb_caps;
}

static const char *kb_char(const struct kb_key *k, char *out)
{
	snprintf(out, 4, "%s", kb_shifted() ? k->sh : k->ch);
	return out;
}

/* A pad button: a circle for a face button, a pill for the rest, its left
 * end at x, centred on y. Its width. */
static int kb_glyph(int x, int y, const char *b, uint32_t bg, uint32_t fg)
{
	if (!b[1]) {
		circle(x + 11, y, 11, bg);
		text(x + 11, y + 5, 14, fg, CENTER, b);
		return 22;
	}
	int w = text_width(b, 12) + 12;

	rrect(x, y - 9, w, 18, 5, bg);
	text(x + w / 2, y + 4, 12, fg, CENTER, b);
	return w;
}

static void draw_keyboard(void)
{
	int steam = !strcmp(themes[theme].name, "Steam");
	uint32_t frame = steam ? RGB(0x0D, 0x11, 0x16) : mix(SURFACE, RGB(0, 0, 0), 70);
	uint32_t key = steam ? RGB(0x23, 0x29, 0x31) : SURFACE_HI;
	uint32_t ink = steam ? RGB(0xFF, 0xFF, 0xFF) : TEXT, faint = steam ? RGB(0x9A, 0xA2, 0xAD) : TEXT_DIM;
	uint32_t sel = steam ? RGB(0xFF, 0xFF, 0xFF) : TEXT, sel_ink = steam ? RGB(0x0D, 0x11, 0x16) : SURFACE;
	uint32_t lit = steam ? RGB(0x3D, 0x6E, 0x9C) : mix(SURFACE_HI, ACCENT, 110);
	int y0 = kb_y();
	char c[4];

	dim = 0;
	begin_picture();
	dim = 0x99000000u;
	rrect(0, y0, W, KB_H, 0, frame);
	for (int row = 0; row < KB_ROWS; row++)
		for (int col = 0; col < kb_row_len[row]; col++) {
			const struct kb_key *k = &kb_layout[row][col];
			int x, y, w, h, on = row == kb_row && col == kb_col, cx, cy;
			uint32_t bg = key, fg = ink, dimmed = faint;

			kb_rect(row, col, &x, &y, &w, &h);
			if ((k->kind == K_SHIFT && kb_shift) || (k->kind == K_CAPS && kb_caps))
				bg = lit;
			if (on) {
				bg = sel;
				fg = dimmed = sel_ink;
			}
			uint32_t gbg = on ? sel_ink : ink, gfg = on ? sel : frame;

			rrect(x, y, w, h, 4, bg);
			spot(x, y, w, h, 500 + row * KB_COLS + col);
			cx = x + w / 2;
			cy = y + h / 2;
			switch (k->kind) {
			case K_CHAR:
				if (k->ch[0] >= 'a' && k->ch[0] <= 'z') {
					text(cx, cy + 8, 22, fg, CENTER, kb_char(k, c));
				} else {
					/* The other sign small above, as on the keys
					 * themselves; the one it types now bright. */
					text(cx, cy - 4, 16, kb_shifted() ? fg : dimmed, CENTER, k->sh);
					text(cx, cy + 18, 21, kb_shifted() ? dimmed : fg, CENTER, k->ch);
				}
				break;
			case K_BACK:
				kb_glyph(x + 10, cy - 12, "Y", gbg, gfg);
				text(x + w - 10, cy + 20, 15, fg, RIGHT, "Backspace");
				break;
			case K_TAB:
				text(x + 12, cy + 20, 16, fg, LEFT, "Tab");
				break;
			case K_CAPS:
				text(x + 12, cy + 20, 16, fg, LEFT, "Caps");
				kb_glyph(x + w - 12 - text_width("LS", 12) - 12, cy - 12, "LS", gbg, gfg);
				break;
			case K_ENTER:
				text(x + w - 14, cy + 20, 16, fg, RIGHT, "Enter");
				kb_glyph(x + 12, cy - 12, "ZR", gbg, gfg);
				break;
			case K_SHIFT:
				if (col == 0) {
					text(x + 12, cy + 20, 16, fg, LEFT, "Shift");
					kb_glyph(x + w - 12 - text_width("ZL", 12) - 12, cy - 12, "ZL", gbg, gfg);
				} else {
					text(x + w - 14, cy + 20, 16, fg, RIGHT, "Shift");
					kb_glyph(x + 12, cy - 12, "ZL", gbg, gfg);
				}
				break;
			case K_COPY:
				text(cx, cy + 6, 17, fg, CENTER, "Copy");
				break;
			case K_SPACE:
				kb_glyph(x + 14, cy + 12, "X", gbg, gfg);
				break;
			case K_LEFT:
			case K_RIGHT:
				chevron(cx + (k->kind == K_LEFT ? -3 : 3), cy, k->kind == K_LEFT ? -1 : 1, fg);
				kb_glyph(x + w - 4 - 22, y + 15, k->kind == K_LEFT ? "L" : "R", on ? sel_ink : faint, on ? sel : frame);
				break;
			case K_UP:
			case K_DOWN: {
				int d = k->kind == K_UP ? -1 : 1;

				line(cx - 7, cy - d * 3, cx, cy + d * 4, 1.3f, fg);
				line(cx, cy + d * 4, cx + 7, cy - d * 3, 1.3f, fg);
				break;
			}
			case K_PASTE:
				text(cx, cy + 6, 17, fg, CENTER, "Paste");
				break;
			case K_MOVE:
				/* Up or down: to the other half of the screen. */
				text(cx + 12, cy + 6, 17, fg, CENTER, "Move");
				kb_glyph(cx - 44, cy, "+", gbg, gfg);
				break;
			}
		}
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

void overlay_keyboard_open(void)
{
	if (!buffers_ready())
		return;
	settings_load();
	open_now = themes_open = settings_open = 0;
	if (!kb_open)
		kb_top = keyboard_top;
	kb_open = 1;
	draw_keyboard();
}

int overlay_keyboard_is_open(void)
{
	return kb_open;
}

const char *overlay_typed(void)
{
	return kb_typed;
}

int overlay_key(void)
{
	return kb_key_code;
}

static int kb_hide(void)
{
	kb_open = 0;
	__atomic_store_n(&shown, NULL, __ATOMIC_SEQ_CST);
	return OVERLAY_NONE;
}

static int kb_press_code(int code)
{
	kb_key_code = code;
	return OVERLAY_PRESS;
}

static int kb_press(int row, int col)
{
	const struct kb_key *k = &kb_layout[row][col];
	char c[4];

	switch (k->kind) {
	case K_CHAR:
	case K_SPACE:
		snprintf(kb_typed, sizeof(kb_typed), "%s", k->kind == K_SPACE ? " " : kb_char(k, c));
		if (kb_shift) {
			kb_shift = 0;   /* for one key; Caps stays */
			draw_keyboard();
		}
		return OVERLAY_TYPE;
	case K_BACK:
		return kb_press_code(14);
	case K_TAB:
		return kb_press_code(15);
	case K_ENTER:
		return kb_press_code(28);
	case K_LEFT:
		return kb_press_code(105);
	case K_RIGHT:
		return kb_press_code(106);
	case K_UP:
		return kb_press_code(103);
	case K_DOWN:
		return kb_press_code(108);
	case K_COPY:
		return kb_press_code(0x1000 | 46);   /* Ctrl+C */
	case K_PASTE:
		return kb_press_code(0x1000 | 47);   /* Ctrl+V */
	case K_SHIFT:
		kb_shift = !kb_shift;
		break;
	case K_CAPS:
		kb_caps = !kb_caps;
		kb_shift = 0;
		break;
	case K_MOVE:
		kb_top = !kb_top;
		break;
	}
	draw_keyboard();
	return OVERLAY_NONE;
}

static int kb_center(int row, int col)
{
	int x, y, w, h;

	kb_rect(row, col, &x, &y, &w, &h);
	/* A wide key's first column: the column kept. */
	int unit = (int)((W - 2 * KB_PAD + KB_GAP) / (float)KB_UNITS) - KB_GAP;

	return x + (w < unit ? w : unit) / 2;
}

/* To the row above or below: the key under the place across kept. */
static void kb_move_row(int to)
{
	if (kb_gx < 0)
		kb_gx = kb_center(kb_row, kb_col);
	for (int col = 0; col < kb_row_len[to]; col++) {
		int x, y, w, h;

		kb_rect(to, col, &x, &y, &w, &h);
		if (kb_gx < x + w + KB_GAP || col == kb_row_len[to] - 1) {
			kb_row = to;
			kb_col = col;
			return;
		}
	}
}

static void kb_step(int dir)
{
	int len = kb_row_len[kb_row], next = (kb_col + dir + len) % len;
	const struct kb_key *row = kb_layout[kb_row];

	/* Up and Down are one place: across goes past the other one. */
	if (dir > 0 && row[next].kind == K_DOWN)
		next = (next + 1) % len;
	if (dir < 0 && row[kb_col].kind == K_DOWN)
		next = (next - 1 + len) % len;
	else if (dir < 0 && row[next].kind == K_DOWN)
		next = (next - 1 + len) % len;
	kb_col = next;
	kb_gx = kb_center(kb_row, kb_col);
}

static int kb_pad(uint64_t down)
{
	const struct kb_key *k = &kb_layout[kb_row][kb_col];

	/* NX2: Y opens the keyboard (host_nx.c); B hides it, and Y is Backspace. */
	if (down & (HidNpadButton_Minus | HidNpadButton_B))
		return kb_hide();
	if (down & HidNpadButton_Plus) {
		kb_top = !kb_top;
		draw_keyboard();
		return OVERLAY_NONE;
	}
	if (down & HidNpadButton_A)
		return kb_press(kb_row, kb_col);
	if (down & HidNpadButton_Y)
		return kb_press_code(14);
	if (down & HidNpadButton_X)
		return kb_press(4, 1);   /* Space */
	if (down & HidNpadButton_ZR)
		return kb_press_code(28);
	if (down & HidNpadButton_L)
		return kb_press_code(105);
	if (down & HidNpadButton_R)
		return kb_press_code(106);
	if (down & HidNpadButton_ZL)
		kb_shift = !kb_shift;
	else if (down & HidNpadButton_StickL) {
		kb_caps = !kb_caps;
		kb_shift = 0;
	} else if (down & HidNpadButton_AnyLeft)
		kb_step(-1);
	else if (down & HidNpadButton_AnyRight)
		kb_step(1);
	else if ((down & HidNpadButton_AnyUp) && k->kind == K_DOWN)
		kb_col--;
	else if ((down & HidNpadButton_AnyDown) && k->kind == K_UP)
		kb_col++;
	else if (down & HidNpadButton_AnyUp)
		kb_move_row((kb_row + KB_ROWS - 1) % KB_ROWS);
	else if (down & HidNpadButton_AnyDown)
		kb_move_row((kb_row + 1) % KB_ROWS);
	else
		return OVERLAY_NONE;
	draw_keyboard();
	return OVERLAY_NONE;
}

static int kb_touch(int x, int y)
{
	int id = spot_at(x, y);

	if (id >= 500 && id < 500 + KB_ROWS * KB_COLS) {
		kb_row = (id - 500) / KB_COLS;
		kb_col = (id - 500) % KB_COLS;
		kb_gx = kb_center(kb_row, kb_col);
		draw_keyboard();
		return kb_press(kb_row, kb_col);
	}
	return OVERLAY_NONE;
}

/* Whether a finger put down at (x, y) is ours: with the keyboard alone open,
 * only on it; the page has the rest. */
int overlay_takes_touch(int x, int y)
{
	if (kb_open && !(open_now || tut || picker_open || downloads_open || confirm_open || home_open || site_open))
		return y >= kb_y() && y < kb_y() + KB_H && x >= (W - KB_W) / 2 && x < (W + KB_W) / 2;
	return overlay_is_open();
}

/* ---------- a website's tile in hbmenu (NX2) ----------
 *
 * Home's "Add to hbmenu": while the page is asked for its address, name and
 * an icon (cdp.c), "Making the tile..."; then the tile as hbmenu will show
 * it, Full screen to choose, Add or Cancel; then where it went. The host
 * writes it (nx2_forwarder.c).
 */

#define SITE_W 760
#define SITE_H 400
static int site_focus, site_full, site_tv, site_yt;   /* site_open: 1 asking, 2 ready, 3 done, 4 failed */
/* site_focus: 0 Full screen, 1 YouTube's TV version (YouTube only), 2 Add, 3 Cancel. */
static char site_name[64], site_url[600], site_message[300];
static uint32_t site_icon[256 * 256];
static int site_has_icon;

static void draw_site(void)
{
	int x = (W - SITE_W) / 2, y = (H - SITE_H) / 2, isz = 168;
	static const char *const keys[] = { "A", "B" }, *const labels[] = { "Select", "Cancel" };

	begin_picture();
	rrect(x, y, SITE_W, SITE_H, 28, SURFACE);
	text(x + 40, y + 58, 28, TEXT, LEFT, "Add to hbmenu");
	if (site_open == 1) {
		text(x + 40, y + 120, 20, TEXT_DIM, LEFT, "Making the tile for this page...");
		hints(x + SITE_W / 2, y + SITE_H - 30, 1, keys + 1, labels + 1);
	} else if (site_open >= 3) {
		const char *m = site_message;
		int ly = y + 120;

		while (*m) {   /* its lines */
			char l[160];
			int n = strcspn(m, "\n");

			snprintf(l, sizeof(l), "%.*s", n, m);
			text(x + 40, ly, 20, site_open == 3 ? TEXT : TEXT_DIM, LEFT, l);
			ly += 32;
			m += n + (m[n] == '\n');
		}
		rrect(x + SITE_W - 40 - 160, y + SITE_H - 90, 160, 50, 25, ACCENT);
		text(x + SITE_W - 40 - 80, y + SITE_H - 57, 22, ACCENT_DARK, CENTER, "OK");
		spot(x + SITE_W - 40 - 160, y + SITE_H - 90, 160, 50, 802);
	} else {
		int ix = x + 40, iy = y + 96, tx = ix + isz + 32, tw = SITE_W - (tx - x) - 40;

		/* The tile, as hbmenu shows it. */
		if (site_has_icon) {
			int size = px(isz), x0 = px(ix), y0 = px(iy);

			for (int j = 0; j < size; j++)
				for (int i = 0; i < size; i++)
					blend_px(x0 + i, y0 + j, site_icon[(j * 256 / size) * 256 + i * 256 / size], 255);
		} else {
			rrect(ix, iy, isz, isz, 0, SURFACE_HI);
		}
		text(tx, iy + 30, 24, TEXT, LEFT, fit(site_name, 24, tw));
		text(tx, iy + 60, 16, TEXT_DIM, LEFT, fit(site_url, 16, tw));
		/* Full screen, and for YouTube its TV version: switches. */
		for (int k = 0; k < 1 + site_yt; k++) {
			int on = site_focus == k, sy = iy + 84 + k * 58, val = k ? site_tv : site_full;

			if (on)
				rrect(tx - 12, sy - 4, tw + 12, 52, 12, SURFACE_HI);
			text(tx, sy + 30, 19, TEXT, LEFT, k ? "YouTube's TV version (faster)" : "Open full screen");
			rrect(tx + tw - 64, sy + 10, 52, 28, 14, val ? ACCENT : BUTTON);
			circle(val ? tx + tw - 26 : tx + tw - 50, sy + 24, 10, val ? ACCENT_DARK : TEXT_DIM);
			spot(tx - 12, sy - 4, tw + 12, 52, k ? 801 : 800);
		}
		for (int i = 0; i < 2; i++) {
			int bw = 200, bx = x + SITE_W - 40 - (2 - i) * (bw + 16) + 16, by = y + SITE_H - 90;
			int on = site_focus == 2 + i;

			rrect(bx, by, bw, 50, 25, on ? ACCENT : BUTTON);
			text(bx + bw / 2, by + 33, 22, on ? ACCENT_DARK : TEXT, CENTER, i ? "Cancel" : "Add");
			spot(bx, by, bw, 50, 803 + i);
		}
	}
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

static void site_open_card(void)
{
	if (!buffers_ready())
		return;
	open_now = themes_open = settings_open = home_open = 0;
	site_open = 1;
	site_has_icon = 0;
	site_full = site_tv = site_yt = 0;
	draw_site();
}

void overlay_site_ready(const char *name, const char *url, const uint8_t *icon)
{
	if (site_open != 1)
		return;   /* cancelled meanwhile */
	snprintf(site_name, sizeof(site_name), "%s", name);
	snprintf(site_url, sizeof(site_url), "%s", url);
	site_has_icon = icon != NULL;
	if (icon)
		memcpy(site_icon, icon, sizeof(site_icon));
	site_yt = strstr(url, "youtube.com/") != NULL;
	site_open = 2;
	site_focus = 2;   /* Add */
	draw_site();
}

void overlay_site_result(int ok, const char *message)
{
	if (!site_open)
		return;
	snprintf(site_message, sizeof(site_message), "%s", message);
	site_open = ok ? 3 : 4;
	draw_site();
}

const char *overlay_site_colour(void)
{
	static char css[8];

	snprintf(css, sizeof(css), "#%02x%02x%02x", SURFACE_HI & 0xFF, SURFACE_HI >> 8 & 0xFF, SURFACE_HI >> 16 & 0xFF);
	return css;
}

const char *overlay_site_name(void)
{
	return site_name;
}

int overlay_site_full(void)
{
	return site_full;
}

int overlay_site_tv(void)
{
	return site_yt && site_tv;
}

static int site_close(void)
{
	site_open = 0;
	__atomic_store_n(&shown, NULL, __ATOMIC_SEQ_CST);
	return OVERLAY_CLOSE;
}

static int site_pick(int what)
{
	switch (what) {
	case 0:
	case 1:
		if (what)
			site_tv = !site_tv;
		else
			site_full = !site_full;
		site_focus = what;
		draw_site();
		return OVERLAY_NONE;
	case 2:
		return OVERLAY_SITE_ADD;
	default:
		return site_close();
	}
}

static int site_pad(uint64_t down)
{
	if (down & (HidNpadButton_B | HidNpadButton_Plus))
		return site_close();
	if (site_open != 2)
		return (down & HidNpadButton_A) && site_open >= 3 ? site_close() : OVERLAY_NONE;
	if (down & HidNpadButton_A)
		return site_pick(site_focus);
	if (down & HidNpadButton_AnyUp)
		site_focus = site_focus >= 2 ? site_yt : 0;
	else if (down & HidNpadButton_AnyDown)
		site_focus = site_focus == 0 && site_yt ? 1 : site_focus < 2 ? 2 : site_focus;
	else if ((down & HidNpadButton_AnyLeft) && site_focus == 3)
		site_focus = 2;
	else if ((down & HidNpadButton_AnyRight) && site_focus == 2)
		site_focus = 3;
	else
		return OVERLAY_NONE;
	draw_site();
	return OVERLAY_NONE;
}

static int site_touch(int x, int y)
{
	int id = spot_at(x, y);

	if (site_open >= 3)
		return id == 802 ? site_close() : OVERLAY_NONE;
	if (site_open == 2 && id >= 800 && id != 802 && id <= 804)
		return site_pick(id < 802 ? id - 800 : id - 801);
	return OVERLAY_NONE;
}

/* ---------- Home (NX2): the launcher's home, in the browser ---------- */

#define HOME_APPS 6
#define HOME_SITES 7
/* NX2: Quit is the menu's Leave row; its place is Add to hbmenu. */
enum { H_NEW_TAB, H_YOUTUBE, H_DOWNLOADS, H_TUTORIAL, H_SETTINGS, H_ADD };
static const char *const home_names[HOME_APPS] = { "New tab", "YouTube", "Downloads", "Tutorial", "Settings",
						    "Add to hbmenu" };
static struct home_site {
	char name[64], url[512];
} home_sites[HOME_SITES];
static int home_site_count, home_focus;
static char home_url[600];

static void home_load_sites(void)
{
	FILE *f = fopen("sdmc:/switch/ounceweb/sites.ini", "r");
	char l[700];

	home_site_count = 0;
	while (f && home_site_count < HOME_SITES && fgets(l, sizeof(l), f)) {
		char *name = strtok(l, "\t\r\n"), *url = strtok(NULL, "\t\r\n");

		if (!name || !url)
			continue;
		snprintf(home_sites[home_site_count].name, sizeof(home_sites[0].name), "%s", name);
		snprintf(home_sites[home_site_count].url, sizeof(home_sites[0].url), "%s", url);
		home_site_count++;
	}
	if (f)
		fclose(f);
}

static void home_icon(int i, int cx, int cy, uint32_t plate)
{
	uint32_t c = ACCENT;

	switch (i) {
	case H_NEW_TAB:
		line(cx - 14, cy, cx + 14, cy, 2, c);
		line(cx, cy - 14, cx, cy + 14, 2, c);
		break;
	case H_YOUTUBE:
		rrect(cx - 20, cy - 14, 40, 28, 8, c);
		line(cx - 4, cy - 7, cx - 4, cy + 7, 1.6f, plate);
		line(cx - 4, cy - 7, cx + 8, cy, 1.6f, plate);
		line(cx - 4, cy + 7, cx + 8, cy, 1.6f, plate);
		circle(cx, cy, 3, plate);
		break;
	case H_DOWNLOADS:
		line(cx, cy - 16, cx, cy + 5, 2, c);
		line(cx - 9, cy - 3, cx, cy + 6, 2, c);
		line(cx + 9, cy - 3, cx, cy + 6, 2, c);
		line(cx - 15, cy + 15, cx + 15, cy + 15, 2, c);
		break;
	case H_TUTORIAL:
		circle(cx, cy, 18, c);
		circle(cx, cy, 15, plate);
		text(cx, cy + 8, 22, c, CENTER, "?");
		break;
	case H_SETTINGS:
		for (int k = 0; k < 3; k++) {
			int y = cy - 11 + k * 11, kx = cx + (k == 1 ? 7 : -7);

			line(cx - 16, y, cx + 16, y, 1.5f, c);
			circle(kx, y, 5, c);
			circle(kx, y, 2.2f, plate);
		}
		break;
	case H_ADD:   /* a tile, and a plus on its corner */
		rrect(cx - 18, cy - 16, 30, 30, 8, c);
		rrect(cx - 15, cy - 13, 24, 24, 6, plate);
		circle(cx + 12, cy + 12, 11, c);
		line(cx + 12, cy + 6, cx + 12, cy + 18, 2, plate);
		line(cx + 6, cy + 12, cx + 18, cy + 12, 2, plate);
		break;
	}
}

static void home_tile(int x, int y, int w, int h, int on, int id, const char *name)
{
	uint32_t card = on ? SURFACE_HI : SURFACE;
	int size = 17;

	if (on)
		rrect(x - 3, y - 3, w + 6, h + 6, 19, ACCENT);
	rrect(x, y, w, h, 16, card);
	while (size > 13 && text_width(name, size) > w - 14)
		size--;
	text(x + w / 2, y + h - 20, size, on ? TEXT : TEXT_DIM, CENTER, name);
	spot(x, y, w, h, id);
}

static void draw_home(void)
{
	int x = 24, y = 24, w = W - 48, h = H - 48, narrow = W < 900;
	int cols = narrow ? 3 : HOME_APPS, tw = (w - 64 - (cols - 1) * 14) / cols, th = 128;
	static const char *const keys[] = { "A", "B" }, *const labels[] = { "Open", "Back" };

	begin_picture();
	rrect(x, y, w, h, 20, mix(SURFACE, RGB(0, 0, 0), 40));
	logo(x + 56, y + 52, 26);
	text(x + 92, y + 50, 24, TEXT, LEFT, "OunceWEB");
	text(x + 92, y + 72, 15, TEXT_DIM, LEFT, "Home");
	/* The address bar, as a button: there with the keyboard. */
	{
		int bx = x + 32, by = y + 104, bw = w - 64, on = home_focus == 0;

		if (on)
			rrect(bx - 3, by - 3, bw + 6, 62, 17, ACCENT);
		rrect(bx, by, bw, 56, 14, on ? SURFACE_HI : SURFACE);
		circle(bx + 36, by + 26, 9, TEXT_DIM);
		circle(bx + 36, by + 26, 6.5f, on ? SURFACE_HI : SURFACE);
		line(bx + 43, by + 33, bx + 50, by + 40, 1.8f, TEXT_DIM);
		text(bx + 70, by + 36, 20, TEXT_DIM, LEFT, "Search or type a web address");
		spot(bx, by, bw, 56, 700);
	}
	for (int i = 0; i < HOME_APPS; i++) {
		int tx = x + 32 + i % cols * (tw + 14), ty = y + 186 + i / cols * (th + 14);
		uint32_t plate;

		home_tile(tx, ty, tw, th, home_focus == 1 + i, 701 + i, home_names[i]);
		plate = mix(home_focus == 1 + i ? SURFACE_HI : SURFACE, mix(SURFACE, RGB(0, 0, 0), 40), 110);
		rrect(tx + tw / 2 - 32, ty + 14, 64, 64, 16, plate);
		home_icon(i, tx + tw / 2, ty + 46, plate);
	}
	{
		int sy = y + 186 + (HOME_APPS + cols - 1) / cols * (th + 14) + 24;
		int scols = narrow ? 3 : HOME_SITES, sw = (w - 64 - (scols - 1) * 14) / scols;

		text(x + 32, sy, 18, TEXT, LEFT, "My sites");
		if (!home_site_count)
			text(x + 32, sy + 34, 16, TEXT_DIM, LEFT, "None yet: add them in the launcher's My sites.");
		for (int i = 0; i < home_site_count; i++) {
			int tx = x + 32 + i % scols * (sw + 14), ty = sy + 16 + i / scols * 112, on = home_focus == 1 + HOME_APPS + i;
			char first[8];

			home_tile(tx, ty, sw, 100, on, 710 + i, home_sites[i].name);
			snprintf(first, sizeof(first), "%c", home_sites[i].name[0]);
			if (first[0] >= 'a' && first[0] <= 'z')
				first[0] += 'A' - 'a';
			circle(tx + sw / 2, ty + 36, 22, themes[(i * 2 + 1) % THEMES].accent);
			text(tx + sw / 2, ty + 45, 22, RGB(0xFF, 0xFF, 0xFF), CENTER, first);
		}
	}
	hints(x + w / 2, y + h - 20, 2, keys, labels);
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

void overlay_home_open(void)
{
	if (!buffers_ready())
		return;
	open_now = themes_open = settings_open = 0;
	home_load_sites();
	home_open = 1;
	home_focus = 0;
	draw_home();
}

const char *overlay_url(void)
{
	return home_url;
}

static void site_open_card(void);

static int home_choose(int i)
{
	if (i == 0) {
		home_open = 0;
		overlay_keyboard_open();
		return OVERLAY_ADDRESS;
	}
	if (i > HOME_APPS) {
		snprintf(home_url, sizeof(home_url), "%s", home_sites[i - 1 - HOME_APPS].url);
		return OVERLAY_GO;
	}
	switch (i - 1) {
	case H_NEW_TAB:
		snprintf(home_url, sizeof(home_url), "chrome://new-tab-page/");
		return OVERLAY_GO;
	case H_YOUTUBE:
		snprintf(home_url, sizeof(home_url), "https://www.youtube.com/");
		return OVERLAY_GO;
	case H_DOWNLOADS:
		home_open = 0;
		overlay_downloads_open();
		return OVERLAY_NONE;
	case H_TUTORIAL:
		home_open = 0;
		tour_restart();
		return OVERLAY_NONE;
	case H_SETTINGS:
		home_open = 0;
		open_now = 1;
		settings_open = 1;
		settings_focus = 0;
		draw();
		return OVERLAY_NONE;
	case H_ADD:
		home_open = 0;
		site_open_card();
		return OVERLAY_SITE_ASK;
	}
	return OVERLAY_NONE;
}

static int home_pad(uint64_t down)
{
	int cols = W < 900 ? 3 : HOME_APPS, scols = W < 900 ? 3 : HOME_SITES;
	int last = HOME_APPS + home_site_count;

	if (down & HidNpadButton_Plus)
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_B) {
		home_open = 0;
		open_now = 1;
		focus = R_HOME;
		draw();
		return OVERLAY_NONE;
	}
	if (down & HidNpadButton_A)
		return home_choose(home_focus);
	if (down & HidNpadButton_AnyLeft)
		home_focus = home_focus > 1 ? home_focus - 1 : home_focus;
	else if (down & HidNpadButton_AnyRight)
		home_focus = home_focus && home_focus < last ? home_focus + 1 : home_focus;
	else if (down & HidNpadButton_AnyDown) {
		if (!home_focus)
			home_focus = 1;
		else if (home_focus <= HOME_APPS)
			home_focus = home_focus + cols <= HOME_APPS ? home_focus + cols :
				     home_site_count ? HOME_APPS + 1 : home_focus;
		else if (home_focus + scols <= last)
			home_focus += scols;
	} else if (down & HidNpadButton_AnyUp) {
		if (home_focus > HOME_APPS)
			home_focus = home_focus - scols > HOME_APPS ? home_focus - scols : 1;
		else
			home_focus = home_focus > cols ? home_focus - cols : 0;
	} else
		return OVERLAY_NONE;
	draw_home();
	return OVERLAY_NONE;
}

static int home_touch(int x, int y)
{
	int id = spot_at(x, y);

	if (id == 700)
		return home_choose(0);
	if (id > 700 && id <= 700 + HOME_APPS)
		return home_choose(id - 700);
	if (id >= 710 && id < 710 + home_site_count)
		return home_choose(1 + HOME_APPS + id - 710);
	return OVERLAY_NONE;
}

/* ---------- the tour (NX2) ----------
 *
 * On the first start: "Press + for menu" over the page; + opens the menu,
 * and each of its rows is shown, lit, with a card beside it saying what it
 * is for; then three pages on using the browser. B or + leaves it at any
 * step. "Don't show again" (on unless turned off) writes TOUR_FILE when it
 * ends, and the tour is not shown after that; deleting the file brings it
 * back.
 */

#define TOUR_FILE "sdmc:/switch/ounceweb/tutorial-done"
#define HOWTO_PAGES 3
#define TOUR_STEPS (ROWS + HOWTO_PAGES)

static int tut_never = 1;   /* "Don't show again" */

static const char *const row_title[ROWS] = {
	"Home", "Full screen", "Screen", "Controls", "Keyboard", "Clipboard", "Downloads", "Theme", "Settings", "Leave",
};
static const char *const row_help[ROWS] = {
	[R_HOME] = "Search, your sites, YouTube, Downloads and\nSettings. Add to hbmenu gives this page its\nown tile in hbmenu.",
	[R_FULL_SCREEN] = "Hides the tabs and the address bar so the page\nfills the whole screen. Press A on this row to\nswitch it on or off.",
	[R_SCREEN] = "Turn the console on its side to read tall pages\nin portrait, its left side up. Left and right on\nthis row switch between the two.",
	[R_CONTROLS] = "What the buttons do on a page. Browser is the\nusual one; Keyboard & mouse and Controller\nare for web games.",
	[R_KEYBOARD] = "OunceWEB's keyboard: it types into the page as\nyou press the keys. Y opens it too, and Move puts\nit at the top or the bottom of the screen.",
	[R_CLIPBOARD] = "Copy the text you selected, or paste what you\ncopied where the text cursor is.",
	[R_DOWNLOADS] = "Every file you download, with its speed and\nprogress. Pause, resume or cancel them here.\nThey keep going after you close the browser.",
	[R_THEMES] = "Colours for the menus. The menu changes as you\nmove through the list, so you can try them out.",
	[R_SETTINGS] = "Pointer and scroll speed, where the keyboard\nopens, Launcher at start (the launcher before\nthe browser), and this tour again.",
	[R_QUIT] = "Closes OunceWEB and goes back to hbmenu.\nIt asks you to hold R, and hbmenu opens while\nyou hold it. Downloads keep going.",
};

static void lines(int x, int y, int size, int step, uint32_t c, int align, const char *s)
{
	char l[160];

	while (*s) {
		const char *end = strchr(s, '\n');
		int n = end ? (int)(end - s) : (int)strlen(s);

		snprintf(l, sizeof(l), "%.*s", n, s);
		text(x, y, size, c, align, l);
		y += step;
		s += n + (end ? 1 : 0);
	}
}

/* ----- pictures ----- */

#define CONSOLE_BODY RGB(0x23, 0x24, 0x28)

/* A console, held level, its middle at (cx, cy); s its size (1: 380 x 160).
 * lit: parts in the accent colour (1 the sticks, 2 A B X Y, 4 the D-pad,
 * 8 +). The screen's rectangle is returned. */
static void console_art(int cx, int cy, float s, int lit, int *sx, int *sy, int *sw, int *sh)
{
#define S(v) ((int)((v) * s + 0.5f))
	uint32_t jc = BUTTON, part = mix(BUTTON, CONSOLE_BODY, 140), stick = mix(BUTTON, CONSOLE_BODY, 90);

	rrect(cx - S(192), cy - S(80), S(80), S(160), S(36), jc);
	rrect(cx + S(112), cy - S(80), S(80), S(160), S(36), jc);
	rrect(cx - S(140), cy - S(80), S(280), S(160), S(6), CONSOLE_BODY);
	*sx = cx - S(126);
	*sy = cy - S(68);
	*sw = S(252);
	*sh = S(136);
	rrect(*sx, *sy, *sw, *sh, S(3), SURFACE);
	/* Left: -, the stick, the D-pad. */
	rrect(cx - S(170), cy - S(66), S(12), S(3), 1, part);
	circle(cx - S(160), cy - S(32), S(15), lit & 1 ? ACCENT : part);
	circle(cx - S(160), cy - S(32), S(10), lit & 1 ? mix(ACCENT, CONSOLE_BODY, 60) : stick);
	for (int i = 0; i < 4; i++)
		circle(cx - S(160) + S(13) * (i == 1) - S(13) * (i == 3), cy + S(28) - S(13) * (i == 0) + S(13) * (i == 2),
		       S(6), lit & 4 ? ACCENT : part);
	/* Right: +, A B X Y, the stick. */
	rrect(cx + S(152), cy - S(67), S(12), S(3), 1, lit & 8 ? ACCENT : part);
	rrect(cx + S(156), cy - S(71), S(3), S(12), 1, lit & 8 ? ACCENT : part);
	for (int i = 0; i < 4; i++)
		circle(cx + S(160) + S(13) * (i == 1) - S(13) * (i == 3), cy - S(28) - S(13) * (i == 0) + S(13) * (i == 2),
		       S(6), lit & 2 ? ACCENT : part);
	circle(cx + S(160), cy + S(32), S(15), lit & 1 ? ACCENT : part);
	circle(cx + S(160), cy + S(32), S(10), lit & 1 ? mix(ACCENT, CONSOLE_BODY, 60) : stick);
#undef S
}

/* A page on a little screen: the address bar (or not), a heading, text. */
static void mini_page(int x, int y, int w, int h, int bar)
{
	uint32_t t = mix(SURFACE, TEXT, 70), t2 = mix(SURFACE, TEXT, 40);
	int top = y + 10;

	if (bar) {
		rrect(x + 8, y + 8, w - 16, 14, 7, SURFACE_HI);
		top = y + 32;
	}
	rrect(x + 14, top, w * 2 / 5, 9, 4, t);
	for (int i = 0; i < 4 && top + 22 + i * 14 + 6 < y + h - 6; i++)
		rrect(x + 14, top + 22 + i * 14, w - 28 - (i % 2) * w / 5, 6, 3, t2);
}

static void power_icon(int cx, int cy, int r)
{
	circle(cx, cy, r, ACCENT);
	circle(cx, cy, r - 3, SURFACE);
	rrect(cx - 7, cy - r - 2, 14, r, 0, SURFACE);
	line(cx, cy - r - 1, cx, cy - 3, 1.6f, ACCENT);
}

/* The console turned, its left side up, the page upright on it. */
static void console_upright(int cx, int cy, float s)
{
#define S(v) ((int)((v) * s + 0.5f))
	uint32_t jc = BUTTON, part = mix(BUTTON, CONSOLE_BODY, 140);
	int sx = cx - S(44), sy = cy - S(80), sw = S(88), sh = S(160);

	/* The Joy-Con above and below, the body between. */
	rrect(cx - S(56), cy - S(126), S(112), S(64), S(30), jc);
	rrect(cx - S(56), cy + S(62), S(112), S(64), S(30), jc);
	rrect(cx - S(56), cy - S(92), S(112), S(184), S(6), CONSOLE_BODY);
	rrect(sx, sy, sw, sh, S(3), SURFACE);
	mini_page(sx, sy, sw, sh, 1);
	circle(cx - S(22), cy - S(106), S(9), part);
	circle(cx + S(22), cy + S(106), S(9), part);
	/* Turning: an arc of dots and its head. */
	for (int k = 0; k <= 10; k++) {
		float a = 3.6f + k * 0.17f;

		circle(cx + S(110) + cosf(a) * S(40), cy + sinf(a) * S(40), 2, ACCENT);
	}
	chevron(cx + S(110) + (int)(cosf(5.3f) * S(40)) + 4, cy + (int)(sinf(5.3f) * S(40)), 1, ACCENT);
#undef S
}

/* The picture for row i, in the box (x, y, w, h). */
static void row_art(int i, int x, int y, int w, int h)
{
	int sx, sy, sw, sh, cx = x + w / 2, cy = y + h / 2;
	int lit = i == R_CONTROLS ? 1 | 2 | 4 : i == R_QUIT ? 8 : 0;

	if (i == R_SCREEN) {
		console_upright(cx - 40, cy, h / 270.0f);
		return;
	}
	console_art(cx, cy, h / 200.0f, lit, &sx, &sy, &sw, &sh);
	switch (i) {
	case R_FULL_SCREEN:
		mini_page(sx, sy, sw, sh, 0);
		for (int k = 0; k < 4; k++) {
			int px0 = k & 1 ? sx + sw - 10 : sx + 10, py0 = k & 2 ? sy + sh - 10 : sy + 10;
			int dx = k & 1 ? -1 : 1, dy = k & 2 ? -1 : 1;

			line(px0, py0, px0 + dx * 16, py0, 1.8f, ACCENT);
			line(px0, py0, px0, py0 + dy * 16, 1.8f, ACCENT);
		}
		break;
	case R_SCREEN: {
		int pw2 = sh * 3 / 5, ph2 = sh - 20;

		rrect(cx - pw2 / 2, sy + 10, pw2, ph2, 6, SURFACE_HI);
		mini_page(cx - pw2 / 2, sy + 10, pw2, ph2, 1);
		for (int k = 0; k <= 12; k++) {
			float a = -1.2f + k * 0.2f;

			circle(cx + pw2 / 2 + 22 + cosf(a) * 0, sy + sh / 2 + sinf(a) * 26, 1.8f, ACCENT);
		}
		chevron(cx + pw2 / 2 + 22, sy + sh / 2 + 26 + 2, 1, ACCENT);
		break;
	}
	case R_KEYBOARD: {
		int kw = (sw - 30) / 10;

		rrect(sx + 14, sy + 12, sw - 28, 20, 6, SURFACE_HI);
		rrect(sx + 14, sy + 12, sw - 28, 20, 6, ACCENT);
		rrect(sx + 16, sy + 14, sw - 32, 16, 5, SURFACE_HI);
		rrect(sx + 22, sy + 17, 2, 10, 0, TEXT);
		for (int r2 = 0; r2 < 3; r2++)
			for (int k = 0; k < 10 - r2; k++)
				rrect(sx + 15 + r2 * kw / 2 + k * kw, sy + sh - 66 + r2 * 20, kw - 4, 16, 3, BUTTON);
		break;
	}
	case R_CLIPBOARD:
		mini_page(sx, sy, sw, sh, 1);
		rrect(sx + 12, sy + 52, sw * 3 / 5, 10, 2, mix(SURFACE, ACCENT, 110));
		rrect(sx + 14, sy + 54, sw * 3 / 5 - 4, 6, 3, mix(SURFACE, TEXT, 70));
		rrect(sx + sw * 3 / 10 - 26, sy + 28, 52, 20, 10, ACCENT);
		text(sx + sw * 3 / 10, sy + 43, 13, ACCENT_DARK, CENTER, "Copy");
		break;
	case R_DOWNLOADS:
		for (int k = 0; k < 3; k++) {
			int ry = sy + 16 + k * 38;

			rrect(sx + 16, ry, sw / 2 - k * 16, 8, 4, mix(SURFACE, TEXT, 70));
			rrect(sx + 16, ry + 16, sw - 32, 7, 3, SURFACE_HI);
			rrect(sx + 16, ry + 16, (sw - 32) * (3 - k) / 4 + 6, 7, 3, k ? ACCENT : mix(ACCENT, TEXT, 100));
		}
		break;
	case R_THEMES:
		for (int k = 0; k < THEMES && k < 6; k++) {
			int tx = sx + sw / 2 - 5 * 18 + k * 36, ty = sy + sh / 2;

			circle(tx, ty, 15, themes[k].bg);
			circle(tx, ty, 8, themes[k].accent);
		}
		break;
	case R_SETTINGS:
		for (int k = 0; k < 3; k++) {
			int ly = sy + 30 + k * 36, kx = sx + 40 + (k * 70 + 40) % (sw - 80);

			rrect(sx + 30, ly - 3, sw - 60, 6, 3, SURFACE_HI);
			rrect(sx + 30, ly - 3, kx - sx - 30, 6, 3, ACCENT);
			circle(kx, ly, 8, ACCENT);
		}
		break;
	case R_HOME:
		for (int k = 0; k < 8; k++) {
			int tw = (sw - 40) / 4, th = (sh - 36) / 2;

			rrect(sx + 12 + k % 4 * (tw + 5), sy + 14 + k / 4 * (th + 8), tw, th, 6,
			      k == 0 ? ACCENT : mix(SURFACE_HI, themes[(k * 3) % THEMES].accent, 50));
		}
		break;
	case R_QUIT:
		power_icon(cx, cy, sh / 5);
		break;
	default:
		mini_page(sx, sy, sw, sh, 1);
	}
}

static void finger(int x, int y)
{
	circle(x, y, 17, RGB(0xF0, 0xC8, 0xA8));
	circle(x, y, 6, RGB(0xD8, 0xA8, 0x88));
}

static void touch_page(int x, int y, int w, int h)
{
	static const char *const names[3] = { "Tap", "Drag", "Pinch" };
	static const char *const what[3] = { "Open links, press buttons", "Scroll the page", "Zoom in and out" };
	int narrow = W < 900, tw = narrow ? w : (w - 40) / 3, th = narrow ? (h - 40) / 3 : h;

	for (int i = 0; i < 3; i++) {
		int tx = narrow ? x : x + i * (tw + 20), ty = narrow ? y + i * (th + 20) : y;
		int cx = tx + tw / 2, cy = ty + (narrow ? th / 2 - 10 : th / 2 - 30);
		int px0 = cx - 100, py0 = cy - 70;

		rrect(tx, ty, tw, th, 16, SURFACE_HI);
		rrect(px0, py0, 200, 140, 10, SURFACE);
		mini_page(px0, py0, 200, 140, 1);
		if (i == 0) {
			circle(cx, cy + 22, 28, mix(SURFACE, ACCENT, 90));
			finger(cx, cy + 22);
		} else if (i == 1) {
			line(cx, cy + 46, cx, cy - 26, 2.2f, ACCENT);
			chevron(cx, cy - 30, 1, ACCENT);
			finger(cx, cy + 46);
		} else {
			line(cx - 22, cy + 26, cx - 56, cy + 54, 2.2f, ACCENT);
			line(cx + 22, cy - 14, cx + 56, cy - 42, 2.2f, ACCENT);
			finger(cx - 22, cy + 26);
			finger(cx + 22, cy - 14);
		}
		if (narrow) {
			text(px0 + 230, cy - 6, 24, TEXT, LEFT, names[i]);
			text(px0 + 230, cy + 22, 17, TEXT_DIM, LEFT, what[i]);
		} else {
			text(cx, ty + th - 64, 24, TEXT, CENTER, names[i]);
			text(cx, ty + th - 34, 17, TEXT_DIM, CENTER, what[i]);
		}
	}
}

static void buttons_page(int x, int y, int w, int h)
{
	static const char *const legend[][2] = {
		{ "L stick", "Move the pointer" }, { "A", "Click, open a link" },
		{ "R stick", "Scroll" },           { "D-pad", "Jump from link to link" },
		{ "B", "Back" },                   { "X", "Reload" },
		{ "Y", "Keyboard (B closes it)" },  { "L / R", "Tab to the left / right" },
		{ "ZR", "Right click" },           { "+", "This menu" },
	};
	int narrow = W < 900, sx, sy, sw, sh;
	int ax = narrow ? x + w / 2 : x + w * 3 / 10, ay = narrow ? y + 150 : y + h / 2;
	int lx = narrow ? x + 30 : x + w * 3 / 5 - 10, ly = narrow ? y + 340 : y + 30;

	rrect(narrow ? x : x, y, narrow ? w : w * 3 / 5 - 40, narrow ? 300 : h, 16, SURFACE_HI);
	console_art(ax, ay, narrow ? 1.5f : 1.75f, 1 | 2 | 4 | 8, &sx, &sy, &sw, &sh);
	mini_page(sx, sy, sw, sh, 1);
	for (int i = 0; i < 10; i++) {
		int ey = ly + i * (narrow ? 44 : 40);

		rrect(lx, ey - 22, 86, 30, 15, BUTTON);
		text(lx + 43, ey - 1, 16, TEXT, CENTER, legend[i][0]);
		text(lx + 104, ey, 19, TEXT, LEFT, legend[i][1]);
	}
}

static void tips_page(int x, int y, int w, int h)
{
	static const char *const tips[][2] = {
		{ "+", "Press + any time for the menu." },
		{ "ok", "Before anything downloads, you are asked first,\nso a page cannot save files on its own." },
		{ "down", "Downloads keep going after you close the browser,\nand while you play a game." },
		{ "L", "Home in the menu has your sites and search. For\nthe launcher itself: Settings, Launcher at start." },
	};

	for (int i = 0; i < 4; i++) {
		int ty = y + 14 + i * 100;

		rrect(x, ty, w, 86, 16, SURFACE_HI);
		int cx = x + 50, cy = ty + 43;

		circle(cx, cy, 22, ACCENT);
		if (!strcmp(tips[i][0], "+")) {
			line(cx - 9, cy, cx + 9, cy, 1.8f, ACCENT_DARK);
			line(cx, cy - 9, cx, cy + 9, 1.8f, ACCENT_DARK);
		} else if (!strcmp(tips[i][0], "ok")) {
			line(cx - 9, cy + 1, cx - 3, cy + 7, 1.8f, ACCENT_DARK);
			line(cx - 3, cy + 7, cx + 9, cy - 6, 1.8f, ACCENT_DARK);
		} else if (!strcmp(tips[i][0], "down")) {
			line(cx, cy - 10, cx, cy + 8, 1.8f, ACCENT_DARK);
			line(cx - 7, cy + 2, cx, cy + 9, 1.8f, ACCENT_DARK);
			line(cx + 7, cy + 2, cx, cy + 9, 1.8f, ACCENT_DARK);
		} else
			text(cx, cy + 9, 24, ACCENT_DARK, CENTER, tips[i][0]);
		lines(x + 96, ty + (strchr(tips[i][1], '\n') ? 37 : 51), 19, 27, TEXT, LEFT, tips[i][1]);
	}
}

/* A button with the pad's button in it: (A) Next. Returns its width. */
static int gbutton(int x, int y, const char *key, const char *label, int on, int id)
{
	int w = 54 + text_width(label, 18);
	uint32_t fg = on ? ACCENT_DARK : TEXT, bg = on ? ACCENT : BUTTON;

	rrect(x, y, w, 42, 12, bg);
	pad_glyph(x + 24, y + 21, key, fg, bg);
	text(x + 42, y + 28, 18, fg, LEFT, label);
	spot(x, y, w, 42, id);
	return w;
}

static int gbutton_w(const char *label)
{
	return 54 + text_width(label, 18);
}

/* The card the tour is told in: beside the sheet for the rows, the whole
 * screen for the pages. */
static void tour_frame(int x, int y, int w, int h, const char *title)
{
	char n[32];
	int last = tut_step == TOUR_STEPS - 1, bx = x + w - 32, by = y + h - 64;
	const char *next = last ? "Done" : "Next";

	rrect(x, y, w, h, 20, SURFACE);
	text(x + 32, y + 46, 18, ACCENT, LEFT, "Tutorial");
	snprintf(n, sizeof(n), "%d of %d", tut_step + 1, TOUR_STEPS);
	text(x + w - 32, y + 46, 16, TEXT_DIM, RIGHT, n);
	rrect(x + 32, y + 62, w - 64, 4, 2, BUTTON);
	rrect(x + 32, y + 62, (w - 64) * (tut_step + 1) / TOUR_STEPS, 4, 2, ACCENT);
	text(x + 32, y + 108, 28, TEXT, LEFT, title);
	/* The foot: the switch, then Back, Skip and Next. */
	rrect(x + 32, y + h - 84, w - 64, 1, 0, LINE);
	toggle(x + 32, by + 7, tut_never);
	text(x + 94, by + 28, 17, TEXT, LEFT, "Don't show again");
	spot(x + 32, by, 62 + text_width("Don't show again", 17), 42, 300);
	bx -= gbutton_w(next);
	gbutton(bx, by, "A", next, 1, 302);
	if (!last) {
		bx -= 10 + gbutton_w("Skip");
		gbutton(bx, by, "B", "Skip", 0, 301);
	}
	if (tut_step) {
		bx -= 10 + gbutton_w("Back");
		gbutton(bx, by, "<", "Back", 0, 303);
	}
}

/* Beside the sheet, while one of its rows is shown. */
static void tour_card(void)
{
	int narrow = W < 900;
	int x = 24, y = narrow ? row_y(ROWS) + 16 : 24, w = narrow ? W - 48 : SHEET_X - 160, h = H - 24 - y;
	int art_h = narrow ? 220 : 250;

	tour_frame(x, y, w, h, row_title[tut_step]);
	rrect(x + 32, y + 130, w - 64, art_h, 16, SURFACE_HI);
	row_art(tut_step, x + 32, y + 130, w - 64, art_h);
	lines(x + 32, y + 130 + art_h + 46, 20, 30, TEXT_DIM, LEFT, row_help[tut_step]);
	if (!narrow) {
		/* Pointing at the row. */
		int ty = row_y(tut_step) + ROW_H / 2 - 16, tx = SHEET_X - 124;

		rrect(tx, ty, 112, 32, 16, ACCENT);
		text(tx + 46, ty + 22, 16, ACCENT_DARK, CENTER, "This row");
		chevron(tx + 98, ty + 16, 1, ACCENT_DARK);
	}
}

static void draw_tour(void)
{
	if (tut == 1) {
		/* The page, barely dimmed, and the hint in the middle. */
		int w = 460, h = 128, x = (W - w) / 2, y = (H - h) / 2;
		static const char *const keys[] = { "B" }, *const labels[] = { "No thanks" };

		dim = 0x55000000u;
		begin_picture();
		dim = 0x99000000u;
		rrect(x, y, w, h, 24, SURFACE);
		circle(x + 58, y + 52, 24, ACCENT);
		line(x + 48, y + 52, x + 68, y + 52, 2.2f, ACCENT_DARK);
		line(x + 58, y + 42, x + 58, y + 62, 2.2f, ACCENT_DARK);
		text(x + 100, y + 50, 28, TEXT, LEFT, "Press + for menu");
		text(x + 100, y + 74, 16, TEXT_DIM, LEFT, "and a quick tour of what's in it");
		rrect(x + 24, y + 90, w - 48, 1, 0, LINE);
		hints(x + w / 2, y + 116, 1, keys, labels);
		spot(x, y + 90, w, 38, 301);
	} else if (tut_step < ROWS) {
		focus = tut_step;
		draw();
		return;
	} else {
		static const char *const titles[] = { "The touch screen", "The buttons", "Good to know" };
		int x = 24, y = 24, w = W - 48, h = H - 48, cy = y + 140, ch = h - 140 - 100;

		begin_picture();
		tour_frame(x, y, w, h, titles[tut_step - ROWS]);
		if (tut_step == ROWS)
			touch_page(x + 32, cy, w - 64, ch);
		else if (tut_step == ROWS + 1)
			buttons_page(x + 32, cy, w - 64, ch);
		else
			tips_page(x + 32, cy, w - 64, ch);
	}
	__atomic_store_n(&shown, pixels, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&serial, 1, __ATOMIC_SEQ_CST);
}

void overlay_tutorial_start(void)
{
	FILE *f = fopen(TOUR_FILE, "r");

	if (f) {
		fclose(f);
		return;
	}
	if (!buffers_ready() || overlay_is_open())
		return;
	tut = 1;
	tut_step = 0;
	tut_never = 1;
	draw_tour();
}

static int tour_go(int step);

/* From Settings or Home: the tour again, from its first step. */
static void tour_restart(void)
{
	remove(TOUR_FILE);
	home_open = settings_open = themes_open = kb_open = 0;
	tut_never = 1;
	tour_go(0);
}

static void tour_end(void)
{
	if (tut_never) {
		FILE *f;

		mkdir("sdmc:/switch", 0777);
		mkdir("sdmc:/switch/ounceweb", 0777);
		if ((f = fopen(TOUR_FILE, "w"))) {
			fputs("The first-start tour was seen. Delete this file to see it again.\n", f);
			fclose(f);
		}
	}
	tut = 0;
	focus = 0;
}

static int tour_go(int step)
{
	if (step >= TOUR_STEPS)
		return OVERLAY_CLOSE;   /* overlay_close() ends it */
	tut = 2;
	tut_step = step < 0 ? 0 : step;
	open_now = tut_step < ROWS;
	draw_tour();
	return OVERLAY_NONE;
}

static int tour_pad(uint64_t down)
{
	if (tut == 1) {
		if (down & HidNpadButton_Plus)
			return tour_go(0);
		if (down & HidNpadButton_B)
			return OVERLAY_CLOSE;
		return OVERLAY_NONE;
	}
	if (down & (HidNpadButton_B | HidNpadButton_Plus))
		return OVERLAY_CLOSE;
	if (down & HidNpadButton_Y) {
		tut_never = !tut_never;
		draw_tour();
	} else if (down & (HidNpadButton_A | HidNpadButton_AnyRight))
		return tour_go(tut_step + 1);
	else if (down & HidNpadButton_AnyLeft)
		return tour_go(tut_step - 1);
	return OVERLAY_NONE;
}

static int tour_touch(int x, int y)
{
	switch (spot_at(x, y)) {
	case 300:
		tut_never = !tut_never;
		draw_tour();
		return OVERLAY_NONE;
	case 301:
		return OVERLAY_CLOSE;
	case 302:
		return tour_go(tut_step + 1);
	case 303:
		return tour_go(tut_step - 1);
	}
	if (tut == 1)
		return tour_go(0);   /* a touch anywhere else: the tour */
	return OVERLAY_NONE;
}
