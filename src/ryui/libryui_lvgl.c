/* libryui.so.1 on LVGL: the pages of libryui.h inside the lvui.h frame (theme, header, softkeys, keys).
 * The nodes are laid out and painted here into one object. A rebuild repaints the nodes whose
 * look or place changed. Left softkey = the page's action or its tools, right softkey = Back. */
#define _GNU_SOURCE
#include "lvapp.h"
#include "lvui.h"
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <strings.h>
#include "libryui.h"
#include "src/misc/cache/instance/lv_image_cache.h"

char *dgettext(const char *domain, const char *msgid);
char *dngettext(const char *domain, const char *one, const char *many, unsigned long n);
char *bindtextdomain(const char *domain, const char *dir);
char *bind_textdomain_codeset(const char *domain, const char *codeset);

#ifndef LVK_TAB
#define LVK_TAB 0xF009
#endif
#ifndef LOCALEDIR
#define LOCALEDIR "/usr/share/locale"
#endif
#define KEY_ACT 0xF100                   /* + enum ryui_action: keys LVGL has no name for */
#define CHAIN 4096
#define STACK 8
#define PANES 8
#define BAR 8
#define LONG_MS 450
#define FRAME_MS 30

enum { N_PAGE, N_PANE, N_ROW, N_SECTION, N_NOTE, N_HINT, N_GAP, N_LEVEL, N_HERO, N_BUTTONS, N_BUTTON, N_GRID,
       N_THUMB, N_FIELD, N_CANVAS, N_EMPTY, N_WHEELS, N_WHEEL, N_DIAL, N_DISPLAY, N_CELLS, N_PAD, N_BUBBLE,
       N_TOOLS, N_TOOL, N_LABEL };
enum { T_NONE, T_CHECK, T_MARK, T_CHEVRON, T_SWITCH };

struct ryui_node {
	int kind, nkids, cap, npanes, tab, fixed, dock;
	ryui_node *parent, **kids, *action, *twin, *from, *fnode, *dflt;
	char *title, *sub, *line2, *alt, *alts[16], *keep, *value;
	int icon, tail, tint, v, count, cols, pw, ph, input, size, bar, typed, role;
	unsigned flags, capacity, cursor;
	long entry;
	uint32_t top_rgb, bottom_rgb, poll, polled;
	const unsigned char *px;
	bool on, dim, off, failed, seen, metered, stretch, autofocus, compact, follow, bare, wrap, centre, time,
	     swatch, scrolls, laid, fresh, reveal, dead, full;
	float meter;
	int x, y, w, h, bx, by, bw, bh, r0, r1, scroll, max;
	ryui_fn fn, sfn, build, closed;
	void *data, *sdata, *build_data, *closed_data;
	bool (*accept)(const char *), (*step)(float), (*touch)(int, double, double);
	void (*paint)(float, float, float, float);
};

static ryui_node *stack[STACK];
static int depth;
static bool dirty, quitting, running, away;
static bool (*on_step)(float);
static bool (*on_action)(int);
static bool (*on_text)(const char *);
static char typed[16], *domain;
static float scale = 1;
static int screen_w, screen_h;
static bool caret_on = true;

static int U(float v) { return (int)lroundf(v * scale); }
static char *copy(const char *s) { return s ? strdup(s) : NULL; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static uint32_t ms_now(void) { return lva_tick(); }

/* the library's own words, from the app's catalog when it has none */
static const char *TR(const char *s)
{
	const char *t = dgettext("libryui", s);
	return t == s && domain && *domain ? dgettext(domain, s) : t;
}

/* ================================================================== the screen, also before ryui_run */
__attribute__((constructor)) static void probe(void)
{
#ifdef TARGET_HEADLESS
	screen_w = LVA_W;
	screen_h = LVA_H;
#else
	unsigned v[40] = { 0 };          /* fb_var_screeninfo starts with xres, yres */
	int fd = open("/dev/fb0", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (!ioctl(fd, 0x4600 /* FBIOGET_VSCREENINFO */, v)) {
			screen_w = (int)v[0];
			screen_h = (int)v[1];
		}
		close(fd);
	}
#endif
	if (screen_w > 0 && screen_h > 0) scale = fmaxf(1, (screen_w < screen_h ? screen_w : screen_h) / 240.f);
}

/* ================================================================== nodes */
static ryui_node *add(ryui_node *parent, int kind)
{
	ryui_node *n = calloc(1, sizeof *n);
	if (!n) abort();
	n->kind = kind;
	n->parent = parent;
	n->dock = -1;
	n->fresh = true;
	if (parent) {
		if (parent->nkids == parent->cap) {
			parent->cap = parent->cap ? parent->cap * 2 : 16;
			parent->kids = realloc(parent->kids, sizeof *parent->kids * (size_t)parent->cap);
			if (!parent->kids) abort();
		}
		parent->kids[parent->nkids++] = n;
	}
	return n;
}

static void release(ryui_node *n)
{
	int i;
	for (i = 0; i < n->nkids; i++) release(n->kids[i]);
	for (i = 0; i < 16; i++) free(n->alts[i]);
	if (n->action) release(n->action);
	free(n->kids); free(n->title); free(n->sub); free(n->line2); free(n->alt); free(n->keep);
	free(n);
}

static ryui_node *page_of(ryui_node *n) { while (n->parent) n = n->parent; return n; }
static ryui_node *view(ryui_node *p) { return p->npanes ? p->kids[p->tab] : p; }
static ryui_node *view_of(ryui_node *n) { while (n->parent && n->kind != N_PANE) n = n->parent; return n; }
static bool editing(const ryui_node *v) { return v && v->fnode && v->fnode->kind == N_FIELD; }
static bool in_line(const ryui_node *n)
{
	return n->parent && (n->parent->kind == N_BUTTONS || n->parent->kind == N_WHEELS || n->parent->kind == N_GRID);
}

static bool focusable(const ryui_node *n)
{
	switch (n->kind) {
	case N_ROW: return n->fn || n->sfn;
	case N_BUTTON: return n->fn && !n->off;
	case N_LEVEL: return n->v >= 0;
	case N_THUMB: return n->fn != NULL;
	case N_FIELD: case N_WHEEL: return true;
	}
	return false;
}

static int walk(ryui_node *n, ryui_node **out, int c, bool all)
{
	int i;
	for (i = 0; i < n->nkids; i++) {
		if ((all || focusable(n->kids[i])) && c < CHAIN) out[c++] = n->kids[i];
		c = walk(n->kids[i], out, c, all);
	}
	return c;
}

/* the focus chain of the view; the page's action is the left softkey, not in it */
static ryui_node *chain_nodes[CHAIN];
static int chain(ryui_node *v) { return walk(v, chain_nodes, 0, false); }
static int chain_at(ryui_node *n, int m)
{
	int i;
	for (i = 0; i < m; i++) if (chain_nodes[i] == n) return i;
	return -1;
}

static ryui_node *find(ryui_node *n, bool (*want)(const ryui_node *))
{
	int i;
	ryui_node *f;
	for (i = 0; i < n->nkids; i++) {
		if (want(n->kids[i])) return n->kids[i];
		if ((f = find(n->kids[i], want))) return f;
	}
	return NULL;
}
static bool is_autofocus(const ryui_node *n) { return n->autofocus; }
static bool is_shift(const ryui_node *n) { return n->kind == N_WHEELS && (n->flags & RYUI_SHIFT) && n->nkids; }
static bool is_wheels(const ryui_node *n) { return n->kind == N_WHEELS && n->nkids; }
static bool is_tools(const ryui_node *n) { return n->kind == N_TOOLS && n->nkids; }

/* ================================================================== text measuring */
static uint32_t next_cp(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	uint32_t c = *p++;
	int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
	if (more) c &= 0x3f >> more;
	while (more-- && (*p & 0xc0) == 0x80) c = c << 6 | (*p++ & 0x3f);
	*s = (const char *)p;
	return c;
}

static int span_w(const lv_font_t *f, const char *s, const char *end)
{
	int w = 0;
	while (*s && (!end || s < end)) {
		uint32_t c = next_cp(&s);
		const char *t = s;
		w += lv_font_get_glyph_width(f, c, *s && (!end || s < end) ? next_cp(&t) : 0);
	}
	return w;
}
static int text_w(const lv_font_t *f, const char *s) { return s ? span_w(f, s, NULL) : 0; }

static int text_h(const lv_font_t *f, const char *s, int w)
{
	lv_point_t p;
	if (!s || !*s) return 0;
	lv_text_get_size(&p, s, f, 0, 0, w, LV_TEXT_FLAG_NONE);
	return p.y;
}

static const char *fit(const lv_font_t *f, const char *s, int w, char *out, size_t n)
{
	const char *p, *cut;
	int used = 0, dots;
	char *nl;
	snprintf(out, n, "%s", s);
	while ((nl = strchr(out, '\n'))) *nl = ' ';
	if (text_w(f, out) <= w) return out;
	dots = text_w(f, "...");
	for (p = cut = out; *p; cut = p) {
		used += lv_font_get_glyph_width(f, next_cp(&p), 0);
		if (used + dots > w) break;
	}
	if ((size_t)(cut - out) + 4 > n) cut = out + n - 4;
	while (cut > out && ((unsigned char)*cut & 0xc0) == 0x80) cut--;
	strcpy((char *)cut, "...");
	return out;
}

/* ================================================================== painting (inside a draw event) */
static lv_layer_t *layer;
static int org_x, org_y;                 /* the painted object's corner on the screen */

static bool clip_to(lv_area_t *out, const lv_area_t *a, const lv_area_t *b)
{
	out->x1 = LV_MAX(a->x1, b->x1);
	out->y1 = LV_MAX(a->y1, b->y1);
	out->x2 = LV_MIN(a->x2, b->x2);
	out->y2 = LV_MIN(a->y2, b->y2);
	return out->x1 <= out->x2 && out->y1 <= out->y2;
}

static lv_opa_t opa(float a) { return (lv_opa_t)clampi((int)(a * 255), 0, 255); }

static void d_box(int x, int y, int w, int h, int radius, uint32_t rgb, float a, uint32_t border, int bw)
{
	lv_draw_rect_dsc_t d;
	lv_area_t r = { org_x + x, org_y + y, org_x + x + w - 1, org_y + y + h - 1 };
	if (w <= 0 || h <= 0) return;
	lv_draw_rect_dsc_init(&d);
	d.bg_color = lv_color_hex(rgb);
	d.bg_opa = opa(a);
	d.radius = radius;
	d.border_width = bw;
	d.border_color = lv_color_hex(border);
	d.border_opa = bw ? LV_OPA_COVER : LV_OPA_TRANSP;
	lv_draw_rect(layer, &d, &r);
}

static void d_shade(int x, int y, int w, int h, float top, float bottom)
{
	lv_draw_rect_dsc_t d;
	lv_area_t r = { org_x + x, org_y + y, org_x + x + w - 1, org_y + y + h - 1 };
	if (w <= 0 || h <= 0) return;
	lv_draw_rect_dsc_init(&d);
	d.bg_color = lv_color_hex(0);
	d.bg_grad.dir = LV_GRAD_DIR_VER;
	d.bg_grad.stops_count = 2;
	d.bg_grad.stops[0].color = d.bg_grad.stops[1].color = lv_color_hex(0);
	d.bg_grad.stops[0].opa = opa(top);
	d.bg_grad.stops[1].opa = opa(bottom);
	d.bg_grad.stops[1].frac = 255;
	lv_draw_rect(layer, &d, &r);
}

static void d_label(int x, int y, int w, int h, const lv_font_t *f, const char *s, uint32_t rgb, int align, float a, bool wrap)
{
	lv_draw_label_dsc_t d;
	lv_area_t r = { org_x + x, org_y + y, org_x + x + w - 1, org_y + y + h - 1 };
	if (!s || !*s || w <= 0) return;
	lv_draw_label_dsc_init(&d);
	d.text = s;
	d.text_local = 1;
	d.font = f;
	d.color = lv_color_hex(rgb);
	d.opa = opa(a);
	d.align = align == 1 ? LV_TEXT_ALIGN_CENTER : align == 2 ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT;
	d.flag = wrap ? LV_TEXT_FLAG_NONE : LV_TEXT_FLAG_EXPAND;
	lv_draw_label(layer, &d, &r);
}

/* one line, cut to w */
static void d_text(int x, int y, int w, const lv_font_t *f, const char *s, uint32_t rgb, int align, float a)
{
	char cut[512];
	if (s && *s && w > 0) d_label(x, y, w, ui_lh(f), f, fit(f, s, w, cut, sizeof cut), rgb, align, a, false);
}

static void d_para(int x, int y, int w, const lv_font_t *f, const char *s, uint32_t rgb, int align, float a)
{
	d_label(x, y, w, text_h(f, s, w) + 1, f, s, rgb, align, a, true);
}

/* pixels turned into LVGL's byte order, kept until ryui_forget or long unused */
struct img { struct img *next; const void *src; int w, h, bpp; uint32_t used; lv_image_dsc_t d; };
static struct img *imgs;

static void img_free(struct img *i)
{
	lv_image_cache_drop(&i->d);
	free((void *)i->d.data);
	free(i);
}

static const lv_image_dsc_t *img_get(const unsigned char *src, int w, int h, int bpp)
{
	struct img *i;
	unsigned char *o;
	int k;
	for (i = imgs; i; i = i->next)
		if (i->src == src && i->w == w && i->h == h && i->bpp == bpp) { i->used = ms_now(); return &i->d; }
	if (!(i = calloc(1, sizeof *i)) || !(o = malloc((size_t)w * h * bpp))) { free(i); return NULL; }
	for (k = 0; k < w * h; k++) {
		o[k * bpp] = src[k * bpp + 2];
		o[k * bpp + 1] = src[k * bpp + 1];
		o[k * bpp + 2] = src[k * bpp];
		if (bpp == 4) o[k * bpp + 3] = src[k * bpp + 3];
	}
	i->src = src; i->w = w; i->h = h; i->bpp = bpp; i->used = ms_now();
	i->d.header.magic = LV_IMAGE_HEADER_MAGIC;
	i->d.header.cf = bpp == 4 ? LV_COLOR_FORMAT_ARGB8888_PREMULTIPLIED : LV_COLOR_FORMAT_RGB888;
	i->d.header.w = (uint32_t)w;
	i->d.header.h = (uint32_t)h;
	i->d.header.stride = (uint32_t)(w * bpp);
	i->d.data_size = (uint32_t)(w * h * bpp);
	i->d.data = o;
	i->next = imgs;
	imgs = i;
	return &i->d;
}

/* RGB565 is LVGL's own: the app's pixels, no copy */
struct direct { const void *src; uint32_t serial, used; lv_image_dsc_t d; };
static struct direct directs[4];

static void img_drop(const void *src, uint32_t age)
{
	struct img **p = &imgs, *i;
	unsigned k;
	for (k = 0; src && k < sizeof directs / sizeof *directs; k++)
		if (directs[k].src == src) { lv_image_cache_drop(&directs[k].d); directs[k].src = NULL; }
	while ((i = *p)) {
		if (src ? i->src == src : ms_now() - i->used > age) { *p = i->next; img_free(i); }
		else p = &i->next;
	}
}

static void d_image(int x, int y, int w, int h, const unsigned char *src, int pw, int ph, int bpp, float a)
{
	const lv_image_dsc_t *s = src && pw > 0 && ph > 0 ? img_get(src, pw, ph, bpp) : NULL;
	lv_draw_image_dsc_t d;
	lv_area_t r = { org_x + x, org_y + y, org_x + x + pw - 1, org_y + y + ph - 1 };
	if (!s) return;
	lv_draw_image_dsc_init(&d);
	d.src = s;
	d.opa = opa(a);
	d.scale_x = w * 256 / pw;
	d.scale_y = h * 256 / ph;
	lv_draw_image(layer, &d, &r);
}

static const char *const symbols[] = {
	[RYUI_I_ADD] = LV_SYMBOL_PLUS, [RYUI_I_ALARM] = LV_SYMBOL_BELL, [RYUI_I_APPS] = LV_SYMBOL_LIST,
	[RYUI_I_BACKSPACE] = LV_SYMBOL_BACKSPACE, [RYUI_I_BATTERY] = LV_SYMBOL_BATTERY_FULL,
	[RYUI_I_BATTERY_CHARGING] = LV_SYMBOL_CHARGE, [RYUI_I_BLUETOOTH] = LV_SYMBOL_BLUETOOTH,
	[RYUI_I_BRIGHTNESS] = LV_SYMBOL_EYE_OPEN, [RYUI_I_CALL] = LV_SYMBOL_CALL, [RYUI_I_CALL_END] = LV_SYMBOL_CLOSE,
	[RYUI_I_CAMERA] = LV_SYMBOL_IMAGE, [RYUI_I_CHAT] = LV_SYMBOL_ENVELOPE, [RYUI_I_CHECK] = LV_SYMBOL_OK,
	[RYUI_I_CLOSE] = LV_SYMBOL_CLOSE, [RYUI_I_CODE] = LV_SYMBOL_FILE, [RYUI_I_COMPOSE] = LV_SYMBOL_EDIT,
	[RYUI_I_DELETE] = LV_SYMBOL_TRASH, [RYUI_I_DEVELOPER] = LV_SYMBOL_SETTINGS, [RYUI_I_DIALPAD] = LV_SYMBOL_KEYBOARD,
	[RYUI_I_DISK] = LV_SYMBOL_DRIVE, [RYUI_I_DONE] = LV_SYMBOL_OK, [RYUI_I_DOWN] = LV_SYMBOL_DOWN,
	[RYUI_I_ERROR] = LV_SYMBOL_WARNING, [RYUI_I_FILE] = LV_SYMBOL_FILE, [RYUI_I_FLASH] = LV_SYMBOL_CHARGE,
	[RYUI_I_FOLDER] = LV_SYMBOL_DIRECTORY, [RYUI_I_GRAPHICS] = LV_SYMBOL_IMAGE, [RYUI_I_HISTORY] = LV_SYMBOL_REFRESH,
	[RYUI_I_KEYBOARD] = LV_SYMBOL_KEYBOARD, [RYUI_I_MORE] = LV_SYMBOL_BARS, [RYUI_I_NOTIFICATIONS] = LV_SYMBOL_BELL,
	[RYUI_I_OPEN] = LV_SYMBOL_EJECT, [RYUI_I_PALETTE] = LV_SYMBOL_TINT, [RYUI_I_PARENT] = LV_SYMBOL_UP,
	[RYUI_I_PAUSE] = LV_SYMBOL_PAUSE, [RYUI_I_PENDING] = LV_SYMBOL_REFRESH, [RYUI_I_PLAY] = LV_SYMBOL_PLAY,
	[RYUI_I_RECORD] = LV_SYMBOL_BULLET, [RYUI_I_RESET] = LV_SYMBOL_REFRESH, [RYUI_I_RINGTONE] = LV_SYMBOL_AUDIO,
	[RYUI_I_SAVE] = LV_SYMBOL_SAVE, [RYUI_I_SEND] = LV_SYMBOL_UPLOAD, [RYUI_I_SIM] = LV_SYMBOL_SD_CARD,
	[RYUI_I_STOP] = LV_SYMBOL_STOP, [RYUI_I_STORAGE] = LV_SYMBOL_SD_CARD, [RYUI_I_SWAP] = LV_SYMBOL_SHUFFLE,
	[RYUI_I_SWITCH_CAMERA] = LV_SYMBOL_LOOP, [RYUI_I_SYSTEM] = LV_SYMBOL_SETTINGS, [RYUI_I_TORCH] = LV_SYMBOL_CHARGE,
	[RYUI_I_UP] = LV_SYMBOL_UP, [RYUI_I_VIDEO] = LV_SYMBOL_VIDEO, [RYUI_I_VOLUME] = LV_SYMBOL_VOLUME_MAX,
	[RYUI_I_WALLPAPER] = LV_SYMBOL_IMAGE, [RYUI_I_WIFI] = LV_SYMBOL_WIFI,
};
static const char *symbol(int icon)
{
	return icon > 0 && icon < (int)(sizeof symbols / sizeof *symbols) ? symbols[icon] : NULL;
}

/* what the symbols lack, from a Material Icons font where the system has one */
static const uint16_t material[] = {
	[RYUI_I_CONTACTS] = 0xe0ba, [RYUI_I_FLASH_OFF] = 0xe3e6, [RYUI_I_INFO] = 0xe88e, [RYUI_I_LANGUAGE] = 0xe894,
	[RYUI_I_LAP] = 0xe55f, [RYUI_I_LOCK] = 0xe897, [RYUI_I_MEMORY] = 0xe1af, [RYUI_I_NIGHT] = 0xef44,
	[RYUI_I_PERSON] = 0xe7fd, [RYUI_I_PERSON_ADD] = 0xe7fe, [RYUI_I_PROCESSOR] = 0xe322, [RYUI_I_SECURITY] = 0xe32a,
	[RYUI_I_STOPWATCH] = 0xe01b, [RYUI_I_TIMER] = 0xe425, [RYUI_I_VIBRATION] = 0xe62d, [RYUI_I_FONT] = 0xe167,
	[RYUI_I_ROTATION] = 0xe1c1, [RYUI_I_PROXIMITY] = 0xe8f4, [RYUI_I_LIGHT] = 0xe430, [RYUI_I_COMPASS] = 0xe87a, [RYUI_I_ZOOM] = 0xe8ff,
};

/* a font of the system: RYUI_FONTS, the menu's fonts, yamashell's */
static const char *system_font(const char *name)
{
	static char path[320];
	const char *own = getenv("RYUI_FONTS"), *root = getenv("E5_ROOT");
	int i;
	for (i = 0; i < 3; i++) {
		if (i == 0) snprintf(path, sizeof path, "%s/%s", own ? own : "", name);
		else if (i == 1) snprintf(path, sizeof path, "%s/menu/fonts/%s", root ? root : "", name);
		else snprintf(path, sizeof path, "/usr/share/yamashell/%s", name);
		if (!access(path, R_OK)) return path;
	}
	return NULL;
}

static lv_font_t *ttf(const char *name, int px)
{
	const char *path = system_font(name);
	char lp[340];
	if (!path) return NULL;
	ui_lvpath(lp, sizeof lp, path);
	return lv_tiny_ttf_create_file(lp, px);
}

static const lv_font_t *icon_font(int px)
{
	static struct { int px; lv_font_t *f; } made[12];
	unsigned i;
	for (i = 0; i < sizeof made / sizeof *made && made[i].px; i++)
		if (made[i].px == px) return made[i].f;
	if (i == sizeof made / sizeof *made) return made[0].f;
	made[i].px = px;
	return made[i].f = ttf("MaterialIcons-Regular.ttf", px);
}

static bool has_icon(int icon)
{
	static int found = -1;
	if (symbol(icon)) return true;
	if (icon <= 0 || icon >= (int)(sizeof material / sizeof *material) || !material[icon]) return false;
	if (found < 0) found = system_font("MaterialIcons-Regular.ttf") != NULL;
	return found;
}

static void d_icon(int cx, int cy, int icon, int px, uint32_t rgb, float a)
{
	const lv_font_t *f = ui_builtin(px);
	const char *s = symbol(icon);
	char cp[4];
	if (!s && has_icon(icon) && (f = icon_font(px))) {
		cp[0] = (char)(0xe0 | material[icon] >> 12);
		cp[1] = (char)(0x80 | (material[icon] >> 6 & 63));
		cp[2] = (char)(0x80 | (material[icon] & 63));
		cp[3] = 0;
		s = cp;
	}
	int w = s ? text_w(f, s) : 0;
	if (s) d_label(cx - w / 2, cy - ui_lh(f) / 2, w + 1, ui_lh(f), f, s, rgb, 0, a, false);
}

static uint32_t role_rgb(int role, uint32_t plain)
{
	return role == RYUI_PRIMARY ? ui.sel : role == RYUI_DANGER ? ui.bad : role == RYUI_GOOD ? ui.good : plain;
}

/* the largest digits that fit across */
static const lv_font_t *numerals(const char *s, int w)
{
	static const int sizes[] = { 48, 32, 20, 16 };
	unsigned i;
	if (text_w(ui.f_big, s) <= w) return ui.f_big;
	for (i = 0; i < sizeof sizes / sizeof *sizes; i++)
		if (text_w(ui_builtin(sizes[i]), s) <= w) return ui_builtin(sizes[i]);
	return ui_builtin(12);
}

/* ================================================================== layout, in pixels of the content box */
static int side(void) { return U(6); }
static int tail_w(const ryui_node *n)
{
	return n->tail == T_SWITCH ? U(44) : n->tail == T_CHECK || (n->tail == T_MARK && n->on) ? U(22) : n->tail == T_CHEVRON ? U(16) : 0;
}
static bool pictured(const ryui_node *n) { return n->px || n->swatch || has_icon(n->icon); }
static int row_tx(const ryui_node *n) { return U(8) + (pictured(n) ? U(28) : 0); }
static int row_tw(const ryui_node *n, int w) { return w - 2 * side() - row_tx(n) - U(6) - tail_w(n); }
static const lv_font_t *title_font(const ryui_node *n) { return n->time ? ui.f_big : ui.f_text; }
static const lv_font_t *label_font(const ryui_node *n) { return n->size == RYUI_SMALL ? ui.f_small : n->size == RYUI_LARGE ? ui.f_title : ui.f_text; }
static int grid_side(const ryui_node *g) { return g->full ? 0 : side(); }
static int grid_gap(const ryui_node *g) { return g->full ? U(2) : U(4); }
static int thumb_w(const ryui_node *g) { return (screen_w - 2 * grid_side(g) - (g->cols - 1) * grid_gap(g)) / g->cols; }
static int thumb_h(const ryui_node *g) { return g->full ? thumb_w(g) : thumb_w(g) * screen_h / screen_w; }
static int field_lines(const ryui_node *n) { return n->input == RYUI_MULTILINE ? 3 : 1; }
static int bubble_w(const ryui_node *n, int w)
{
	int most = w * 78 / 100, t = text_w(ui.f_text, n->title), s = text_w(ui.f_small, n->sub) + (n->icon ? U(18) : 0);
	int want = (t > s ? t : s) + U(16) + 2;
	return want < most ? want : most;
}
/* beside a label: a symbol as wide as it is, the others square */
static int icon_w(int icon) { const char *s = symbol(icon); return s ? text_w(ui.f_text, s) : has_icon(icon) ? U(16) : 0; }
static int button_w(const ryui_node *n, bool chip)
{
	bool s = has_icon(n->icon);
	int w = (s ? icon_w(n->icon) : 0) + (n->title ? text_w(chip ? ui.f_small : ui.f_text, n->title) : 0);
	return w + (s && n->title ? U(6) : 0) + U(20);
}

static int natural(ryui_node *n, int w)
{
	int lt = ui_lh(ui.f_text), ls = ui_lh(ui.f_small), h;
	switch (n->kind) {
	case N_ROW:
		h = ui_lh(title_font(n)) + U(10) + (n->metered ? U(6) : 0);
		if (n->sub) h += n->wrap ? text_h(ui.f_small, n->sub, row_tw(n, w)) : ls;
		return (h > U(30) ? h : U(30)) + U(3);
	case N_SECTION: return ls + U(8);
	case N_NOTE: return text_h(ui.f_small, n->title, w - 2 * side() - U(8)) + U(8);
	case N_HINT: return ls + U(8);
	case N_LABEL: return text_h(label_font(n), n->title, w - 2 * side() - U(8)) + U(6);
	case N_GAP: return U(10);
	case N_CANVAS: return U(n->meter);
	case N_LEVEL: return lt + U(22) + U(3);
	case N_HERO:
		h = ui_lh(ui.f_title) + (n->sub ? ls : 0) + (n->line2 ? ls : 0);
		return (h > n->ph ? h : n->ph) + U(12);
	case N_FIELD: return (n->title ? ls + U(4) : U(2)) + field_lines(n) * lt + U(10) + U(6);
	case N_EMPTY: return U(90);
	case N_BUTTONS: return (n->bar == RYUI_CHIPS ? ls : lt) + U(n->bar == RYUI_MAIN ? 18 : 12) + U(8);
	case N_GRID: return (n->nkids + n->cols - 1) / n->cols * (thumb_h(n) + grid_gap(n)) + U(4);
	case N_WHEELS: return 3 * (lt + U(6)) + U(10);
	case N_DIAL: return U(130);
	case N_DISPLAY: return ui_lh(numerals(n->title ? n->title : "", w - 2 * side())) + U(8);
	case N_CELLS: return ls + U(8);
	case N_PAD: return lva_has_touch ? 4 * (lt + U(14)) : 0;
	case N_BUBBLE: return text_h(ui.f_text, n->title, bubble_w(n, w) - U(16)) + (n->sub ? ls : 0) + U(10) + U(4);
	}
	return 0;
}

static void place_bar(ryui_node *n)
{
	int k = n->nkids < BAR ? n->nkids : BAR, gap = U(6), avail = n->w - 2 * side() - gap * (k - 1), wid[BAR], i, flex = 0, sum = 0, x;
	for (i = 0; i < k; i++) {
		ryui_node *b = n->kids[i];
		if (b->compact || n->bar == RYUI_CENTER || n->bar == RYUI_CHIPS) sum += wid[i] = button_w(b, n->bar == RYUI_CHIPS);
		else { wid[i] = -1; flex++; }
	}
	for (i = 0; i < k; i++)
		if (wid[i] < 0) {
			wid[i] = (avail - sum) / flex;
			if (n->bar == RYUI_MAIN && wid[i] > U(180)) wid[i] = U(180);
		}
	for (sum = i = 0; i < k; i++) sum += wid[i];
	if (sum > avail && sum > 0) {
		int all = sum;
		for (sum = i = 0; i < k; i++) sum += wid[i] = wid[i] * avail / all;
	}
	x = n->x + (n->w - sum - gap * (k - 1)) / 2;
	for (i = 0; i < k; i++) {
		ryui_node *b = n->kids[i];
		b->x = x; b->y = n->y + U(3); b->w = wid[i]; b->h = n->h - U(8); b->scrolls = n->scrolls;
		x += wid[i] + gap;
	}
}

static void place(ryui_node *n, int y, int w, int h, bool scrolls)
{
	int i;
	n->x = 0; n->y = y; n->w = w; n->h = h; n->scrolls = scrolls;
	if (n->kind == N_BUTTONS) {
		place_bar(n);
	} else if (n->kind == N_WHEELS && n->nkids) {
		int gap = U(14), k = n->nkids, ww = (w - 2 * side() - gap * (k - 1)) / k, x;
		if (ww > U(76)) ww = U(76);
		x = (w - ww * k - gap * (k - 1)) / 2;
		for (i = 0; i < k; i++, x += ww + gap) {
			ryui_node *b = n->kids[i];
			b->x = x; b->w = ww; b->h = 3 * (ui_lh(ui.f_text) + U(6)); b->y = y + (h - b->h) / 2; b->scrolls = scrolls;
		}
	} else if (n->kind == N_FIELD) {
		n->bx = side(); n->by = y + (n->title ? ui_lh(ui.f_small) + U(4) : U(2));
		n->bw = w - 2 * side(); n->bh = field_lines(n) * ui_lh(ui.f_text) + U(10);
		for (i = n->nkids - 1; i >= 0; i--) {
			ryui_node *b = n->kids[i];
			b->w = button_w(b, false); b->h = n->bh; b->y = n->by; b->x = n->bx + n->bw - b->w; b->scrolls = scrolls;
			n->bw -= b->w + U(4);
		}
	} else if (n->kind == N_GRID) {
		int tw = thumb_w(n), th = thumb_h(n);
		for (i = 0; i < n->nkids; i++) {
			ryui_node *t = n->kids[i];
			t->x = grid_side(n) + i % n->cols * (tw + grid_gap(n)); t->y = y + U(2) + i / n->cols * (th + grid_gap(n));
			t->w = tw; t->h = th; t->scrolls = scrolls;
		}
	}
}

static int stretched(ryui_node *n, int h, int extra)
{
	int most = n->kind == N_WHEELS ? U(150) : n->kind == N_PAD ? U(200) : 1 << 20;
	h += n->stretch ? extra : 0;
	return h < most ? h : most;
}

static void layout_view(ryui_node *v, int top, int bottom, int w)
{
	int n = v->nkids, f = v->fixed < n ? v->fixed : n, d = v->dock < 0 || v->dock > n ? n : v->dock;
	int i, y = top, dh = 0, used = 0, total = 0, ns = 0, extra;
	bool end = !v->laid || v->scroll >= v->max - U(4);
	if (d < f) d = f;
	for (i = 0; i < f; i++) { int h = natural(v->kids[i], w); place(v->kids[i], y, w, h, false); y += h; }
	v->r0 = y;
	for (i = d; i < n; i++) dh += natural(v->kids[i], w);
	v->r1 = bottom - dh;
	for (i = f; i < d; i++) { used += natural(v->kids[i], w); ns += v->kids[i]->stretch; }
	extra = ns && v->r1 - v->r0 > used ? (v->r1 - v->r0 - used) / ns : 0;
	for (i = f; i < d; i++) total += stretched(v->kids[i], natural(v->kids[i], w), extra);
	if (v->follow && total < v->r1 - v->r0) y = v->r1 - total;
	for (i = f; i < d; i++) {
		int h = stretched(v->kids[i], natural(v->kids[i], w), extra);
		place(v->kids[i], y, w, h, true);
		y += h;
	}
	v->max = y > v->r1 ? y - v->r1 : 0;
	if (v->follow && end) v->scroll = v->max;
	for (i = d, y = v->r1; i < n; i++) { int h = natural(v->kids[i], w); place(v->kids[i], y, w, h, false); y += h; }
	v->laid = true;
	if (v->reveal && v->fnode && v->fnode->scrolls) {
		ryui_node *k = v->fnode;
		int ky = k->y, kh = k->h;
		if (in_line(k) && k->parent->kind != N_GRID) { ky = k->parent->y; kh = k->parent->h; }
		if (chain(v) && chain_nodes[0] == k && ky + kh <= v->r1) v->scroll = 0;
		else if (ky + kh > v->scroll + v->r1) v->scroll = ky + kh - v->r1;
		else if (ky < v->scroll + v->r0) v->scroll = ky - v->r0;
	}
	v->reveal = false;
	v->scroll = clampi(v->scroll, 0, v->max);
}

static bool headed(const ryui_node *p) { return !p->bare && p->title; }
static int tabs_h(const ryui_node *p) { return p->npanes ? ui.tab_h : 0; }
static ryui_node *lsk_tools(ryui_node *p);
/* the tools of a bare page are behind the left softkey */
static bool barred(ryui_node *p) { return !p->bare || lsk_tools(p); }
static int content_h(ryui_node *p) { return screen_h - (headed(p) ? ui.head_h : 0) - (barred(p) ? ui.bar_h : 0); }

/* ================================================================== drawing the nodes */
static void mask(char *out, size_t n, const char *s)
{
	size_t c = 0;
	while (*s && c + 4 < n) { next_cp(&s); memcpy(out + c, LV_SYMBOL_BULLET, 3); c += 3; }
	out[c] = 0;
}

/* line starts of s wrapped at w, at spaces where there are any; returns the lines */
static int wrap_lines(const lv_font_t *f, const char *s, int w, const char **at, int most)
{
	int n = 0;
	at[n++] = s;
	while (*s && n < most) {
		const char *p = s, *space = NULL, *q;
		int used = 0;
		while (*p && *p != '\n') {
			q = p;
			used += lv_font_get_glyph_width(f, next_cp(&p), 0);
			if (used > w && q > s) { p = space ? space : q; break; }
			if (*q == ' ') space = p;
		}
		if (*p == '\n') p++;
		else if (!*p) break;
		at[n++] = s = p;
	}
	return n;
}

static void d_caret(int x, int y, int h) { if (caret_on) d_box(x, y, U(1.5f), h, 0, ui.sel, 1, 0, 0); }

static void draw_field(ryui_node *n, bool focus, int oy)
{
	int y = n->by - oy, tx = n->bx + U(6), ty = y + U(5), tw = n->bw - U(12), lt = ui_lh(ui.f_text);
	lv_area_t clip = layer->_clip_area, box = { org_x + tx - 1, org_y + ty, org_x + tx + tw + U(2), org_y + ty + field_lines(n) * lt };
	bool masked = n->input == RYUI_PASSWORD || n->input == RYUI_PIN;
	char shown[1024];
	unsigned len = (unsigned)strlen(n->value);
	if (n->cursor > len) n->cursor = len;
	if (n->title) d_text(n->bx + U(2), n->y - oy + U(2), n->w - 2 * side(), ui.f_small, n->title, focus ? ui.text : ui.dim, 0, 1);
	d_box(n->bx, y, n->bw, n->bh, ui.radius, ui.pop, 1, focus ? ui.sel : ui.border, U(focus ? 2 : 1));
	if (!clip_to(&layer->_clip_area, &clip, &box)) { layer->_clip_area = clip; return; }
	if (!len) {
		d_text(tx + U(3), ty, tw, ui.f_text, n->sub, ui.dim, 0, 1);
		if (focus) d_caret(tx, ty, lt);
	} else if (n->input == RYUI_MULTILINE) {
		const char *at[64], *cur = n->value + n->cursor;
		int i, lines = wrap_lines(ui.f_text, n->value, tw, at, 64), line = 0, first;
		for (i = 1; i < lines; i++) if (cur >= at[i]) line = i;
		first = focus && line > 2 ? line - 2 : 0;
		for (i = first; i < lines && i < first + 3; i++) {
			int c = (int)((i + 1 < lines ? at[i + 1] : n->value + len) - at[i]);
			snprintf(shown, sizeof shown, "%.*s", c, at[i]);
			shown[strcspn(shown, "\n")] = 0;
			d_label(tx, ty + (i - first) * lt, tw + U(8), lt, ui.f_text, shown, ui.text, 0, 1, false);
		}
		if (focus) d_caret(tx + span_w(ui.f_text, at[line], cur), ty + (line - first) * lt, lt);
	} else {
		int cx, off;
		char head[1024];
		if (masked) mask(shown, sizeof shown, n->value); else snprintf(shown, sizeof shown, "%s", n->value);
		snprintf(head, sizeof head, "%.*s", (int)n->cursor, n->value);
		if (masked) { char m[1024]; mask(m, sizeof m, head); cx = text_w(ui.f_text, m); }
		else cx = text_w(ui.f_text, head);
		off = focus && cx > tw ? cx - tw : 0;
		d_label(tx - off, ty, text_w(ui.f_text, shown) + U(8), lt, ui.f_text, shown, ui.text, 0, 1, false);
		if (focus) d_caret(tx - off + cx, ty, lt);
	}
	layer->_clip_area = clip;
}

static void draw_button(ryui_node *n, bool focus, bool chip, int oy)
{
	const lv_font_t *f = chip ? ui.f_small : ui.f_text;
	const char *label = n->title, *s = symbol(n->icon);
	uint32_t bg = n->role == RYUI_PRIMARY ? ui.head1 : n->role == RYUI_DANGER ? ui.bad : n->role == RYUI_GOOD ? ui.good : ui.row;
	uint32_t fg = focus || n->role == RYUI_PRIMARY || n->role == RYUI_DANGER || n->role == RYUI_GOOD ? ui.seltext : ui.text;
	int iw = icon_w(n->icon), gap = iw && label ? U(6) : 0, room = n->w - U(8) - iw - gap, tw, x, y = n->y - oy;
	float a = n->off ? .4f : 1;
	if (label && n->alt && text_w(f, label) > room) label = n->alt;
	tw = label ? text_w(f, label) : 0;
	if (tw > room) tw = room;
	d_box(n->x, y, n->w, n->h, ui.radius, focus ? ui.sel : bg, n->role == RYUI_PLAIN && !focus ? 0 : a, focus ? ui.seltext : ui.border, n->role == RYUI_PLAIN && !focus ? 0 : U(1));
	x = n->x + (n->w - iw - gap - tw) / 2;
	if (s) d_label(x, y + (n->h - ui_lh(ui.f_text)) / 2, iw + 1, ui_lh(ui.f_text), ui.f_text, s, fg, 0, a, false);
	else d_icon(x + iw / 2, y + n->h / 2, n->icon, U(16), fg, a);
	d_text(x + iw + gap, y + (n->h - ui_lh(f)) / 2, tw + 1, f, label, fg, 0, a);
}

static void d_switch(int x, int cy, bool on)
{
	int h = U(18), w = U(38);
	d_box(x, cy - h / 2, w, h, h / 2, on ? ui.good : ui.track, 1, 0, 0);
	d_box(on ? x + w - h + U(2) : x + U(2), cy - h / 2 + U(2), h - U(4), h - U(4), h, 0xffffff, 1, 0, 0);
}

static void draw_wheels(ryui_node *n, ryui_node *focus, int oy)
{
	int i, k, rh = ui_lh(ui.f_text) + U(6);
	for (i = 0; i < n->nkids; i++) {
		ryui_node *b = n->kids[i];
		bool on = b == focus;
		int y = b->y - oy;
		d_box(b->x, y, b->w, b->h, ui.radius, ui.row, 1, on ? ui.sel : ui.border, U(1));
		d_box(b->x, y + rh, b->w, rh, U(4), on ? ui.sel : ui.track, 1, 0, 0);
		for (k = -1; k <= 1; k++) {
			char t[16];
			const lv_font_t *f = k ? ui.f_small : ui.f_text;
			int v = b->count > 0 ? ((b->v - k) % b->count + b->count) % b->count : 0, tw, uw;
			snprintf(t, sizeof t, n->nkids > 1 || b->count > 10 ? "%02d" : "%d", v);
			tw = text_w(f, t);
			uw = !k && b->title ? text_w(ui.f_small, b->title) + U(4) : 0;
			if (tw + uw > b->w - U(6)) uw = 0;
			d_text(b->x + (b->w - tw - uw) / 2, y + (k + 1) * rh + (rh - ui_lh(f)) / 2, tw + 1, f, t, k ? ui.dim : on ? ui.seltext : ui.text, 0, 1);
			if (uw) d_text(b->x + (b->w - tw - uw) / 2 + tw + U(4), y + rh + (rh - ui_lh(ui.f_small)) / 2, uw, ui.f_small, b->title, on ? ui.seltext : ui.dim, 0, 1);
		}
		if (n->flags & RYUI_ARROWS) {
			d_icon(b->x + b->w - U(10), y + rh / 2, RYUI_I_UP, U(12), on ? ui.sel : ui.dim, 1);
			d_icon(b->x + b->w - U(10), y + 2 * rh + rh / 2, RYUI_I_DOWN, U(12), on ? ui.sel : ui.dim, 1);
		}
		if (i && n->title) d_text(b->x - U(14), y + rh + (rh - ui_lh(ui.f_text)) / 2, U(14), ui.f_text, n->title, ui.text, 1, 1);
	}
}

static int pad_rows(const ryui_node *n) { int k = (int)strlen(n->title); return (k + 2) / 3 ? (k + 2) / 3 : 1; }

static void draw_node(ryui_node *n, ryui_node *focus, int oy)
{
	int y = n->y - oy, x = side(), w = n->w - 2 * side(), lt = ui_lh(ui.f_text), ls = ui_lh(ui.f_small), i, tw;
	bool on = n == focus;
	float a = n->dim ? .5f : 1;
	uint32_t fg = on ? ui.seltext : ui.text, low = on ? ui.seltext : ui.dim;
	const lv_font_t *f;
	switch (n->kind) {
	case N_ROW: {
		int h = n->h - U(3), th = ui_lh(title_font(n)), sh = n->sub ? n->wrap ? text_h(ui.f_small, n->sub, row_tw(n, n->w)) : ls : 0;
		int ty = y + (h - th - sh) / 2, tx = x + row_tx(n), cx = x + U(18), cy = y + h / 2, right = x + w - U(6);
		bool faded = n->tail == T_SWITCH && !n->on && !on;
		d_box(x, y, w, h, ui.radius, on ? ui.sel : ui.row, a, 0, 0);
		if (n->px) d_image(cx - U(12), cy - U(12), U(24), U(24), n->px, n->pw, n->ph, 4, a);
		else if (n->swatch) {
			d_box(cx - U(12), cy - U(12), U(24), U(12), 0, n->top_rgb, a, 0, 0);
			d_box(cx - U(12), cy, U(24), U(12), 0, n->bottom_rgb, a, 0, 0);
		} else d_icon(cx, cy, n->icon, U(18), on ? ui.seltext : ui.sel, a);
		tw = row_tw(n, n->w);
		d_text(tx, ty, tw, title_font(n), n->title, fg, 0, faded ? .6f : a);
		if (n->sub && n->wrap) d_para(tx, ty + th, tw, ui.f_small, n->sub, on ? low : role_rgb(n->tint, ui.dim), 0, a);
		else d_text(tx, ty + th, tw, ui.f_small, n->sub, on ? low : role_rgb(n->tint, ui.dim), 0, a);
		if (n->tail == T_SWITCH) d_switch(right - U(38), cy, n->on);
		else if (n->tail == T_CHECK || (n->tail == T_MARK && n->on)) {
			if (n->on) d_icon(right - U(9), cy, RYUI_I_CHECK, U(16), on ? ui.seltext : ui.good, a);
			else d_box(right - U(16), cy - U(7), U(14), U(14), U(7), 0, 0, low, U(1));
		} else if (n->tail == T_CHEVRON) d_label(right - U(12), cy - lt / 2, U(14), lt, ui.f_text, LV_SYMBOL_RIGHT, low, 0, a, false);
		if (n->metered) {
			d_box(x + U(8), y + h - U(7), w - U(16), U(3), U(1), ui.track, 1, 0, 0);
			d_box(x + U(8), y + h - U(7), (int)((w - U(16)) * fminf(1, fmaxf(0, n->meter))), U(3), U(1), on ? ui.seltext : ui.good, 1, 0, 0);
		}
		break;
	}
	case N_SECTION:
		tw = text_w(ui.f_small, n->sub);
		d_text(x + U(4), y + U(4), w - tw - U(16), ui.f_small, n->title, ui.warn, 0, 1);
		d_text(x + w - tw - U(5), y + U(4), tw + 1, ui.f_small, n->sub, ui.dim, 0, 1);
		break;
	case N_NOTE: d_para(x + U(4), y + U(4), w - U(8), ui.f_small, n->title, ui.dim, 0, 1); break;
	case N_HINT: d_text(x, y + U(4), w, ui.f_small, n->title, ui.dim, 1, 1); break;
	case N_LABEL: d_para(x + U(4), y + U(3), w - U(8), label_font(n), n->title, role_rgb(n->tint, ui.text), n->centre ? 1 : 0, a); break;
	case N_LEVEL: {
		int tx = x + U(8), ty = y + n->h - U(3) - U(11), bw = w - U(16), iw = has_icon(n->icon) ? U(24) : 0;
		char v[8];
		snprintf(v, sizeof v, n->v < 0 ? "-" : "%d", n->v);
		d_box(x, y, w, n->h - U(3), ui.radius, on ? ui.sel : ui.row, 1, 0, 0);
		d_icon(tx + U(8), y + U(4) + lt / 2, n->icon, U(16), on ? ui.seltext : ui.sel, n->v < 0 ? .4f : 1);
		d_text(tx + iw, y + U(4), bw - iw - U(40), ui.f_text, n->title, fg, 0, n->v < 0 ? .5f : 1);
		d_text(x + w - U(48), y + U(4) + (lt - ls) / 2, U(40), ui.f_small, v, low, 2, 1);
		d_box(tx, ty, bw, U(5), U(2), ui.track, 1, 0, 0);
		if (n->v > 0) d_box(tx, ty, bw * n->v / 100, U(5), U(2), on ? ui.seltext : ui.good, 1, 0, 0);
		if (n->v >= 0) d_box(tx + bw * n->v / 100 - U(5), ty - U(3), U(11), U(11), U(6), 0xffffff, 1, 0, 0);
		break;
	}
	case N_HERO: {
		int s = n->ph, ty = y + (n->h - ui_lh(ui.f_title) - (n->sub ? ls : 0) - (n->line2 ? ls : 0)) / 2, tx = x + s + U(10);
		if (n->px) d_image(x + U(4), y + (n->h - s) / 2, s, s, n->px, n->pw, n->pw, 4, 1);
		else { d_box(x + U(4), y + (n->h - s) / 2, s, s, s / 2, ui.row, 1, 0, 0); d_icon(x + U(4) + s / 2, y + n->h / 2, n->icon, s / 2, ui.sel, 1); }
		tw = x + w - tx - U(4);
		d_text(tx, ty, tw, ui.f_title, n->title, ui.text, 0, 1);
		d_text(tx, ty + ui_lh(ui.f_title), tw, ui.f_small, n->sub, ui.dim, 0, 1);
		d_text(tx, ty + ui_lh(ui.f_title) + (n->sub ? ls : 0), tw, ui.f_small, n->line2, ui.dim, 0, 1);
		break;
	}
	case N_BUTTONS:
		for (i = 0; i < n->nkids && i < BAR; i++) draw_button(n->kids[i], n->kids[i] == focus, n->bar == RYUI_CHIPS, oy);
		break;
	case N_THUMB:
		d_box(n->x, y, n->w, n->h, n->parent->full ? 0 : U(2), ui.row, 1, 0, 0);
		if (n->px) d_image(n->x, y, n->w, n->h, n->px, n->pw, n->ph, 3, 1);
		else d_icon(n->x + n->w / 2, y + n->h / 2, n->failed ? RYUI_I_ERROR : RYUI_I_GRAPHICS, U(20), ui.dim, 1);
		if (n->sub || n->icon) {
			int lh = ui_lh(ui.f_small), tx = n->x + U(4);
			d_shade(n->x, y + n->h - lh - U(8), n->w, lh + U(8), 0, .75f);
			if (n->icon) { d_icon(tx + U(6), y + n->h - U(3) - lh / 2, n->icon, U(12), 0xffffff, 1); tx += U(14); }
			d_text(tx, y + n->h - U(3) - lh, n->x + n->w - tx, ui.f_small, n->sub, 0xffffff, 0, 1);
		}
		if (on || n->on) d_box(n->x, y, n->w, n->h, n->parent->full ? 0 : U(2), 0, 0, on ? ui.sel : ui.good, U(3));
		if (n->on) d_icon(n->x + n->w - U(12), y + U(12), RYUI_I_CHECK, U(16), ui.good, 1);
		break;
	case N_FIELD:
		draw_field(n, on, oy);
		for (i = 0; i < n->nkids; i++) draw_button(n->kids[i], n->kids[i] == focus, false, oy);
		break;
	case N_CANVAS: {
		lv_area_t clip = layer->_clip_area, box = { org_x, org_y + y, org_x + n->w - 1, org_y + y + n->h - 1 };
		if (n->paint && clip_to(&layer->_clip_area, &clip, &box)) n->paint(0, y / scale, n->w / scale, n->h / scale);
		layer->_clip_area = clip;
		break;
	}
	case N_EMPTY:
		d_icon(n->w / 2, y + n->h / 2 - U(12), n->icon, U(32), ui.dim, 1);
		d_text(x, y + n->h / 2 + U(12), w, ui.f_text, n->title, ui.dim, 1, 1);
		break;
	case N_WHEELS: draw_wheels(n, focus, oy); break;
	case N_DIAL: {
		lv_draw_arc_dsc_t d;
		int r = (n->h < w ? n->h : w) / 2 - U(6), inner = 2 * r - U(24), cy = y + n->h / 2;
		lv_draw_arc_dsc_init(&d);
		d.center.x = org_x + n->w / 2; d.center.y = org_y + cy;
		d.radius = (uint16_t)r; d.width = U(6); d.start_angle = 0; d.end_angle = 360;
		d.color = lv_color_hex(ui.track);
		lv_draw_arc(layer, &d);
		if (n->meter > 0) {
			d.color = lv_color_hex(ui.sel); d.rounded = 1; d.start_angle = 270;
			d.end_angle = 270 + (int)(360 * fminf(1, n->meter));
			lv_draw_arc(layer, &d);
		}
		f = numerals(n->title ? n->title : "", inner);
		d_text((n->w - inner) / 2, cy - ui_lh(f) / 2, inner, f, n->title, ui.text, 1, 1);
		d_text((n->w - inner) / 2, cy + ui_lh(f) / 2, inner, ui.f_small, n->sub, ui.dim, 1, 1);
		break;
	}
	case N_DISPLAY:
		f = numerals(n->title ? n->title : "", w);
		d_text(x, y + U(4), w, f, n->title, ui.text, 1, 1);
		break;
	case N_CELLS:
		d_text(x + U(4), y + U(4), w / 3, ui.f_small, n->title, role_rgb(n->tint, ui.dim), 0, 1);
		d_text(x + w / 3, y + U(4), w / 3, ui.f_small, n->sub, role_rgb(n->tint, ui.text), 1, 1);
		d_text(x + w * 2 / 3, y + U(4), w / 3 - U(4), ui.f_small, n->line2, role_rgb(n->tint, ui.text), 2, 1);
		break;
	case N_PAD:
		if (n->h <= 0) break;
		for (i = 0; n->title[i]; i++) {
			int kw = (w - U(8)) / 3, kh = n->h / pad_rows(n), kx = x + i % 3 * (kw + U(4)), ky = y + i / 3 * kh;
			char t[2] = { n->title[i], 0 };
			d_box(kx, ky, kw, kh - U(4), ui.radius, ui.row, 1, ui.border, U(1));
			d_text(kx, ky + (kh - U(4) - lt) / 2, kw, ui.f_text, t, ui.text, 1, 1);
			if (i < 16 && n->alts[i]) d_text(kx, ky + (kh - U(4) - ls) / 2, kw - U(8), ui.f_small, n->alts[i], ui.dim, 2, 1);
		}
		break;
	case N_BUBBLE: {
		int bw = bubble_w(n, n->w), bx = n->on ? x + w - bw : x, th = text_h(ui.f_text, n->title, bw - U(16));
		uint32_t t = n->on ? ui.seltext : ui.text;
		d_box(bx, y, bw, n->h - U(4), ui.radius, n->on ? ui.head2 : ui.row, 1, 0, 0);
		d_para(bx + U(8), y + U(5), bw - U(16), ui.f_text, n->title, t, 0, 1);
		if (n->sub) {
			d_text(bx + U(8), y + U(5) + th, bw - U(16) - (n->icon ? U(18) : 0), ui.f_small, n->sub, t, 2, .7f);
			d_icon(bx + bw - U(14), y + U(5) + th + ls / 2, n->icon, U(12), t, .7f);
		}
		break;
	}
	}
}

/* ================================================================== what is on the screen: repaint the differences */
struct item { lv_area_t r; uint32_t hash; };
static struct item *shown;
static int nshown, cshown;
static uint32_t canvas_turn;

static uint32_t mix(uint32_t h, const void *p, size_t n)
{
	const unsigned char *b = p;
	while (n--) h = (h ^ *b++) * 16777619u;
	return h;
}
static uint32_t mix_s(uint32_t h, const char *s) { return s ? mix(h, s, strlen(s) + 1) : mix(h, "\1", 1); }

static uint32_t look(uint32_t h, const ryui_node *n, const ryui_node *focus)
{
	int i, v[] = { n->kind, n->icon, n->tail, n->tint, n->v, n->count, n->pw, n->ph, n->input, n->size, n->bar, n->role, n->on, n->dim, n->off,
	               n->failed, n->x, n->w, n->h, n == focus, (int)n->top_rgb, (int)n->bottom_rgb, (int)(n->meter * 1000) };
	h = mix(h, v, sizeof v);
	h = mix(h, &n->px, sizeof n->px);
	h = mix_s(mix_s(mix_s(h, n->title), n->sub), n->line2);
	if (n->kind == N_FIELD) {
		h = mix_s(h, n->value);
		if (n == focus) { h = mix(h, &n->cursor, sizeof n->cursor); h = mix(h, &caret_on, sizeof caret_on); }
	}
	if (n->kind == N_CANVAS) h = mix(h, &canvas_turn, sizeof canvas_turn);
	for (i = 0; i < n->nkids; i++) h = look(h, n->kids[i], focus);
	return h;
}

static struct item *fresh_items;
static int nfresh, cfresh;
static void item(int x, int y, int w, int h, int lo, int hi, uint32_t hash)
{
	int y2 = y + h - 1;
	if (y < lo) y = lo;
	if (y2 >= hi) y2 = hi - 1;
	if (y > y2 || w <= 0) return;
	if (nfresh == cfresh) {
		cfresh = cfresh ? cfresh * 2 : 64;
		fresh_items = realloc(fresh_items, sizeof *fresh_items * (size_t)cfresh);
		if (!fresh_items) abort();
	}
	fresh_items[nfresh].r = (lv_area_t){ x, y, x + w - 1, y2 };
	fresh_items[nfresh++].hash = hash;
}

static void bar_box(const ryui_node *v, int *y, int *h)
{
	int room = v->r1 - v->r0, all = room + v->max;
	*h = room * room / (all ? all : 1);
	if (*h < U(12)) *h = U(12);
	*y = v->r0 + (v->max ? (room - *h) * v->scroll / v->max : 0);
}

static void repaint(void)
{
	static ryui_node *last_page;
	static bool swapped;
	ryui_node *p = ryui_top(), *v;
	lv_area_t c;
	struct item *t;
	int i, k;
	if (!running || !p) return;
	v = view(p);
	nfresh = 0;
	if (p->npanes) {
		uint32_t h = 2166136261u;
		for (i = 0; i < p->npanes; i++) h = mix_s(h, p->kids[i]->title);
		item(0, 0, screen_w, tabs_h(p), 0, 1 << 20, mix(h, &p->tab, sizeof p->tab));
	}
	for (i = 0; i < v->nkids; i++) {
		ryui_node *n = v->kids[i];
		int oy = n->scrolls ? v->scroll : 0, lo = n->scrolls ? v->r0 : 0, hi = n->scrolls ? v->r1 : 1 << 20, off;
		n->seen = n->y - oy + n->h > lo && n->y - oy < hi;
		if (n->kind == N_GRID) {
			for (k = 0; k < n->nkids; k++) {
				ryui_node *b = n->kids[k];
				b->seen = b->y - oy + b->h > lo && b->y - oy < hi;
				item(b->x, b->y - oy, b->w, b->h, lo, hi, look(b->y - oy, b, v->fnode));
			}
			continue;
		}
		for (k = 0; k < n->nkids; k++) n->kids[k]->seen = n->seen;
		off = n->y - oy;
		item(0, off, n->w, n->h, lo, hi, look((uint32_t)off, n, v->fnode));
	}
	if (v->max > 0) {
		int by, bh;
		bar_box(v, &by, &bh);
		item(screen_w - U(4), by, U(4), bh, 0, 1 << 20, 1);
	}
	lv_obj_get_coords(ui_content, &c);
	if (p != last_page) { last_page = p; swapped = true; }
	if (swapped) lv_obj_invalidate(ui_content);
	else for (i = 0; i < nfresh || i < nshown; i++) {
		if (i < nfresh && i < nshown && !memcmp(&fresh_items[i], &shown[i], sizeof *shown)) continue;
		for (k = 0; k < 2; k++) {
			lv_area_t r;
			if (i >= (k ? nfresh : nshown)) continue;
			r = k ? fresh_items[i].r : shown[i].r;
			lv_area_move(&r, c.x1, c.y1);
			lv_obj_invalidate_area(ui_content, &r);
		}
	}
	swapped = false;
	t = shown; shown = fresh_items; fresh_items = t;
	k = cshown; cshown = cfresh; cfresh = k;
	nshown = nfresh;
}

static void on_draw(lv_event_t *e)
{
	ryui_node *p = ryui_top(), *v;
	lv_area_t c, clip;
	int i;
	if (!p) return;
	v = view(p);
	layer = lv_event_get_layer(e);
	lv_obj_get_coords(ui_content, &c);
	org_x = c.x1; org_y = c.y1;
	clip = layer->_clip_area;
	if (p->npanes) {
		int tw = (screen_w - U(4)) / p->npanes;
		for (i = 0; i < p->npanes; i++) {
			bool on = i == p->tab;
			int x = U(2) + i * tw + U(2);
			d_box(x, U(2), tw - U(4), tabs_h(p) - U(4), ui.radius, on ? ui.sel : ui.row, 1, 0, 0);
			if (p->kids[i]->title) d_text(x + U(3), (tabs_h(p) - ui_lh(ui.f_small)) / 2, tw - U(10), ui.f_small, p->kids[i]->title, on ? ui.seltext : ui.text, 1, 1);
			else d_icon(x + tw / 2 - U(2), tabs_h(p) / 2, p->kids[i]->icon, U(14), on ? ui.seltext : ui.text, 1);
		}
	}
	for (i = 0; i < v->nkids; i++) {
		ryui_node *n = v->kids[i];
		int oy = n->scrolls ? v->scroll : 0, k;
		lv_area_t pane = { c.x1, c.y1 + (n->scrolls ? v->r0 : 0), c.x2, n->scrolls ? c.y1 + v->r1 - 1 : c.y2 };
		if (!clip_to(&layer->_clip_area, &clip, &pane)) { layer->_clip_area = clip; continue; }
		if (org_y + n->y - oy <= layer->_clip_area.y2 && org_y + n->y - oy + n->h > layer->_clip_area.y1) {
			if (n->kind == N_GRID) {
				for (k = 0; k < n->nkids; k++) {
					ryui_node *b = n->kids[k];
					if (org_y + b->y - oy <= layer->_clip_area.y2 && org_y + b->y - oy + b->h > layer->_clip_area.y1) draw_node(b, v->fnode, oy);
				}
			} else draw_node(n, v->fnode, oy);
		}
		layer->_clip_area = clip;
	}
	if (v->max > 0) {
		int by, bh;
		bar_box(v, &by, &bh);
		d_box(screen_w - U(4), by, U(3), bh, U(1), ui.dim, .8f, 0, 0);
	}
}

/* ================================================================== rebuilding */
static ryui_node *held;

static bool same(const char *a, const char *b) { return a == b || (a && b && !strcmp(a, b)); }

static void inherit(ryui_node *a, ryui_node *b)
{
	a->twin = b;
	b->from = a;
	b->seen = a->seen;
	b->entry = a->entry;
	b->typed = a->typed;
	b->fresh = a->fresh;
	if (b->kind == N_FIELD) { b->cursor = a->cursor; free(b->keep); b->keep = a->keep; a->keep = NULL; }
	if (b->kind == N_PANE) { b->scroll = a->scroll; b->max = a->max; b->laid = a->laid; b->reveal = a->reveal; }
}

static int collect(ryui_node *root, ryui_node **out)
{
	int c = 0;
	if (root->action) out[c++] = root->action;
	return walk(root, out, c, true);
}

static void match(ryui_node *o, ryui_node *n)
{
	static ryui_node *was[CHAIN], *now[CHAIN];
	int nw = collect(o, was), nn = collect(n, now), i, k, j = 0;
	for (i = 0; i < nn; i++)
		for (k = j; k < nw && k < j + 32; k++)
			if (!was[k]->twin && was[k]->kind == now[i]->kind && same(was[k]->title, now[i]->title)) { inherit(was[k], now[i]); j = k + 1; break; }
	for (i = 0; i < nn; i++)
		for (k = 0; !now[i]->from && k < nw; k++) {
			ryui_node *a = was[k], *b = now[i];
			if (!a->twin && a->kind == b->kind && (a->parent == b->parent || (a->parent && a->parent->twin == b->parent))) inherit(a, b);
		}
	for (i = 0; i < nn; i++)
		if (now[i]->kind == N_PANE && now[i]->from && now[i]->from->fnode) now[i]->fnode = now[i]->from->fnode->twin;
	for (k = 0; k < nw; k++) if (was[k] == held) { held = was[k]->twin; break; }
	for (i = 0; i < nn; i++) now[i]->from = NULL;
}

static void prime(ryui_node *f)
{
	if (!f || f->kind != N_FIELD) return;
	free(f->keep);
	f->keep = strdup(f->value);
	f->cursor = (unsigned)strlen(f->value);
	caret_on = true;
}

/* keys need something to start from; typing pages and pages with a default keep it empty */
static void first_focus(ryui_node *v)
{
	int m, i;
	if (!v->fresh || v->fnode) return;
	if ((v->fnode = find(v, is_autofocus))) { v->fresh = false; prime(v->fnode); return; }
	m = v->dflt ? 0 : chain(v);
	if (!m || chain_nodes[0]->kind == N_FIELD || chain_nodes[0]->kind == N_WHEEL) return;
	v->fnode = chain_nodes[0];
	v->fresh = false;
	/* of a row of buttons the main one, not Cancel */
	for (i = 0; i < m && v->fnode->kind == N_BUTTON && chain_nodes[i]->parent == chain_nodes[0]->parent; i++)
		if (chain_nodes[i]->role == RYUI_PRIMARY) { v->fnode = chain_nodes[i]; break; }
}

static void blank(ryui_node *p)
{
	p->kids = NULL;
	p->nkids = p->cap = p->npanes = p->fixed = 0;
	p->action = p->dflt = NULL;
	p->dock = -1;
	p->follow = false;
}

static void rebuild(ryui_node *p)
{
	ryui_node old, *focus = p->fnode;
	int i, at = -1;
	if (!p->build) return;
	if (!p->npanes && focus) at = chain_at(focus, chain(p));
	memset(&old, 0, sizeof old);
	old.kids = p->kids; old.nkids = p->nkids; old.action = p->action;
	blank(p);
	p->build(p, p->build_data);
	if (p->tab >= p->npanes) p->tab = p->npanes ? p->npanes - 1 : 0;
	match(&old, p);
	if (!p->npanes) {
		p->fnode = focus ? focus->twin : NULL;
		if (focus && !p->fnode && at >= 0) { int m = chain(p); p->fnode = m ? chain_nodes[at < m ? at : m - 1] : NULL; }
	}
	for (i = 0; i < old.nkids; i++) release(old.kids[i]);
	free(old.kids);
	if (old.action) release(old.action);
}

static void layout(void)
{
	ryui_node *p = ryui_top();
	int i;
	if (!p || !running) return;
	for (i = 0; i < (p->npanes ? p->npanes : 1); i++) {
		ryui_node *v = p->npanes ? p->kids[i] : p;
		first_focus(v);
		layout_view(v, tabs_h(p), content_h(p), screen_w);
	}
}

static ryui_node *lsk_tools(ryui_node *p) { ryui_node *v = view(p), *t = find(p, is_tools); return t ? t : find(v, is_tools); }

/* the frame around the page: header, softkeys */
static void frame(void)
{
	static char title[128], left[64], right[32];
	static int geometry = -1, title_room;
	ryui_node *p = ryui_top(), *v;
	const char *l = "", *r;
	int g, room;
	if (!p || !running) return;
	v = view(p);
	r = depth > 1 ? TR("Back") : TR("Exit");
	if (p->action) l = p->action->off ? "" : p->action->title ? p->action->title : symbol(p->action->icon) ? symbol(p->action->icon) : TR("Select");
	else if (lsk_tools(p)) l = TR("Menu");
	else if (editing(v)) l = TR("OK");
	else if (v->dflt && (!v->fnode || v->fnode->kind == N_WHEEL)) l = v->dflt->title ? v->dflt->title : TR("Select");
	else if (v->fnode) l = TR("Select");
	if (strcmp(l, left) || strcmp(r, right)) {
		ui_cp(left, sizeof left, l);
		ui_cp(right, sizeof right, r);
		ui_base_softkeys(left, right);
	}
	if (strcmp(p->title ? p->title : "", title)) { ui_cp(title, sizeof title, p->title); ui_set_title(title); }
	room = ui.w - 20 - lv_obj_get_width(ui_status_l) - U(10);
	if (room != title_room) {
		title_room = room;
		lv_label_set_long_mode(ui_title_l, LV_LABEL_LONG_MODE_DOTS);
		lv_obj_set_size(ui_title_l, room, ui_lh(ui.f_title));
	}
	g = headed(p) | (p->bare ? 2 : 0) | (barred(p) ? 4 : 0);
	if (g != geometry) {
		geometry = g;
		lv_obj_set_hidden(ui_head, !headed(p));
		lv_obj_set_hidden(ui_bar, !barred(p));
		lv_obj_set_pos(ui_content, 0, headed(p) ? ui.head_h : 0);
		lv_obj_set_size(ui_content, screen_w, content_h(p));
		lv_obj_set_style_bg_color(ui_content, lv_color_hex(p->bare ? 0 : ui.bg), 0);
		lv_obj_update_layout(ui_content);
		lv_obj_invalidate(lv_screen_active());
	}
}

/* closed pages go here, when no callback of theirs is running any more */
static void settle(void)
{
	int i, k;
	for (i = 0; i < depth; i++) {
		ryui_node *p = stack[i];
		if (!p->dead) continue;
		for (k = i; k + 1 < depth; k++) stack[k] = stack[k + 1];
		depth--;
		i--;
		if (held && page_of(held) == p) held = NULL;
		if (p->closed) p->closed(p, p->closed_data);
		release(p);
		dirty = true;
	}
	if (dirty) {
		dirty = false;
		canvas_turn++;
		for (i = 0; i < depth; i++) rebuild(stack[i]);
	}
	layout();
	frame();
	repaint();
}

/* ================================================================== pages */
int ryui_api_version(void) { return RYUI_API_VERSION; }
uint32_t ryui_ms(void) { return ms_now(); }
void ryui_wake(uint32_t ms) { (void)ms; }        /* step runs every FRAME_MS anyway */
void ryui_refresh(void) { dirty = true; }
void ryui_quit(void) { quitting = true; lva_stop = 1; }
void ryui_on_action(bool (*fn)(int action)) { on_action = fn; }
void ryui_on_text(bool (*fn)(const char *utf8)) { on_text = fn; }
void ryui_on_step(bool (*fn)(float dt)) { on_step = fn; }
int ryui_presence(void) { return away ? RYUI_AWAY : RYUI_FRONT; }
void ryui_settings_changed(void) { dirty = true; }
void ryui_feel(int kind) { (void)kind; }

ryui_node *ryui_page(const char *title, bool big) { ryui_node *p = add(NULL, N_PAGE); (void)big; p->title = copy(title); return p; }
void ryui_page_build(ryui_node *p, ryui_fn build, void *data) { p->build = build; p->build_data = data; }
void ryui_page_closed(ryui_node *p, ryui_fn closed, void *data) { p->closed = closed; p->closed_data = data; }
void ryui_page_poll(ryui_node *p, uint32_t ms) { p->poll = ms; p->polled = ms_now(); }
void ryui_page_step(ryui_node *p, bool (*step)(float dt)) { p->step = step; }
void ryui_page_bare(ryui_node *p) { p->bare = true; }

ryui_node *ryui_page_action(ryui_node *p, int icon, const char *label, int role)
{
	ryui_node *n = add(NULL, N_BUTTON);
	n->parent = p; n->icon = icon; n->title = copy(label); n->role = role;
	if (p->action) release(p->action);
	p->action = n;
	return n;
}

ryui_node *ryui_top(void)
{
	int i;
	for (i = depth - 1; i > 0; i--) if (!stack[i]->dead) return stack[i];
	return depth ? stack[0] : NULL;
}
ryui_node *ryui_parent(ryui_node *n) { return n->parent; }

void ryui_push(ryui_node *p)
{
	int i;
	if (depth == STACK) { release(p); return; }
	if (p->build) {
		for (i = 0; i < p->nkids; i++) release(p->kids[i]);
		free(p->kids);
		if (p->action) release(p->action);
		blank(p);
		p->build(p, p->build_data);
	}
	if (p->tab >= p->npanes) p->tab = 0;
	stack[depth++] = p;
	held = NULL;
}

void ryui_back(void)
{
	ryui_node *p = ryui_top();
	if (!p) return;
	if (p == stack[0]) ryui_quit();
	else p->dead = true;
}

ryui_node *ryui_tab(ryui_node *p, int icon, const char *name)
{
	ryui_node *n;
	if (p->npanes == PANES) abort();
	n = add(p, N_PANE);
	n->icon = icon; n->title = copy(name);
	p->npanes++;
	return n;
}
int ryui_tab_index(ryui_node *p) { return p->tab; }
void ryui_tab_show(ryui_node *p, int i) { if (i >= 0 && i < (p->npanes ? p->npanes : PANES)) p->tab = i; }

void ryui_scroll_here(ryui_node *v) { v->fixed = v->nkids; }
void ryui_dock(ryui_node *v) { v->dock = v->nkids; }
void ryui_scroll_to(ryui_node *v, float y) { v->scroll = U(y); if (y > 0 && v->max < v->scroll) v->max = v->scroll; }
void ryui_follow(ryui_node *v) { v->follow = true; }
void ryui_stretch(ryui_node *n) { n->stretch = true; }
void ryui_autofocus(ryui_node *n) { n->autofocus = true; }
void ryui_default(ryui_node *n) { view_of(n)->dflt = n; }

static void leave_field(ryui_node *v, bool keep)
{
	ryui_node *f = v->fnode;
	if (!editing(v)) return;
	if (!keep && f->keep) snprintf(f->value, f->capacity, "%s", f->keep);
	v->fnode = NULL;
	if (keep && f->fn) f->fn(f, f->data);
	dirty = true;
}

static void move_to(ryui_node *v, ryui_node *n)
{
	if (v->fnode != n) leave_field(v, true);
	v->fnode = n;
	v->fresh = false;
	v->reveal = true;
	prime(n);
}

void ryui_focus(ryui_node *n)
{
	ryui_node *p = ryui_top(), *v;
	int i;
	if (!p) return;
	v = n ? view_of(n) : view(p);
	for (i = 0; n && i < p->npanes; i++) if (p->kids[i] == v) p->tab = i;
	move_to(v, n);
}

void ryui_on(ryui_node *n, ryui_fn fn, void *data) { n->fn = fn; n->data = data; }
void ryui_disable(ryui_node *n) { n->off = true; }
void ryui_dim(ryui_node *n) { n->dim = true; }
void ryui_wrap(ryui_node *n) { n->wrap = true; }
bool ryui_visible(ryui_node *n) { return n->seen; }

/* ================================================================== the kinds of nodes */
static ryui_node *text_node(ryui_node *v, int kind, const char *a, const char *b, const char *c)
{
	ryui_node *n = add(v, kind);
	n->title = copy(a); n->sub = copy(b); n->line2 = copy(c);
	return n;
}
ryui_node *ryui_row(ryui_node *v, const char *title, const char *sub) { return text_node(v, N_ROW, title, sub, NULL); }
void ryui_icon(ryui_node *n, int icon) { n->icon = icon; }
void ryui_bitmap(ryui_node *n, const unsigned char *rgba) { n->px = rgba; n->pw = n->ph = ryui_picture_px(RYUI_MEDIUM); }
void ryui_swatch(ryui_node *n, uint32_t top, uint32_t bottom) { n->swatch = true; n->top_rgb = top; n->bottom_rgb = bottom; }
void ryui_check(ryui_node *n, bool on) { n->tail = T_CHECK; n->on = on; }
void ryui_mark(ryui_node *n, bool on) { n->tail = T_MARK; n->on = on; }
void ryui_chevron(ryui_node *n) { n->tail = T_CHEVRON; }
void ryui_switch(ryui_node *n, bool on, ryui_fn fn, void *data) { n->tail = T_SWITCH; n->on = on; n->sfn = fn; n->sdata = data; }
void ryui_time(ryui_node *n) { n->time = true; }
void ryui_tint(ryui_node *n, int role) { n->tint = role; }
void ryui_meter(ryui_node *n, float f) { n->metered = true; n->meter = f; }
ryui_node *ryui_section(ryui_node *v, const char *label) { return text_node(v, N_SECTION, label, NULL, NULL); }
void ryui_aside(ryui_node *n, const char *text) { free(n->sub); n->sub = copy(text); }
ryui_node *ryui_note(ryui_node *v, const char *text) { return text_node(v, N_NOTE, text, NULL, NULL); }
ryui_node *ryui_hint(ryui_node *v, const char *text) { return text_node(v, N_HINT, text, NULL, NULL); }
ryui_node *ryui_label(ryui_node *v, const char *text) { return text_node(v, N_LABEL, text, NULL, NULL); }
void ryui_center(ryui_node *n) { n->centre = true; }
ryui_node *ryui_space(ryui_node *v) { return add(v, N_GAP); }
ryui_node *ryui_empty(ryui_node *v, int icon, const char *label)
{
	ryui_node *n = text_node(v, N_EMPTY, label, NULL, NULL);
	n->icon = icon; n->stretch = true;
	return n;
}

int ryui_picture_px(int size) { return U(size == RYUI_LARGE ? 80 : size == RYUI_SMALL ? 40 : 24); }
ryui_node *ryui_hero(ryui_node *v, int size, const unsigned char *rgba, int icon, const char *title, const char *line1, const char *line2)
{
	ryui_node *n = text_node(v, N_HERO, title, line1, line2);
	n->px = rgba; n->icon = icon;
	n->pw = ryui_picture_px(size);
	n->ph = size == RYUI_MEDIUM ? U(40) : n->pw;
	return n;
}

ryui_node *ryui_grid(ryui_node *v, int cols) { ryui_node *n = add(v, N_GRID); n->cols = cols < 1 ? 1 : cols; return n; }
ryui_node *ryui_thumb(ryui_node *g, const unsigned char *rgb, int pw, int ph, bool failed, bool picked)
{
	ryui_node *n = add(g, N_THUMB);
	n->px = rgb; n->pw = pw; n->ph = ph; n->failed = failed; n->on = picked;
	return n;
}
void ryui_grid_full(ryui_node *g) { g->full = true; }
void ryui_thumb_label(ryui_node *n, int icon, const char *text) { n->icon = icon; free(n->sub); n->sub = copy(text); }
void ryui_thumb_size(ryui_node *g, int *pw, int *ph) { *pw = thumb_w(g); *ph = thumb_h(g); }
ryui_node *ryui_cells(ryui_node *v, const char *left, const char *mid, const char *right) { return text_node(v, N_CELLS, left, mid, right); }
ryui_node *ryui_bubble(ryui_node *v, const char *text, const char *status, int icon, bool outgoing)
{
	ryui_node *n = text_node(v, N_BUBBLE, text, status, NULL);
	n->icon = icon; n->on = outgoing;
	return n;
}

ryui_node *ryui_level(ryui_node *v, int icon, const char *title, int val)
{
	ryui_node *n = text_node(v, N_LEVEL, title, NULL, NULL);
	n->icon = icon; n->v = val < 0 ? -1 : val > 100 ? 100 : val;
	return n;
}
int ryui_value(ryui_node *n) { return n->v; }
void ryui_level_set(ryui_node *n, int v) { n->v = v < 0 ? -1 : v > 100 ? 100 : v; }
ryui_node *ryui_wheels(ryui_node *v, const char *sep, unsigned flags)
{
	ryui_node *n = text_node(v, N_WHEELS, sep, NULL, NULL);
	n->flags = flags; n->stretch = true;
	return n;
}
ryui_node *ryui_wheel(ryui_node *wheels, int count, int v, const char *unit)
{
	ryui_node *n = text_node(wheels, N_WHEEL, unit, NULL, NULL);
	n->count = count; n->v = v;
	return n;
}
ryui_node *ryui_dial(ryui_node *v, float f, const char *text, const char *caption)
{
	ryui_node *n = text_node(v, N_DIAL, text, caption, NULL);
	n->meter = f; n->stretch = true;
	return n;
}
ryui_node *ryui_display(ryui_node *v, const char *text) { return text_node(v, N_DISPLAY, text, NULL, NULL); }

ryui_node *ryui_buttons(ryui_node *v) { return add(v, N_BUTTONS); }
void ryui_bar(ryui_node *bar, int kind) { bar->bar = kind; }
ryui_node *ryui_button(ryui_node *parent, int icon, const char *label, int role)
{
	ryui_node *n = text_node(parent, N_BUTTON, label, NULL, NULL);
	n->icon = icon; n->role = role;
	return n;
}
void ryui_compact(ryui_node *n) { n->compact = true; }
void ryui_alt(ryui_node *n, const char *label) { free(n->alt); n->alt = copy(label); }
ryui_node *ryui_pad(ryui_node *v, const char *keys, const char *const *alts)
{
	ryui_node *n = text_node(v, N_PAD, keys, NULL, NULL);
	size_t i;
	n->stretch = lva_has_touch;
	for (i = 0; alts && i < strlen(keys) && i < 16; i++) n->alts[i] = copy(alts[i]);
	return n;
}
const char *ryui_typed(ryui_node *pad) { (void)pad; return typed; }
ryui_node *ryui_tools(ryui_node *p) { return add(p, N_TOOLS); }
ryui_node *ryui_tool(ryui_node *t, int icon, const char *label, bool lit)
{
	ryui_node *n = text_node(t, N_TOOL, label, NULL, NULL);
	n->icon = icon; n->on = lit;
	return n;
}
float ryui_tools_over(ryui_node *t) { (void)t; return 0; }
void ryui_spare(ryui_node *n) { (void)n; }       /* the menu has room for all */
void ryui_shutter(ryui_node *n, bool video, bool on, bool busy) { (void)video; n->on = on; n->dim = busy && !on; }

ryui_node *ryui_field(ryui_node *v, const char *label, char *value, unsigned capacity, const char *placeholder, bool (*accept)(const char *))
{
	ryui_node *n = text_node(v, N_FIELD, label, placeholder, NULL);
	n->value = value; n->capacity = capacity; n->accept = accept; n->cursor = (unsigned)strlen(value);
	return n;
}
void ryui_input(ryui_node *n, int kind) { n->input = kind; }
void ryui_size(ryui_node *n, int size) { n->size = size; }
void ryui_submit(ryui_node *f, ryui_fn fn, void *data) { f->sfn = fn; f->sdata = data; }

ryui_node *ryui_canvas(ryui_node *v, float h, void (*paint)(float x, float y, float w, float h))
{
	ryui_node *n = add(v, N_CANVAS);
	n->meter = fabsf(h); n->stretch = h < 0; n->paint = paint;
	return n;
}
void ryui_canvas_touch(ryui_node *n, bool (*touch)(int state, double x, double y)) { n->touch = touch; }

void ryui_caps(struct ryui_caps *c)
{
	struct ryui_caps now = { c->size, (int)(screen_w / scale), (int)(screen_h / scale), scale, screen_h > screen_w, lva_has_touch, true, false, true };
	memcpy(c, &now, c->size < sizeof now ? c->size : sizeof now);
}

static void forget_in(ryui_node *n, const void *px)
{
	int i;
	if (n->px == px) n->px = NULL;
	for (i = 0; i < n->nkids; i++) forget_in(n->kids[i], px);
}
void ryui_forget(const void *px)
{
	int i;
	if (!px) return;
	img_drop(px, 0);
	for (i = 0; i < depth; i++) forget_in(stack[i], px);
}

/* ================================================================== editing */
static bool digits_only(int input) { return input == RYUI_PIN || input == RYUI_NUMBER; }
static bool allowed(int input, const char *s)
{
	return digits_only(input) ? !s[strspn(s, "0123456789")] : input == RYUI_PHONE ? !s[strspn(s, "0123456789+*#")] : true;
}

static bool insert(ryui_node *f, const char *s)
{
	size_t len = strlen(f->value), add_n = strlen(s);
	if (f->cursor > len) f->cursor = (unsigned)len;
	if (!add_n || len + add_n >= f->capacity) return false;
	memmove(f->value + f->cursor + add_n, f->value + f->cursor, len - f->cursor + 1);
	memcpy(f->value + f->cursor, s, add_n);
	f->cursor += (unsigned)add_n;
	caret_on = true;
	return true;
}

static unsigned before(const char *s, unsigned at)
{
	if (at) do at--; while (at && ((unsigned char)s[at] & 0xc0) == 0x80);
	return at;
}
static unsigned after(const char *s, unsigned at)
{
	if (s[at]) do at++; while (((unsigned char)s[at] & 0xc0) == 0x80);
	return at;
}

static bool erase(ryui_node *f, bool forward)
{
	unsigned a, b;
	size_t len = strlen(f->value);
	if (f->cursor > len) f->cursor = (unsigned)len;
	a = forward ? f->cursor : before(f->value, f->cursor);
	b = forward ? after(f->value, f->cursor) : f->cursor;
	if (a == b) return false;
	memmove(f->value + a, f->value + b, len - b + 1);
	f->cursor = a;
	caret_on = true;
	return true;
}
void ryui_erase(ryui_node *f) { erase(f, false); dirty = true; }

static void wheel_set(ryui_node *w, int v)
{
	if (w->count <= 0) return;
	v = (v % w->count + w->count) % w->count;
	if (v == w->v) return;
	w->v = v;
	if (w->fn) w->fn(w, w->data);
	dirty = true;
}

static void shift_set(ryui_node *g)
{
	long e = g->entry;
	int i;
	for (i = g->nkids - 1; i >= 0; i--, e /= 100) {
		ryui_node *w = g->kids[i];
		int v = (int)(e % 100);
		wheel_set(w, v < w->count ? v : w->count - 1);
	}
}

static void type_digits(ryui_node *v, ryui_node *g, ryui_node *w, const char *s)
{
	for (; *s; s++) {
		int d = *s - '0', i, val;
		if (d < 0 || d > 9) continue;
		if (g->flags & RYUI_SHIFT) {
			long cap = 1;
			for (i = 1; i < 2 * g->nkids; i++) cap *= 10;
			if (!g->typed) g->entry = 0;
			if (g->entry < cap) { g->entry = g->entry * 10 + d; g->typed = 1; }
			shift_set(g);
			continue;
		}
		val = g->typed ? w->v * 10 + d : d;
		wheel_set(w, val >= w->count ? d : val);
		if (++g->typed < 2) continue;
		g->typed = 0;
		if (w == g->kids[g->nkids - 1]) {
			int m = chain(v), j = chain_at(w, m) + 1;
			if (j > 0 && j < m) move_to(v, chain_nodes[j]);
			break;
		}
		for (i = 0; i + 1 < g->nkids; i++) if (g->kids[i] == w) { w = v->fnode = g->kids[i + 1]; break; }
	}
}

bool ryui_text(const char *s)
{
	ryui_node *p = ryui_top(), *v, *f, *g;
	bool ok;
	if (!p) return false;
	v = view(p);
	f = v->fnode;
	if (f && f->kind == N_WHEEL) { type_digits(v, f->parent, f, s); return true; }
	if (!f || f->kind != N_FIELD) {
		ryui_node *a;
		if ((g = find(v, is_shift))) { type_digits(v, g, g->kids[0], s); return true; }
		if (strpbrk(s, "0123456789") && (g = find(v, is_wheels))) {
			g->typed = 0;
			move_to(v, g->kids[0]);
			type_digits(v, g, g->kids[0], s);
			return true;
		}
		a = find(v, is_autofocus);
		if (!a || a->kind != N_FIELD || a->off || (a->accept && !a->accept(s))) return false;
		move_to(v, a);
		f = a;
	}
	if (f->off || (f->accept && !f->accept(s)) || !allowed(f->input, s)) return false;
	ok = insert(f, s);
	if (ok) dirty = true;
	return ok;
}

/* ================================================================== dialogs */
enum { D_ALERT, D_ASK, D_MENU };
static struct {
	bool open, show;
	int kind, n, focus, input, max, turn, x, y, w, h, list_y, row_h;
	char title[96], body[640], buttons[RYUI_BUTTONS][32], text[256], error[96], rows[16][48];
	bool lit[16];
	void (*done)(int);
	bool (*ask)(int, const char *);
	lv_obj_t *root;
} dlg;
static void dlg_key(ui_modal_t *m, uint32_t k);
static void on_modal_touch(lv_event_t *e);

static void dlg_size(void)
{
	int lt = ui_lh(ui.f_text), ls = ui_lh(ui.f_small), room = ui_modal_h() - U(8), tw;
	dlg.w = screen_w - U(28);
	if (dlg.w > U(360)) dlg.w = U(360);
	tw = dlg.w - U(20);
	dlg.h = U(20) + (dlg.title[0] ? ui_lh(ui.f_title) + U(4) : 0) + text_h(ui.f_small, dlg.body, tw);
	if (dlg.kind == D_ASK) dlg.h += U(8) + lt + U(10) + U(4) + ls;
	dlg.row_h = lt + U(10);
	dlg.list_y = dlg.h - U(6);
	if (dlg.kind == D_MENU) dlg.h += dlg.n * dlg.row_h;
	else if (dlg.n > 2) dlg.h += dlg.row_h + U(6);
	if (dlg.h > room) dlg.h = room;
	dlg.x = (screen_w - dlg.w) / 2;
	dlg.y = (ui_modal_h() - dlg.h) / 2;
}

static int menu_first(void)
{
	int fits = (dlg.h - dlg.list_y - U(4)) / dlg.row_h;
	return fits > 0 && dlg.focus >= fits ? dlg.focus - fits + 1 : 0;
}

static void on_modal_draw(lv_event_t *e)
{
	lv_area_t c, clip;
	int i, x = dlg.x + U(10), y = dlg.y + U(10), w = dlg.w - U(20), lt = ui_lh(ui.f_text), ls = ui_lh(ui.f_small);
	layer = lv_event_get_layer(e);
	lv_obj_get_coords(lv_event_get_target_obj(e), &c);
	org_x = c.x1; org_y = c.y1;
	d_box(dlg.x, dlg.y, dlg.w, dlg.h, ui.radius + U(2), ui.pop, 1, ui.border, U(1));
	if (dlg.title[0]) { d_text(x, y, w, ui.f_title, dlg.title, ui.text, 0, 1); y += ui_lh(ui.f_title) + U(4); }
	d_para(x, y, w, ui.f_small, dlg.body, ui.dim, 0, 1);
	y += text_h(ui.f_small, dlg.body, w);
	if (dlg.kind == D_ASK) {
		char shown[1024];
		int tw, off, tx = x + U(6), room = w - U(14);
		lv_area_t box;
		bool masked = (dlg.input == RYUI_PASSWORD || dlg.input == RYUI_PIN) && !dlg.show;
		y += U(8);
		if (masked) mask(shown, sizeof shown, dlg.text); else ui_cp(shown, sizeof shown, dlg.text);
		tw = text_w(ui.f_text, shown);
		off = tw > room ? tw - room : 0;
		d_box(x, y, w, lt + U(10), ui.radius, ui.row, 1, dlg.error[0] ? ui.bad : ui.sel, U(2));
		clip = layer->_clip_area;
		box = (lv_area_t){ org_x + x + U(4), org_y + y, org_x + x + w - U(4), org_y + y + lt + U(10) };
		if (clip_to(&layer->_clip_area, &clip, &box)) {
			d_label(tx - off, y + U(5), tw + U(4), lt, ui.f_text, shown, ui.text, 0, 1, false);
			d_caret(tx - off + tw, y + U(5), lt);
		}
		layer->_clip_area = clip;
		y += lt + U(14);
		if (dlg.error[0]) d_text(x, y, w, ui.f_small, dlg.error, ui.bad, 0, 1);
		else if (dlg.input == RYUI_PASSWORD || dlg.input == RYUI_PIN) d_text(x, y, w, ui.f_small, dlg.show ? TR("Up: hide") : TR("Up: show"), ui.dim, 0, 1);
		y += ls;
	}
	if (dlg.kind == D_MENU) {
		for (i = menu_first(); i < dlg.n; i++) {
			int ry = dlg.y + dlg.list_y + (i - menu_first()) * dlg.row_h;
			bool on = i == dlg.focus;
			if (ry + dlg.row_h > dlg.y + dlg.h) break;
			d_box(x - U(4), ry, w + U(8), dlg.row_h - U(2), ui.radius, on ? ui.sel : ui.row, 1, 0, 0);
			d_text(x + U(4), ry + (dlg.row_h - U(2) - lt) / 2, w - U(30), ui.f_text, dlg.rows[i], on ? ui.seltext : ui.text, 0, 1);
			if (dlg.lit[i]) d_icon(x + w - U(10), ry + dlg.row_h / 2, RYUI_I_CHECK, U(16), on ? ui.seltext : ui.good, 1);
		}
	} else if (dlg.n > 2) {
		int bw = (w - U(8)) / 3, by = dlg.y + dlg.h - U(8) - dlg.row_h;
		for (i = 0; i < dlg.n; i++) {
			bool on = i == dlg.focus;
			d_box(x + i * (bw + U(4)), by, bw, dlg.row_h, ui.radius, on ? ui.sel : ui.row, 1, ui.border, U(1));
			d_text(x + i * (bw + U(4)) + U(3), by + (dlg.row_h - lt) / 2, bw - U(6), ui.f_text, dlg.buttons[i], on ? ui.seltext : ui.text, 1, 1);
		}
	}
}

static void dlg_open(int kind, const char *title, const char *body)
{
	const char *l, *r;
	dlg.kind = kind;
	dlg.turn++;
	dlg.show = false;
	dlg.text[0] = dlg.error[0] = 0;
	ui_cp(dlg.title, sizeof dlg.title, title);
	ui_cp(dlg.body, sizeof dlg.body, body);
	l = kind == D_MENU || dlg.n > 2 ? TR("Select") : dlg.buttons[dlg.n - 1];
	r = kind == D_MENU ? TR("Back") : dlg.n == 2 ? dlg.buttons[0] : dlg.n > 2 ? TR("Back") : "";
	if (!running) return;
	if (dlg.open && ui_mtop()) {
		ui_cp(ui_mtop()->lsk, sizeof ui_mtop()->lsk, l);
		ui_cp(ui_mtop()->rsk, sizeof ui_mtop()->rsk, r);
		ui_set_softkeys(l, r);
	} else {
		ui_modal_t *m = ui_modal_push(0, l, r, dlg_key, NULL);
		if (!m) return;
		dlg.open = true;
		dlg.root = m->root;
		lv_obj_add_event_cb(m->root, on_modal_draw, LV_EVENT_DRAW_MAIN, NULL);
		lv_obj_set_clickable(m->root, true);
		lv_obj_add_event_cb(m->root, on_modal_touch, LV_EVENT_CLICKED, NULL);
	}
	dlg_size();
	lv_obj_invalidate(dlg.root);
}

static void dlg_buttons(const char *const *buttons, int n)
{
	int i;
	if (!buttons || n < 1) { ui_cp(dlg.buttons[0], sizeof dlg.buttons[0], TR("OK")); dlg.n = 1; }
	else {
		dlg.n = n < RYUI_BUTTONS ? n : RYUI_BUTTONS;
		for (i = 0; i < dlg.n; i++) ui_cp(dlg.buttons[i], sizeof dlg.buttons[i], buttons[i]);
	}
	dlg.focus = dlg.n - 1;
}

void ryui_alert(const char *title, const char *body, const char *const *buttons, int n, void (*done)(int button))
{
	dlg_buttons(buttons, n);
	dlg.done = done;
	dlg_open(D_ALERT, title, body);
}

void ryui_ask(const char *title, const char *body, const char *const *buttons, int n, int kind, int max, bool (*done)(int button, const char *text))
{
	dlg_buttons(buttons, n);
	dlg.ask = done;
	dlg.input = kind;
	dlg.max = clampi(max, 1, (int)sizeof dlg.text - 1);
	dlg_open(D_ASK, title, body);
}

void ryui_ask_error(const char *error)
{
	ui_cp(dlg.error, sizeof dlg.error, error);
	memset(dlg.text, 0, sizeof dlg.text);
	if (dlg.open) lv_obj_invalidate(dlg.root);
}

static void dlg_close(void)
{
	if (!dlg.open) return;
	dlg.open = false;
	ui_modal_pop();
}

/* a callback may open the next dialog */
static void dlg_finish(int answer)
{
	int turn = dlg.turn;
	if (dlg.kind == D_ASK) {
		char text[sizeof dlg.text];
		bool keep;
		memcpy(text, dlg.text, sizeof text);
		memset(dlg.text, 0, sizeof dlg.text);
		keep = dlg.ask && dlg.ask(answer, text);
		memset(text, 0, sizeof text);
		if (dlg.turn == turn && !keep) dlg_close();
		else if (dlg.open) lv_obj_invalidate(dlg.root);
	} else {
		bool menu = dlg.kind == D_MENU;
		void (*done)(int) = dlg.done;
		dlg_close();
		if (menu) {
			ryui_node *p = ryui_top(), *t = p ? lsk_tools(p) : NULL;
			if (t && answer >= 0 && answer < t->nkids && t->kids[answer]->fn) t->kids[answer]->fn(t->kids[answer], t->kids[answer]->data);
		} else if (done) done(answer);
	}
	dirty = true;
	settle();
}

static void utf8_key(uint32_t k, char out[4])
{
	if (k < 0x80) { out[0] = (char)k; out[1] = 0; }
	else { out[0] = (char)(0xc0 | (k >> 6 & 0x1f)); out[1] = (char)(0x80 | (k & 0x3f)); out[2] = 0; }
}
static bool is_text(uint32_t k) { return k >= 32 && k != LV_KEY_DEL && k < 0x100; }

static void dlg_key(ui_modal_t *m, uint32_t k)
{
	bool field = dlg.kind == D_ASK, list = dlg.kind == D_MENU || (dlg.n > 2);
	(void)m;
	if (field && k == LV_KEY_BACKSPACE) {
		dlg.text[before(dlg.text, (unsigned)strlen(dlg.text))] = 0;
	} else if (field && is_text(k)) {
		char s[4];
		size_t len = strlen(dlg.text), n = 0;
		const char *p = dlg.text;
		utf8_key(k, s);
		while (*p) { next_cp(&p); n++; }
		if ((int)n < dlg.max && len + strlen(s) < sizeof dlg.text && allowed(dlg.input, s)) { strcpy(dlg.text + len, s); dlg.error[0] = 0; }
	} else if (field && k == LV_KEY_UP && (dlg.input == RYUI_PASSWORD || dlg.input == RYUI_PIN)) {
		dlg.show = !dlg.show;
	} else if (k == LV_KEY_ENTER || k == LV_KEY_HOME) {
		dlg_finish(list ? dlg.focus : dlg.n - 1);
		return;
	} else if (k == LV_KEY_ESC) {
		dlg_finish(dlg.kind != D_MENU && dlg.n == 2 ? 0 : -1);
		return;
	} else if (k == LV_KEY_BACKSPACE || k == KEY_ACT + RYUI_ACT_HANGUP) {
		dlg_finish(-1);
		return;
	} else if (list && (k == LV_KEY_UP || k == LV_KEY_LEFT)) {
		dlg.focus = (dlg.focus + dlg.n - 1) % dlg.n;
	} else if (list && (k == LV_KEY_DOWN || k == LV_KEY_RIGHT)) {
		dlg.focus = (dlg.focus + 1) % dlg.n;
	}
	caret_on = true;
	if (dlg.open) lv_obj_invalidate(dlg.root);
}

static void on_modal_touch(lv_event_t *e)
{
	lv_point_t p;
	int i, w = dlg.w - U(20);
	(void)e;
	if (!lv_indev_active()) return;
	lv_indev_get_point(lv_indev_active(), &p);
	if (dlg.kind == D_MENU) {
		i = p.y >= dlg.y + dlg.list_y ? (p.y - dlg.y - dlg.list_y) / dlg.row_h + menu_first() : -1;
		if (p.x >= dlg.x && p.x < dlg.x + dlg.w && i >= 0 && i < dlg.n && p.y < dlg.y + dlg.h) { dlg_finish(i); return; }
	} else if (dlg.n > 2 && p.y >= dlg.y + dlg.h - U(8) - dlg.row_h && p.y < dlg.y + dlg.h) {
		i = (p.x - dlg.x - U(10)) / ((w - U(8)) / 3 + U(4));
		if (p.x >= dlg.x + U(10) && i < dlg.n) { dlg_finish(i); return; }
	}
	if (p.x < dlg.x || p.x >= dlg.x + dlg.w || p.y < dlg.y || p.y >= dlg.y + dlg.h) dlg_finish(-1);
}

static void open_tools(ryui_node *t)
{
	dlg.n = t->nkids < 16 ? t->nkids : 16;
	for (dlg.focus = 0; dlg.focus < dlg.n; dlg.focus++) {
		ryui_node *k = t->kids[dlg.focus];
		ui_cp(dlg.rows[dlg.focus], sizeof dlg.rows[0], k->title ? k->title : symbol(k->icon) ? symbol(k->icon) : "?");
		dlg.lit[dlg.focus] = k->on;
	}
	dlg.focus = 0;
	dlg_open(D_MENU, NULL, NULL);
}

/* ================================================================== the file picker: a page of its own */
static struct { char dir[768], exts[8][16]; int nexts, n; bool failed; ui_pe_t *e; void (*picked)(const char *); ryui_node *page; } pk;

static void pk_load(void)
{
	DIR *d = opendir(pk.dir);
	struct dirent *de;
	int i;
	pk.n = 0;
	pk.failed = !d;
	while (d && pk.n < UI_PICK_MAX && (de = readdir(d))) {
		struct stat st;
		const char *x = strrchr(de->d_name, '.');
		bool dir, ok = !pk.nexts;
		if (de->d_name[0] == '.' || strlen(de->d_name) >= sizeof pk.e[0].name || fstatat(dirfd(d), de->d_name, &st, 0)) continue;
		dir = S_ISDIR(st.st_mode);
		for (i = 0; x && i < pk.nexts; i++) ok |= !strcasecmp(x, pk.exts[i]);
		if (!dir && !(S_ISREG(st.st_mode) && ok)) continue;
		ui_cp(pk.e[pk.n].name, sizeof pk.e[0].name, de->d_name);
		pk.e[pk.n++].dir = dir;
	}
	if (d) closedir(d);
	qsort(pk.e, (size_t)pk.n, sizeof *pk.e, ui_pe_cmp);
	if (pk.page) { pk.page->fnode = NULL; pk.page->fresh = true; pk.page->scroll = 0; }
}

static void pk_up(ryui_node *n, void *data)
{
	char *s = strrchr(pk.dir, '/');
	(void)n; (void)data;
	if (s == pk.dir) pk.dir[1] = 0; else if (s) *s = 0;
	pk_load();
}

static void pk_open(ryui_node *n, void *data)
{
	ui_pe_t *e = &pk.e[(int)(intptr_t)data];
	void (*picked)(const char *) = pk.picked;
	char path[1024];
	(void)n;
	snprintf(path, sizeof path, "%s%s%s", pk.dir, strcmp(pk.dir, "/") ? "/" : "", e->name);
	if (e->dir) {
		if (strlen(path) < sizeof pk.dir) { strcpy(pk.dir, path); pk_load(); }
		return;
	}
	ryui_back();
	if (picked) picked(path);
}

static void pk_build(ryui_node *p, void *data)
{
	int i;
	(void)data;
	ryui_section(p, pk.dir);
	ryui_scroll_here(p);
	if (strcmp(pk.dir, "/")) {
		ryui_node *r = ryui_row(p, TR("Parent folder"), NULL);
		ryui_icon(r, RYUI_I_PARENT);
		ryui_on(r, pk_up, NULL);
	}
	for (i = 0; i < pk.n; i++) {
		ryui_node *r = ryui_row(p, pk.e[i].name, NULL);
		ryui_icon(r, pk.e[i].dir ? RYUI_I_FOLDER : RYUI_I_FILE);
		ryui_on(r, pk_open, (void *)(intptr_t)i);
	}
	if (!pk.n) ryui_empty(p, RYUI_I_FOLDER, pk.failed ? TR("Could not open this folder") : TR("No files here"));
}

static void pk_closed(ryui_node *p, void *data)
{
	(void)data;
	if (pk.page != p) return;
	free(pk.e);
	pk.e = NULL;
	pk.page = NULL;
}

void ryui_pick_file(const char *title, const char *dir, const char *const *exts, int nexts, void (*picked)(const char *path))
{
	int i;
	free(pk.e);
	if (!(pk.e = calloc(UI_PICK_MAX, sizeof *pk.e))) return;
	ui_cp(pk.dir, sizeof pk.dir, dir && *dir ? dir : "/");
	pk.nexts = nexts < 8 ? nexts : 8;
	for (i = 0; i < pk.nexts; i++) ui_cp(pk.exts[i], sizeof pk.exts[i], exts[i]);
	pk.picked = picked;
	pk.page = NULL;
	pk_load();
	pk.page = ryui_page(title ? title : "", false);
	ryui_page_build(pk.page, pk_build, NULL);
	ryui_page_closed(pk.page, pk_closed, NULL);
	ryui_push(pk.page);
}

/* ================================================================== keys */
static void activate(ryui_node *n)
{
	if (n->kind == N_FIELD || n->kind == N_WHEEL) { ryui_focus(n); return; }
	if (n->fn) n->fn(n, n->data);
	else if (n->sfn && n->kind == N_ROW) n->sfn(n, n->sdata);
	dirty = true;
}

static void adjust(ryui_node *n, int to)
{
	to = clampi(to, 0, 100);
	if (to == n->v) return;
	n->v = to;
	if (n->fn) n->fn(n, n->data);
	dirty = true;
}

static int action_of(uint32_t k)
{
	switch (k) {
	case LV_KEY_UP: return RYUI_ACT_UP;
	case LV_KEY_DOWN: return RYUI_ACT_DOWN;
	case LV_KEY_LEFT: return RYUI_ACT_LEFT;
	case LV_KEY_RIGHT: return RYUI_ACT_RIGHT;
	case LV_KEY_ENTER: return RYUI_ACT_ACTIVATE;
	case LV_KEY_ESC: return RYUI_ACT_BACK;
	case LVK_TAB: case LV_KEY_NEXT: return RYUI_ACT_NEXT;
	case LV_KEY_BACKSPACE: return RYUI_ACT_ERASE;
	case LV_KEY_HOME: return RYUI_ACT_MENU;
	case ' ': return RYUI_ACT_SPACE;
	}
	return k > KEY_ACT && k <= KEY_ACT + RYUI_ACT_ZOOM_OUT ? (int)(k - KEY_ACT) : RYUI_ACT_NONE;
}

static void soft_left(ryui_node *p, ryui_node *v)
{
	ryui_node *t;
	if (p->action) { if (!p->action->off) activate(p->action); }
	else if ((t = lsk_tools(p))) open_tools(t);
	else if (editing(v)) move_to(v, NULL);
	else if (v->dflt && (!v->fnode || v->fnode->kind == N_WHEEL)) activate(v->dflt);
	else if (v->fnode) activate(v->fnode);
}

/* a row up or down, into the next grid at about the same column */
static int thumb_next(int m, int i, int d)
{
	ryui_node **c = chain_nodes, *g = c[i]->parent;
	int a = i, b = i, cols = g->cols, col, row, j, lo, hi;
	while (a > 0 && c[a - 1]->parent == g) a--;
	while (b + 1 < m && c[b + 1]->parent == g) b++;
	col = (i - a) % cols;
	row = (i - a) / cols;
	if (d > 0 && row < (b - a) / cols) return i + cols < b ? i + cols : b;
	if (d < 0 && row > 0) return i - cols;
	j = d > 0 ? b + 1 : a - 1;
	if (j < 0 || j >= m || c[j]->kind != N_THUMB) return j;
	for (lo = j; lo > 0 && c[lo - 1]->parent == c[j]->parent; lo--) ;
	for (hi = j; hi + 1 < m && c[hi + 1]->parent == c[j]->parent; hi++) ;
	if (d < 0) lo += (hi - lo) / c[j]->parent->cols * c[j]->parent->cols;
	return lo + col < hi ? lo + col : hi;
}

static void page_key(ryui_node *p, int act, uint32_t k)
{
	ryui_node *v = view(p), *f = v->fnode, *g;
	int m = chain(v), i = f ? chain_at(f, m) : -1, j, d;
	if (act == RYUI_ACT_MENU) { soft_left(p, v); return; }
	if (f && f->kind == N_FIELD) {
		if (act == RYUI_ACT_ACTIVATE) {
			if (f->sfn) { f->sfn(f, f->sdata); dirty = true; return; }
			for (j = i + 1; j < m && chain_nodes[j]->parent == f; j++) ;
			move_to(v, i >= 0 && j < m ? chain_nodes[j] : NULL);
			return;
		}
		if (act == RYUI_ACT_BACK || act == RYUI_ACT_HANGUP) {
			if (f->sfn) { leave_field(v, true); ryui_back(); }
			else leave_field(v, false);
			return;
		}
		if (act == RYUI_ACT_ERASE || k == LV_KEY_DEL) { if (!f->off && erase(f, k == LV_KEY_DEL)) dirty = true; return; }
		if (act == RYUI_ACT_LEFT || act == RYUI_ACT_RIGHT) {
			unsigned at = act == RYUI_ACT_LEFT ? before(f->value, f->cursor) : after(f->value, f->cursor);
			caret_on = true;
			d = act == RYUI_ACT_LEFT ? -1 : 1;
			if (!f->value[0] && p->tab + d >= 0 && p->tab + d < p->npanes) { ryui_tab_show(p, p->tab + d); return; }
			if (at == f->cursor && act == RYUI_ACT_RIGHT && i + 1 < m && chain_nodes[i + 1]->parent == f) move_to(v, chain_nodes[i + 1]);
			f->cursor = at;
			return;
		}
	}
	if ((act == RYUI_ACT_ACTIVATE || act == RYUI_ACT_SPACE) && (!f || f->kind == N_WHEEL) && v->dflt && focusable(v->dflt)) { activate(v->dflt); return; }
	if (f && f->kind == N_WHEEL) {
		if (act == RYUI_ACT_UP || act == RYUI_ACT_DOWN) { f->parent->typed = 0; wheel_set(f, f->v + (act == RYUI_ACT_UP ? 1 : -1)); return; }
		if (act == RYUI_ACT_ACTIVATE) { move_to(v, i + 1 < m ? chain_nodes[i + 1] : NULL); return; }
		/* the last control of a page would hold the focus: Back leaves it */
		if (act == RYUI_ACT_BACK) {
			for (j = i; j >= 0 && chain_nodes[j]->parent == f->parent; j--) ;
			if (j >= 0) { move_to(v, chain_nodes[j]); return; }
		}
	}
	if (act == RYUI_ACT_ERASE && (g = find(v, is_shift)) && g->typed) { g->entry /= 10; g->typed = g->entry != 0; shift_set(g); return; }
	if (act == RYUI_ACT_NEXT && p->npanes) { ryui_tab_show(p, (p->tab + 1) % p->npanes); return; }
	if (act == RYUI_ACT_UP || act == RYUI_ACT_DOWN || act == RYUI_ACT_NEXT) {
		d = act == RYUI_ACT_UP ? -1 : 1;
		if (i < 0) j = m && d > 0 ? 0 : -1;
		else if (f->kind == N_THUMB) j = thumb_next(m, i, d);
		else if (in_line(f)) {
			for (j = i; j >= 0 && j < m && chain_nodes[j]->parent == f->parent; j += d) ;
			if (d < 0 && j >= 0 && in_line(chain_nodes[j])) while (j > 0 && chain_nodes[j - 1]->parent == chain_nodes[j]->parent) j--;
		} else j = i + d;
		if (j >= 0 && j < m) move_to(v, chain_nodes[j]);
		else if (act != RYUI_ACT_NEXT) v->scroll = clampi(v->scroll + d * U(40), 0, v->max);
		return;
	}
	if (act == RYUI_ACT_LEFT || act == RYUI_ACT_RIGHT) {
		d = act == RYUI_ACT_LEFT ? -1 : 1;
		if (f && f->kind == N_LEVEL) { adjust(f, f->v + d * 10); return; }
		if (f && (in_line(f) || f->parent->kind == N_FIELD) && i + d >= 0 && i + d < m) { move_to(v, chain_nodes[i + d]); return; }
		if (p->npanes) { ryui_tab_show(p, p->tab + d); return; }
		return;
	}
	if (act == RYUI_ACT_SPACE && f && f->kind == N_ROW && f->sfn) { f->sfn(f, f->sdata); dirty = true; return; }
	if ((act == RYUI_ACT_ACTIVATE || act == RYUI_ACT_SPACE) && f) { activate(f); return; }
	if (act == RYUI_ACT_PAGE_UP || act == RYUI_ACT_PAGE_DOWN) {
		v->scroll = clampi(v->scroll + (act == RYUI_ACT_PAGE_UP ? -1 : 1) * (v->r1 - v->r0) * 3 / 4, 0, v->max);
		return;
	}
	if (act == RYUI_ACT_BACK || act == RYUI_ACT_ERASE || act == RYUI_ACT_HANGUP) ryui_back();
}

void ryui_act(int act)
{
	ryui_node *p = ryui_top();
	if (p) page_key(p, act, 0);
}

static void on_key(uint32_t k)
{
	ryui_node *p = ryui_top();
	int act = action_of(k);
	if (!p) return;
	if (!(act && on_action && on_action(act))) {
		p = ryui_top();
		if (is_text(k) && (k != ' ' || editing(view(p)) || !view(p)->fnode)) {
			char s[4];
			utf8_key(k, s);
			if (k == ' ' && !editing(view(p)) && view(p)->dflt) page_key(p, act, k);
			else if (!ryui_text(s) && on_text) on_text(s);
		} else page_key(p, act, k);
	}
	settle();
}

/* ================================================================== touch */
enum { G_NONE, G_TAP, G_SCROLL, G_LEVEL, G_WHEEL, G_CANVAS };
static int gesture, down_x, down_y, last_y, down_scroll, down_value;
static uint32_t down_ms;
static float fling;

static ryui_node *hit(ryui_node *v, ryui_node *n, int x, int y)
{
	int i, ky;
	ryui_node *k, *h;
	for (i = n->nkids - 1; i >= 0; i--) {
		k = n->kids[i];
		if (k->kind == N_TOOLS) continue;
		if ((h = hit(v, k, x, y))) return h;
		if (!focusable(k) && k->kind != N_PAD && !(k->kind == N_CANVAS && k->touch)) continue;
		if (k->scrolls && (y < v->r0 || y >= v->r1)) continue;
		ky = y + (k->scrolls ? v->scroll : 0);
		if (x >= k->x && x < k->x + k->w && ky >= k->y && ky < k->y + k->h) return k;
	}
	return NULL;
}

static void slide(ryui_node *n, int x) { adjust(n, (x - side() - U(8)) * 100 / (n->w - 2 * side() - U(16))); }

static void tapped(ryui_node *v, ryui_node *n, int x, int y)
{
	int ky = y + (n->scrolls ? v->scroll : 0);
	if (n->kind == N_WHEEL) {
		int row = (ky - n->y) * 3 / n->h;
		n->parent->typed = 0;
		if (v->fnode != n) move_to(v, n);
		if (row != 1) wheel_set(n, n->v + (row < 1 ? 1 : -1));
	} else if (n->kind == N_PAD) {
		int k = (ky - n->y) * pad_rows(n) / n->h * 3 + clampi((x - side()) * 3 / (n->w - 2 * side()), 0, 2);
		if (k < 0 || k >= (int)strlen(n->title)) return;
		if (k < 16 && n->alts[k] && n->alts[k][0] && ms_now() - down_ms >= LONG_MS) ui_cp(typed, sizeof typed, n->alts[k]);
		else { typed[0] = n->title[k]; typed[1] = 0; }
		if (n->fn) n->fn(n, n->data);
		dirty = true;
	} else if (n->kind == N_ROW && n->tail == T_SWITCH && n->sfn && x >= n->x + n->w - U(56)) {
		n->sfn(n, n->sdata);
		dirty = true;
	} else {
		if (n->kind != N_CANVAS && n != page_of(n)->action && n->kind != N_BUTTON) move_to(v, n);
		activate(n);
	}
}

static void on_touch(lv_event_t *e)
{
	lv_event_code_t code = lv_event_get_code(e);
	lv_indev_t *in = lv_indev_active();
	ryui_node *p = ryui_top(), *v;
	lv_point_t at;
	lv_area_t c;
	int x, y;
	if (!p || !in || lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER) return;
	v = view(p);
	lv_indev_get_point(in, &at);
	lv_obj_get_coords(ui_content, &c);
	x = at.x - c.x1;
	y = at.y - c.y1;
	if (code == LV_EVENT_PRESSED) {
		down_x = x; down_y = last_y = y; down_ms = ms_now(); down_scroll = v->scroll;
		gesture = G_TAP;
		held = y < tabs_h(p) ? NULL : hit(v, v, x, y);
		if (fabsf(fling) > 1) held = NULL;
		fling = 0;
		if (held && held->kind == N_CANVAS) gesture = held->touch(RYUI_DOWN, x / scale, y / scale) ? G_CANVAS : G_TAP;
	} else if (code == LV_EVENT_PRESSING && gesture != G_NONE) {
		int dx = x - down_x, dy = y - down_y;
		if (gesture == G_CANVAS) {
			if (!held || !held->touch) gesture = G_NONE;
			else if ((dx || dy) && !held->touch(RYUI_MOVE, x / scale, y / scale)) gesture = G_NONE;
		} else if (gesture == G_TAP && abs(dx) + abs(dy) > U(8)) {
			gesture = held && held->kind == N_LEVEL && abs(dx) > abs(dy) ? G_LEVEL : held && held->kind == N_WHEEL ? G_WHEEL : G_SCROLL;
			if (held && held->kind == N_WHEEL) { down_value = held->v; move_to(v, held); }
		}
		if (gesture == G_LEVEL && held) slide(held, x);
		if (gesture == G_WHEEL && held) wheel_set(held, down_value + dy / (held->h / 3));
		if (gesture == G_SCROLL) {
			v->scroll = clampi(down_scroll - dy, 0, v->max);
			fling = fling * .5f + (last_y - y) * .5f;
		}
		last_y = y;
	} else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		bool up = code == LV_EVENT_RELEASED;
		int was = gesture;
		ryui_node *h = held;
		gesture = G_NONE;
		held = NULL;
		if (was == G_CANVAS && h && h->touch) h->touch(up ? RYUI_UP : RYUI_CANCEL, x / scale, y / scale);
		else if (was == G_TAP && up) {
			if (y < tabs_h(p)) ryui_tab_show(p, (x - U(2)) * p->npanes / (screen_w - U(4)));
			else if (h && h->kind == N_LEVEL) { move_to(v, h); slide(h, x); }
			else if (h) tapped(v, h, x, y);
		} else if (was == G_SCROLL && !up) fling = 0;
	} else return;
	settle();
}

static void on_softkey(lv_event_t *e)
{
	uint32_t k = lv_event_get_user_data(e) ? LV_KEY_ESC : LV_KEY_HOME;
	if (ui_mtop()) dlg_key(ui_mtop(), k);
	else on_key(k);
}

/* ================================================================== posts and the loop */
struct post { struct post *next; void (*fn)(void *); void *data; };
static pthread_mutex_t post_lock = PTHREAD_MUTEX_INITIALIZER;
static struct post *post_first, **post_last = &post_first;

void ryui_post(void (*fn)(void *data), void *data)
{
	struct post *p = malloc(sizeof *p);
	if (!p) abort();
	p->next = NULL; p->fn = fn; p->data = data;
	pthread_mutex_lock(&post_lock);
	*post_last = p;
	post_last = &p->next;
	pthread_mutex_unlock(&post_lock);
}

static void drain(void)
{
	struct post *p, *next;
	pthread_mutex_lock(&post_lock);
	p = post_first;
	post_first = NULL;
	post_last = &post_first;
	pthread_mutex_unlock(&post_lock);
	for (; p; p = next) { next = p->next; p->fn(p->data); free(p); }
}

static void on_frame(lv_timer_t *t)
{
	static uint32_t last, blink, status;
	uint32_t now = ms_now();
	float dt = last ? fminf(.1f, (now - last) / 1000.f) : FRAME_MS / 1000.f;
	ryui_node *p, *v;
	(void)t;
	last = now;
	drain();
	if (!(p = ryui_top())) return;
	v = view(p);
	if (p->poll && now - p->polled >= p->poll) { p->polled = now; dirty = true; }
	if (gesture == G_NONE && fabsf(fling) >= 1) {
		v->scroll = clampi(v->scroll + (int)fling, 0, v->max);
		fling = v->scroll == 0 || v->scroll == v->max ? 0 : fling * .92f;
	} else if (gesture == G_NONE) fling = 0;
	if (now - blink >= 500) {
		blink = now;
		caret_on = !caret_on;
		if (dlg.open && dlg.kind == D_ASK) lv_obj_invalidate(dlg.root);
	}
	if (!status || now - status >= 10000) {
		char s[64];
		status = now;
		ui_status_text(s, sizeof s);
		ui_set_status(s);
		img_drop(NULL, 30000);
	}
	if (on_step && on_step(dt)) canvas_turn++;
	if ((p = ryui_top()) && p->step && p->step(dt)) canvas_turn++;
	settle();
}

/* the app lets go of what must not outlast it on the screen */
static void on_freeze(void)
{
	uint32_t t = ms_now();
	away = true;
	while (on_step && on_step(.02f) && ms_now() - t < 600) usleep(20000);
	away = false;
}

#if !defined(TARGET_SDL) && !defined(TARGET_HEADLESS)
static uint32_t extra_key(int code, int value)
{
	switch (code) {
	/* held, it would press what the first press brought up */
	case KEY_ENTER: case KEY_KPENTER: case KEY_OK: return value == 2 ? LVK_SKIP : 0;
	case KEY_PHONE: case KEY_PICKUP_PHONE: return KEY_ACT + RYUI_ACT_CALL;
	case KEY_HANGUP_PHONE: return KEY_ACT + RYUI_ACT_HANGUP;
	case KEY_CAMERA: return KEY_ACT + RYUI_ACT_CAMERA;
	case KEY_ZOOMIN: case KEY_VOLUMEUP: return KEY_ACT + RYUI_ACT_ZOOM_IN;
	case KEY_ZOOMOUT: case KEY_VOLUMEDOWN: return KEY_ACT + RYUI_ACT_ZOOM_OUT;
	case KEY_PAGEUP: return KEY_ACT + RYUI_ACT_PAGE_UP;
	case KEY_PAGEDOWN: return KEY_ACT + RYUI_ACT_PAGE_DOWN;
	case KEY_MENU: return LV_KEY_HOME;
	}
	return 0;
}
#endif

/* the built-in fonts stop at ASCII: a system font has the rest, without one typography shows as its plain form */
static bool (*plain_get[4])(const lv_font_t *, lv_font_glyph_dsc_t *, uint32_t, uint32_t);
static lv_font_t plain_font[4], *beyond[4];
static const lv_font_t *f_large;
static bool plain_glyph(const lv_font_t *f, lv_font_glyph_dsc_t *d, uint32_t c, uint32_t next)
{
	bool (*get)(const lv_font_t *, lv_font_glyph_dsc_t *, uint32_t, uint32_t) = plain_get[f - plain_font];
	if (get(f, d, c, next)) return true;
	if (beyond[f - plain_font]) return false;
	switch (c) {
	case 0xa0: case 0x202f: c = ' '; break;
	case 0xb7: c = 0x2022; break;
	case 0x2010: case 0x2011: case 0x2012: case 0x2013: case 0x2014: case 0x2212: c = '-'; break;
	case 0x2018: case 0x2019: c = '\''; break;
	case 0x201c: case 0x201d: case 0x201e: case 0xab: case 0xbb: c = '"'; break;
	case 0x2026: c = '.'; break;
	default: return false;
	}
	return get(f, d, c, next);
}
static void plain_fonts(void)
{
	const lv_font_t **f[] = { &ui.f_title, &ui.f_text, &ui.f_small, &f_large };
	int i;
	f_large = ui_builtin(U(24));
	for (i = 0; i < 4; i++) {
		plain_font[i] = **f[i];
		plain_get[i] = plain_font[i].get_glyph_dsc;
		plain_font[i].get_glyph_dsc = plain_glyph;
		if ((beyond[i] = ttf("Ubuntu-Regular.ttf", ui_lh(*f[i]) - plain_font[i].base_line))) {
			beyond[i]->fallback = plain_font[i].fallback;
			plain_font[i].fallback = beyond[i];
		}
		*f[i] = &plain_font[i];
	}
}

/* lvui's sizes are for 240 lines */
static void scale_theme(void)
{
	int *px[] = { &ui.radius, &ui.head_h, &ui.bar_h, &ui.tab_h, &ui.row_h, &ui.pad };
	unsigned i;
	if (scale == 1) return;
	for (i = 0; i < sizeof px / sizeof *px; i++) *px[i] = U(*px[i]);
	for (i = 0; i < 4; i++) {
		char *sp = strrchr(ui.fspec[i], ' ');
		int size = sp ? atoi(sp + 1) : 0;
		if (size > 0) snprintf(sp + 1, sizeof ui.fspec[i] - (size_t)(sp + 1 - ui.fspec[i]), "%d", U(size));
	}
	ui_fonts_stash();
	ui_fonts_apply();
	ui_fonts_free_old();
}

int ryui_run(const char *title, const char *app_id, ryui_node *first)
{
	static char *args[] = { "libryui", NULL };
	static const lv_event_code_t touches[] = { LV_EVENT_PRESSED, LV_EVENT_PRESSING, LV_EVENT_RELEASED, LV_EVENT_PRESS_LOST };
	lv_group_t *group;
	const char *root = getenv("E5_ROOT");
	char dir[280];
	unsigned i;
	if (!domain) ryui_translations(app_id, NULL);
	if (screen_w <= 0) { fprintf(stderr, "libryui: no screen\n"); return 1; }
	if (first) ryui_push(first);
	if (lva_init(1, args, &group)) return 1;
	snprintf(dir, sizeof dir, "%s/menu", root ? root : "");
	ui_init(root ? dir : ".", group);
	ui_theme_load(NULL);
	scale_theme();
	plain_fonts();
	ui_frame_build(title ? title : "");
	ui_app_key = on_key;
	lv_obj_add_event_cb(ui_content, on_draw, LV_EVENT_DRAW_MAIN, NULL);
	lv_obj_set_clickable(ui_content, true);
	for (i = 0; i < sizeof touches / sizeof *touches; i++) lv_obj_add_event_cb(ui_content, on_touch, touches[i], NULL);
	for (i = 0; i < 2; i++) {
		lv_obj_t *b = ui_box(ui_bar, i ? ui.w / 2 : 0, 0, ui.w / 2, ui.bar_h, 0);
		lv_obj_set_style_bg_opa(b, LV_OPA_TRANSP, 0);
		lv_obj_set_clickable(b, true);
		lv_obj_add_event_cb(b, on_softkey, LV_EVENT_CLICKED, (void *)(uintptr_t)i);
	}
#if !defined(TARGET_SDL) && !defined(TARGET_HEADLESS)
	lvk_extra = extra_key;
#endif
	lva_on_freeze = on_freeze;
	drain(); /* may push more pages */
	if (!ryui_top()) return 1;
	running = true;
	dirty = true; /* the caps are known now */
	settle();
	lv_timer_create(on_frame, FRAME_MS, NULL);
	if (!quitting) lva_loop();
	running = false;
	return 0;
}

/* ================================================================== translation */
static void bind_domain(const char *name, const char *dir)
{
	bindtextdomain(name, dir ? dir : LOCALEDIR);
	bind_textdomain_codeset(name, "UTF-8");
}
void ryui_translations(const char *name, const char *dir)
{
	if (!domain) { setlocale(LC_MESSAGES, ""); bind_domain("libryui", NULL); }
	free(domain);
	domain = copy(name ? name : "");
	if (*domain) bind_domain(domain, dir);
}
const char *ryui_tr(const char *s) { return s && *s && domain && *domain ? dgettext(domain, s) : s; }
const char *ryui_tr_n(const char *one, const char *many, unsigned long n)
{
	return domain && *domain ? dngettext(domain, one, many, n) : n == 1 ? one : many;
}
const char *ryui_weekday(int d, bool short_name)
{
	static const char *const full[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
	static const char *const cut[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
	return d < 0 || d > 6 ? "" : TR(short_name ? cut[d] : full[d]);
}
static const char *const months[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
static const char *const months_cut[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
const char *ryui_month(int m) { return m < 0 || m > 11 ? "" : TR(months[m]); }
const char *ryui_month_short(int m) { return m < 0 || m > 11 ? "" : TR(months_cut[m]); }

/* ================================================================== painting for the apps, in units */
void ryui_paint_fill(float x, float y, float w, float h, float radius, uint32_t rgb, float alpha)
{
	d_box(U(x), U(y), U(w), U(h), U(radius), rgb, alpha, 0, 0);
}
void ryui_paint_shade(float x, float y, float w, float h, float top, float bottom) { d_shade(U(x), U(y), U(w), U(h), top, bottom); }
void ryui_paint_text(float x, float y, float w, const char *text, int size, int align, uint32_t rgb, float alpha)
{
	const lv_font_t *f = size == RYUI_SMALL ? ui.f_small : size == RYUI_LARGE ? f_large : ui.f_text;
	int tw = text_w(f, text) + 1, px = U(x), py = U(y) - (ui_lh(f) - f->base_line);
	if (w > 0 && tw > U(w)) tw = U(w);
	d_text(px - (align == 1 ? tw / 2 : align == 2 ? tw : 0), py, tw, f, text, rgb, 0, alpha);
}
void ryui_paint_icon(float cx, float cy, int icon, int size, uint32_t rgb, float alpha)
{
	d_icon(U(cx), U(cy), icon, U(size == RYUI_SMALL ? 14 : size == RYUI_LARGE ? 32 : 20), rgb, alpha);
}
void ryui_paint_picture(float x, float y, int pw, int ph, const unsigned char *rgba, float alpha) { d_image(U(x), U(y), pw, ph, rgba, pw, ph, 4, alpha); }

float ryui_paint_wrapped(float x, float y, float w, const char *text, int size, int align, uint32_t rgb, float alpha)
{
	const lv_font_t *f = size == RYUI_SMALL ? ui.f_small : size == RYUI_LARGE ? f_large : ui.f_text;
	int px = U(align == 1 ? x - w / 2 : align == 2 ? x - w : x);
	d_para(px, U(y) - (ui_lh(f) - f->base_line), U(w), f, text, rgb, align, alpha);
	return text_h(f, text, U(w)) / scale;
}

uint32_t ryui_color(int role) { return role == RYUI_PLAIN ? ui.dim : role_rgb(role, ui.text); }

void ryui_paint_panel(float x, float y, float w, float h, int icon, const char *title, const char *value, uint32_t rgb)
{
	bool light = rgb && ((rgb >> 16 & 255) * 299 + (rgb >> 8 & 255) * 587 + (rgb & 255) * 114) / 1000 > 140;
	uint32_t ink = light ? 0x111111 : rgb ? 0xffffff : ui.text;
	d_box(U(x), U(y), U(w), U(h), ui.radius, rgb ? rgb : ui.row, 1, 0, 0);
	d_icon(U(x + 22), U(y + 22), icon, U(16), ink, .8f);
	ryui_paint_text(x + 40, y + 28, w - 54, title, RYUI_MEDIUM, 0, ink, .8f);
	if (value) ryui_paint_text(x + 14, y + 60, w - 28, value, RYUI_LARGE, 0, ink, 1);
}

void ryui_paint_meter(float x, float y, float w, float f, float mark)
{
	f = fminf(fmaxf(f, 0), 1);
	d_box(U(x), U(y), U(w), U(4), U(2), ui.track, 1, 0, 0);
	d_box(U(x), U(y), U(w * f), U(4), U(2), ui.sel, 1, 0, 0);
	if (mark >= 0) d_box(U(x + w * fminf(mark, 1)) - U(1), U(y - 4), U(2), U(12), U(1), ui.text, .7f, 0, 0);
}

void ryui_paint_spinner(float cx, float cy, float radius, float alpha)
{
	float d = radius > 16 ? 6 : 4, phase = ms_now() % 100000 * .004f;
	int i;
	for (i = 0; i < 8; i++) {
		float t = phase + i * .785f;
		d_box(U(cx + cosf(t) * radius - d / 2), U(cy + sinf(t) * radius - d / 2), U(d), U(d), U(d / 2), ui.text, (.15f + .1f * i) * alpha, 0, 0);
	}
}

/* e5-taskd turns the screen off and takes no requests */
void ryui_awake(bool on)
{
	(void)on;
}

bool ryui_overlay(float x, float y, float w, float h, int px[4])
{
	lv_area_t c;
	if (away || !running || ui_mtop() || w <= 0 || h <= 0) return false;
	lv_obj_get_coords(ui_content, &c);
	px[0] = c.x1 + U(x);
	px[1] = c.y1 + U(y);
	px[2] = U(w);
	px[3] = U(h);
	return true;
}

void ryui_paint_image(float x, float y, float w, float h, int pw, int ph, const uint16_t *rgb, uint32_t serial)
{
	struct direct *t = NULL, *old = directs;
	lv_draw_image_dsc_t d;
	lv_area_t r;
	unsigned k;
	if (!rgb || pw <= 0 || ph <= 0) return;
	for (k = 0; k < sizeof directs / sizeof *directs; k++) {
		if (directs[k].src == rgb) t = &directs[k];
		else if (!directs[k].src || (old->src && (int32_t)(directs[k].used - old->used) < 0)) old = &directs[k];
	}
	if (!t || t->serial != serial || t->d.header.w != pw || t->d.header.h != ph) {
		if (!t) t = old;
		if (t->src) lv_image_cache_drop(&t->d);
		memset(&t->d, 0, sizeof t->d);
		t->src = rgb;
		t->serial = serial;
		t->d.header.magic = LV_IMAGE_HEADER_MAGIC;
		t->d.header.cf = LV_COLOR_FORMAT_RGB565;
		t->d.header.w = pw;
		t->d.header.h = ph;
		t->d.header.stride = pw * 2;
		t->d.data_size = (uint32_t)pw * ph * 2;
		t->d.data = (const uint8_t *)rgb;
	}
	t->used = ms_now();
	r.x1 = org_x + U(x);
	r.y1 = org_y + U(y);
	r.x2 = r.x1 + pw - 1;
	r.y2 = r.y1 + ph - 1;
	lv_draw_image_dsc_init(&d);
	d.src = &t->d;
	/* a pixel of rounding is not worth a scaler */
	if (abs(U(w) - pw) > 2 || abs(U(h) - ph) > 2) { d.scale_x = U(w) * 256 / pw; d.scale_y = U(h) * 256 / ph; }
	lv_draw_image(layer, &d, &r);
}
