/**
 * capsule.cpp -- the MaibraCapsule: Maibra inside every Chitralekha app
 * (Docs/Development/Maibra.md §5, §8, §10). See chmaibra.h.
 *
 *   source    a transferable widget dragged past the threshold becomes a
 *             parcel (MANIFEST, WIDGET, BLOCK) handed to /dev/maibra; the
 *             compositor carries it from there.
 *   receiver  an OFFER is accepted, the parcel checked, the element block
 *             loaded into this process (relocated, code made read-execute),
 *             the widget rebuilt at the same window-relative x, y, and its
 *             action wired to the block's MaibraActionHandle.
 *   onward    a received widget can be dragged out again: its parcel is
 *             rebuilt from the block it came with and what MaibraSave says
 *             now, sent as a move, and the widget leaves this app once the
 *             next one has it (Maibra.md §11: transfers are reversible).
 *
 * The /dev/maibra calls and the parcel container are Libs/Maibra; they are
 * compiled into libChitralekha here so apps need no extra library.
 */
#include "chmaibra.h"
#include "../widgets/button.h"
#include "../font.h"
#include "../draw.h"
#include <stdlib.h>
#include <string.h>
#include <sys/_kefile.h>
#include <sys/_ketime.h>
#include <sys/_keproc.h>
#include <sys/mman.h>
#include <_xeneva.h>

#include "../../Maibra/maibra.cpp"
#include "../../Maibra/mbrparcel.cpp"
#include "../../Maibra/mbrblock.cpp"
#include "../../Maibra/maibra_block.h"

#define CHM_MAX_SOURCES   16
#define CHM_MAX_FOREIGN   16
#define CHM_MAX_BLOCKS    16
#define CHM_TICK_MS       50
#define CHM_GHOST_W       256
#define CHM_GHOST_H       160
#define CHM_MAX_STATE     256
#define CHM_DRAG_PX       8
#define CHM_DRAG_MS       200
#define CHM_MAX_BLOCK     (512 * 1024)

/* WIDGET section: tag-length-value records */
#define WT_TYPE   1      /* uint32 kind                 */
#define WT_RECT   2      /* int32 x, y, w, h (window)   */
#define WT_TEXT   3      /* bytes                       */
#define WT_STYLE  4      /* uint16 CH_BUTTON_* flags    */
#define WK_BUTTON 1
#define WK_SURFACE 2     /* drawn by its block; RECT x,y < 0: place at the drop point */

typedef struct {
	uint16_t tag;
	uint16_t len;
} WTlv;

typedef struct {
	ChWidget* w;
	char path[64];
	uint32_t kind;
	int ew, eh;              /* WK_SURFACE: element size in the receiver */
	ChMaibraStateFn state;
} ChmSource;

typedef struct {
	bool used;
	uint32_t crc;
	uint8_t* image;
	size_t size;
	const MaibraElement* el;
	int refs;
	uint8_t* raw;            /* the block as it arrived: sent on with the widget */
	uint32_t raw_len;
	uint32_t flags;          /* MAIBRA_EL_* */
} ChmBlock;

struct _MaibraInst_ {
	bool used;
	uint32_t kind;
	ChWidget* w;
	ChWindow* win;
	ChmBlock* blk;
	void* user;
	bool hover;
	uint64_t last_ms;        /* frame clock */
	char text[64];           /* WIDGET text, style and manifest it came with */
	uint16_t style;
	MbrManifest mf;
	bool has_mf;
};

struct _MaibraCanvas_ {
	ChWindow* win;
	int ox, oy, w, h;
};

static ChWindow* g_accept_win;
static ChmSource g_src[CHM_MAX_SOURCES];
static MaibraInst g_inst[CHM_MAX_FOREIGN];
static ChmBlock g_blk[CHM_MAX_BLOCKS];
static ChMaibraLineFn g_line_fn;
/* ChMaibraSetHome */
static ChWindow* g_home_win;
static char g_home_name[32];
static int g_home_x, g_home_y, g_home_w, g_home_h;
static ChMaibraInsertFn g_insert_fn;

/* frame clock: a thread that posts CH_MAIBRA_TICK_EVENT to the app */
static int g_postbox_fd = -1;
static uint16_t g_main_tid;
static volatile int g_tick_pending;
static bool g_tick_running;

/* press / drag state of the pointer */
static ChWidget* g_press_w;
static ChWindow* g_press_win;
static int g_press_x, g_press_y;
static uint64_t g_press_ms;
static bool g_dragging;

/* a received widget pressed, and one on its way out */
static MaibraInst* g_fpress;
static int g_fpress_x, g_fpress_y;
static uint64_t g_fpress_ms;
static MaibraInst* g_moving;
static int32_t g_moving_xfer = -1;

#define LOG(...) _KePrint("[maibra-cap] " __VA_ARGS__)

/* widgets/button.cpp, not in a header */
void ChButtonDefaultPainter(ChWidget* widget, ChWindow* win);

/* ===================================================================== */
/* host services for element blocks                                       */
/* ===================================================================== */

static void* xs_malloc(size_t n) { return malloc(n); }
static void xs_free(void* p) { free(p); }
static void* xs_memcpy(void* d, const void* s, size_t n) { return memcpy(d, (void*)s, n); }
static void* xs_memset(void* d, int c, size_t n) { return memset(d, c, n); }
static size_t xs_strlen(const char* s) { return strlen(s); }
static uint64_t xs_time(void) { return _KeGetCurrentMS(); }

static void cs_fill_rect(MaibraCanvas* cv, int x, int y, int w, int h, uint32_t c) {
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > cv->w) w = cv->w - x;
	if (y + h > cv->h) h = cv->h - y;
	if (w > 0 && h > 0)
		ChDrawRect(cv->win->canv, cv->ox + x, cv->oy + y, w, h, c);
}

static void cs_draw_text(MaibraCanvas* cv, int x, int y, const char* s, uint32_t c) {
	ChFontSetSize(cv->win->app->baseFont, 11);
	ChFontDrawText(cv->win->canv, cv->win->app->baseFont, (char*)s, cv->ox + x, cv->oy + y, 11, c);
}

static int cs_text_width(MaibraCanvas* cv, const char* s) {
	ChFontSetSize(cv->win->app->baseFont, 11);
	return (int)ChFontGetWidth(cv->win->app->baseFont, (char*)s);
}

static void hs_repaint(MaibraInst* in) {
	if (!in->w->ChPaintHandler)
		return;
	in->w->ChPaintHandler(in->w, in->win);
	ChWindowUpdate(in->win, in->w->x, in->w->y, in->w->w, in->w->h, false, true);
}
static void hs_set_user(MaibraInst* in, void* d) { in->user = d; }
static void* hs_get_user(MaibraInst* in) { return in->user; }
static void hs_get_size(MaibraInst* in, int* w, int* h) {
	*w = in->w->w;
	*h = in->w->h;
}
static int hs_get_text(MaibraInst* in, char* buf, uint32_t cap) {
	const char* t = in->kind == WK_BUTTON ? ((ChButton*)in->w)->title : "";
	if (!cap)
		return 0;
	strncpy(buf, t ? t : "", cap - 1);
	buf[cap - 1] = 0;
	return (int)strlen(buf);
}
static void hs_set_text(MaibraInst* in, const char* s) {
	if (in->kind != WK_BUTTON)
		return;
	ChButton* b = (ChButton*)in->w;
	char* t = (char*)malloc(strlen(s) + 1);
	strcpy(t, s);
	if (b->title)
		free(b->title);
	b->title = t;
	hs_repaint(in);
}
static int hs_host_line(MaibraInst* in, char* buf, uint32_t cap) {
	(void)in;
	if (!g_line_fn || !cap)
		return -1;
	int n = g_line_fn(buf, cap);
	LOG("element read the line '%s'\r\n", n >= 0 ? buf : "");
	return n;
}
static int hs_host_insert(MaibraInst* in, const char* s) {
	if (!g_insert_fn)
		return -1;
	LOG("element inserts '%s'\r\n", s);
	int rc = g_insert_fn(s);
	ChMaibraPaintWidgets(in->win);     /* the document repaint covers us */
	return rc;
}
static void hs_log(const char* s) { _KePrint("[maibra-block] %s\r\n", s); }

/* the block's pixels onto its widget, clipped to the widget and canvas */
static void hs_present(MaibraInst* in, const uint32_t* px, int pitch, int x, int y, int w, int h) {
	ChWidget* wd = in->w;
	ChCanvas* cv = in->win->canv;
	if (!px || !cv || !cv->buffer)
		return;
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > wd->w) w = wd->w - x;
	if (y + h > wd->h) h = wd->h - y;
	int dx = wd->x + x, dy = wd->y + y;
	if (dx + w > (int)cv->canvasWidth) w = (int)cv->canvasWidth - dx;
	if (dy + h > (int)cv->canvasHeight) h = (int)cv->canvasHeight - dy;
	if (w <= 0 || h <= 0)
		return;
	for (int r = 0; r < h; r++)
		memcpy(cv->buffer + (size_t)(dy + r) * cv->canvasWidth + dx, (void*)(px + (size_t)(y + r) * pitch + x),
			   (size_t)w * 4);
	ChWindowUpdate(in->win, dx, dy, w, h, false, true);
}

static const MaibraXeServices g_xe = {sizeof(MaibraXeServices), xs_malloc, xs_free, xs_memcpy,
									  xs_memset, xs_strlen, xs_time};
static const MaibraChServices g_ch = {sizeof(MaibraChServices), cs_fill_rect, cs_draw_text, cs_text_width};
/* in an app: a window, not the desktop; walking is the element's own business */
static int hs_on_desktop(MaibraInst* in) { (void)in; return 0; }
static int hs_walk(MaibraInst* in, int dx) { (void)in; (void)dx; return 0; }

static const MaibraHost g_host = {MAIBRA_ABI_VERSION, sizeof(MaibraHost), &g_xe, &g_ch, hs_repaint, hs_set_user,
								  hs_get_user, hs_get_size, hs_get_text, hs_set_text, hs_host_line,
								  hs_host_insert, hs_log, hs_present, hs_on_desktop, hs_walk};

/* ===================================================================== */
/* element block loader                                                   */
/* ===================================================================== */



/* load a block image from memory: checks, map, copy, relocate, protect,
 * call MaibraCodePointer. NULL on any failure (logged). */
static ChmBlock* block_load(const uint8_t* img, uint32_t len) {
	/* every placed widget gets its own copy: its own .data/.bss, so a block
	 * whose state lives in globals (one scene, one counter) works per widget */
	int slot = -1;
	for (int i = 0; i < CHM_MAX_BLOCKS; i++)
		if (!g_blk[i].used) {
			slot = i;
			break;
		}
	if (slot < 0) {
		LOG("block refused: no slot\r\n");
		return NULL;
	}
	MbrBlock mb;
	if (MbrBlockLoad(img, len, &g_host, &mb) != MBR_OK)
		return NULL;
	ChmBlock* b = &g_blk[slot];
	memset(b, 0, sizeof(*b));
	b->used = true;
	b->crc = MbrCrc32(0, img, len);
	b->image = mb.image;
	b->size = mb.size;
	b->el = mb.el;
	b->flags = mb.flags;
	b->refs = 1;
	LOG("element block '%s' v%d loaded at %x (%d bytes)\r\n", mb.el->name ? mb.el->name : "?", mb.el->version,
		mb.image, (int)mb.size);
	return b;
}

/* ===================================================================== */
/* WIDGET property list                                                   */
/* ===================================================================== */

static uint32_t tlv_put(uint8_t* p, uint32_t at, uint16_t tag, const void* v, uint16_t len) {
	WTlv t;
	t.tag = tag;
	t.len = len;
	memcpy(p + at, &t, sizeof(t));
	memcpy(p + at + sizeof(t), (void*)v, len);
	return at + sizeof(t) + ((len + 3u) & ~3u);
}

typedef struct {
	uint32_t kind;
	int32_t rect[4];
	char text[64];
	uint16_t style;
} WidgetProps;

static int tlv_parse(const uint8_t* p, uint32_t len, WidgetProps* wp) {
	memset(wp, 0, sizeof(*wp));
	uint32_t at = 0;
	while (at + sizeof(WTlv) <= len) {
		WTlv t;
		memcpy(&t, (void*)(p + at), sizeof(t));
		const uint8_t* v = p + at + sizeof(t);
		if (at + sizeof(t) + t.len > len)
			return -1;
		if (t.tag == WT_TYPE && t.len >= 4)
			memcpy(&wp->kind, (void*)v, 4);
		else if (t.tag == WT_RECT && t.len >= 16)
			memcpy(wp->rect, (void*)v, 16);
		else if (t.tag == WT_TEXT) {
			uint16_t n = t.len < sizeof(wp->text) - 1 ? t.len : sizeof(wp->text) - 1;
			memcpy(wp->text, (void*)v, n);
		} else if (t.tag == WT_STYLE && t.len >= 2)
			memcpy(&wp->style, (void*)v, 2);
		at += sizeof(t) + ((t.len + 3u) & ~3u);           /* unknown tags are skipped */
	}
	return wp->kind ? 0 : -1;
}

/* ===================================================================== */
/* source side                                                            */
/* ===================================================================== */

static ChmSource* source_of(ChWidget* w) {
	for (int i = 0; i < CHM_MAX_SOURCES; i++)
		if (g_src[i].w == w)
			return &g_src[i];
	return NULL;
}

static uint8_t* read_file(const char* path, uint32_t* out_len) {
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return NULL;
	XEFileStatus st;
	memset(&st, 0, sizeof(st));
	_KeFileStat(fd, &st);
	if (!st.size || st.size > CHM_MAX_BLOCK) {
		_KeCloseFile(fd);
		return NULL;
	}
	uint8_t* buf = (uint8_t*)malloc(st.size);
	size_t got = 0;
	while (buf && got < st.size) {
		size_t n = _KeReadFile(fd, buf + got, st.size - got);
		if (n == 0 || n == (size_t)-1)
			break;
		got += n;
	}
	_KeCloseFile(fd);
	if (!buf || got != st.size) {
		free(buf);
		return NULL;
	}
	*out_len = (uint32_t)st.size;
	return buf;
}

static void start_drag(ChWindow* win, ChWidget* w) {
	ChmSource* s = source_of(w);
	if (!s)
		return;
	uint32_t blen = 0;
	uint8_t* block = read_file(s->path, &blen);
	if (!block) {
		LOG("cannot read element block %s\r\n", s->path);
		return;
	}
	uint8_t props[160];
	memset(props, 0, sizeof(props));
	uint32_t kind = s->kind;
	uint32_t at = 0;
	const char* title;
	/* the ghost: the part of the window the compositor carries */
	int gx = w->x, gy = w->y, gw = w->w, gh = w->h;
	if (kind == WK_SURFACE) {
		/* size it should have in the receiver; x, y < 0: where it is dropped */
		int32_t rect[4] = {-1, -1, s->ew, s->eh};
		at = tlv_put(props, at, WT_TYPE, &kind, 4);
		at = tlv_put(props, at, WT_RECT, rect, 16);
		title = s->path;
		/* a piece of the surface around the press, not all of it */
		gw = w->w < CHM_GHOST_W ? w->w : CHM_GHOST_W;
		gh = w->h < CHM_GHOST_H ? w->h : CHM_GHOST_H;
		gx = (g_press_x - win->info->x) - gw / 2;
		gy = (g_press_y - win->info->y) - gh / 2;
		if (gx < w->x) gx = w->x;
		if (gy < w->y) gy = w->y;
		if (gx + gw > w->x + w->w) gx = w->x + w->w - gw;
		if (gy + gh > w->y + w->h) gy = w->y + w->h - gh;
	} else {
		int32_t rect[4] = {w->x, w->y, w->w, w->h};
		ChButton* b = (ChButton*)w;
		title = b->title ? b->title : "";
		uint16_t tlen = (uint16_t)strlen(title);
		if (tlen > 60)
			tlen = 60;
		at = tlv_put(props, at, WT_TYPE, &kind, 4);
		at = tlv_put(props, at, WT_RECT, rect, 16);
		at = tlv_put(props, at, WT_TEXT, title, tlen);
		at = tlv_put(props, at, WT_STYLE, &b->styleFlags, 2);
	}
	/* what the element was doing: its block picks it up in MaibraAttach */
	uint8_t state[CHM_MAX_STATE];
	uint32_t slen = s->state ? s->state(w, state, sizeof(state)) : 0;
	if (slen > sizeof(state))
		slen = 0;

	MbrManifest mf;
	memset(&mf, 0, sizeof(mf));
	strncpy(mf.origin_app, win->title ? win->title : "app", sizeof(mf.origin_app) - 1);
	strncpy(mf.element, s->path, sizeof(mf.element) - 1);
	mf.element_version = 1;
	mf.origin_arch = MBR_ARCH_ARM64;
	mf.created_ms = _KeGetCurrentMS();

	MbrParcelBuilder pb;
	MbrParcelInit(&pb, 0);
	MbrParcelAdd(&pb, MBR_SEC_MANIFEST, 0, &mf, sizeof(mf));
	MbrParcelAdd(&pb, MBR_SEC_WIDGET, 0, props, at);
	MbrParcelAdd(&pb, MBR_SEC_BLOCK, MBR_ARCH_ARM64, block, blen);
	if (slen)
		MbrParcelAdd(&pb, MBR_SEC_STATE, 0, state, slen);
	void* parcel = NULL;
	uint32_t plen = 0;
	int rc = MbrParcelFinish(&pb, &parcel, &plen);
	free(block);
	if (rc != MBR_OK) {
		LOG("parcel build failed: %s\r\n", MaibraStrError(rc));
		return;
	}
	int32_t x = -1;
	rc = MaibraSend(parcel, plen, MBR_MODE_COPY, win->handle, gx, gy, gw, gh, &x);
	free(parcel);
	if (rc != MBR_OK) {
		LOG("send failed: %s\r\n", MaibraStrError(rc));
		return;
	}
	g_dragging = true;
	LOG("'%s' from '%s' is being dragged (xfer %x, %d bytes)\r\n", title, win->title, x, plen);
	if (kind != WK_BUTTON)
		return;
	/* the compositor has the pointer now: put the button back to normal */
	w->clicked = false;
	w->hover = false;
	w->hoverPainted = false;
	if (w->ChPaintHandler) {
		w->ChPaintHandler(w, win);
		ChWindowUpdate(win, w->x, w->y, w->w, w->h, false, true);
	}
}

/* ===================================================================== */
/* receiver side                                                          */
/* ===================================================================== */

static MaibraInst* inst_of(ChWidget* w) {
	for (int i = 0; i < CHM_MAX_FOREIGN; i++)
		if (g_inst[i].used && g_inst[i].w == w)
			return &g_inst[i];
	return NULL;
}

static void foreign_action(ChWidget* w, ChWindow* win) {
	(void)win;
	MaibraInst* in = inst_of(w);
	if (in && in->blk->el->MaibraActionHandle)
		in->blk->el->MaibraActionHandle(in);
}

static void foreign_paint(ChWidget* w, ChWindow* win) {
	MaibraInst* in = inst_of(w);
	if (!in || !in->blk->el->MaibraPaint) {
		if (in && in->kind == WK_SURFACE)
			ChDrawRect(win->canv, w->x, w->y, w->w, w->h, 0xFF808080);
		else
			ChButtonDefaultPainter(w, win);
		return;
	}
	MaibraCanvas cv;
	cv.win = win;
	cv.ox = w->x;
	cv.oy = w->y;
	cv.w = w->w;
	cv.h = w->h;
	in->blk->el->MaibraPaint(in, &cv);
}

/* pointer on a surface element: element-local events, a press is an action */
static void surface_mouse(ChWidget* w, ChWindow* win, int x, int y, int button) {
	MaibraInst* in = inst_of(w);
	if (!in)
		return;
	if (in->blk->el->MaibraMouseEvent)
		in->blk->el->MaibraMouseEvent(in, x - win->info->x - w->x, y - win->info->y - w->y, button);
	/* the action on release: a press that turns into a drag is no click */
	if ((button & 1) && !w->clicked && w->hover) {
		w->clicked = true;
	} else if (!(button & 1)) {
		if (w->clicked && w->hover && in->blk->el->MaibraActionHandle)
			in->blk->el->MaibraActionHandle(in);
		w->clicked = false;
	}
}

/* frame clock: wake the app's own event loop every CHM_TICK_MS while an
 * element wants frames; at most one tick waits in the postbox */
static void tick_thread() {
	for (;;) {
		_KeProcessSleep(CHM_TICK_MS);
		if (g_tick_pending)
			continue;
		g_tick_pending = 1;
		PostEvent e;
		memset(&e, 0, sizeof(e));
		e.type = CH_MAIBRA_TICK_EVENT;
		e.to_id = g_main_tid;
		e.from_id = g_main_tid;
		_KeFileIoControl(g_postbox_fd, POSTBOX_PUT_EVENT, &e);
	}
}

static void tick_start() {
	if (g_tick_running || g_postbox_fd < 0)
		return;
	g_tick_running = true;
	_KeCreateThread(tick_thread, (char*)"maibra-tick");
	LOG("frame clock started (%d ms)\r\n", CHM_TICK_MS);
}

static void block_free(ChmBlock* b) {
	if (!b || !b->used)
		return;
	if (b->image)
		_KeMemUnmap(b->image, b->size);
	free(b->raw);
	memset(b, 0, sizeof(*b));
}

/* a received widget leaves this app: detached, off the window, its block
 * unmapped */
static void inst_remove(MaibraInst* in) {
	ChWindow* win = in->win;
	ChWidget* w = in->w;
	const char* name = in->blk->el->name ? in->blk->el->name : "?";
	LOG("'%s' has left '%s'\r\n", name, win->title);
	if (in->blk->el->MaibraDetach)
		in->blk->el->MaibraDetach(in);
	if (win->focusedWidget == w)
		win->focusedWidget = NULL;
	for (unsigned int i = 0; win->widgets && i < win->widgets->pointer; i++) {
		if (list_get_at(win->widgets, i) == w) {
			list_remove(win->widgets, i);
			break;
		}
	}
	if (in->kind == WK_BUTTON) {
		ChButton* b = (ChButton*)w;
		if (b->title)
			free(b->title);
	}
	free(w);
	block_free(in->blk);
	memset(in, 0, sizeof(*in));
	if (g_fpress == in)
		g_fpress = NULL;
	/* what was under it */
	ChWindowPaint(win);
	ChMaibraPaintWidgets(win);
	ChWindowUpdate(win, 0, 0, win->info->width, win->info->height, true, true);
}

/* drag a received widget on: same block, its state now, as a move */
static void start_foreign_drag(MaibraInst* in) {
	ChWindow* win = in->win;
	ChWidget* w = in->w;
	ChmBlock* blk = in->blk;
	if (!blk->raw) {
		LOG("element has no block to send on\r\n");
		return;
	}
	uint8_t props[160];
	uint32_t at = 0;
	uint32_t kind = in->kind;
	at = tlv_put(props, at, WT_TYPE, &kind, 4);
	if (kind == WK_SURFACE) {
		int32_t rect[4] = {-1, -1, w->w, w->h};
		at = tlv_put(props, at, WT_RECT, rect, 16);
	} else {
		int32_t rect[4] = {w->x, w->y, w->w, w->h};
		ChButton* b = (ChButton*)w;
		const char* t = b->title ? b->title : in->text;
		uint16_t tlen = (uint16_t)strlen(t);
		if (tlen > 60)
			tlen = 60;
		at = tlv_put(props, at, WT_RECT, rect, 16);
		at = tlv_put(props, at, WT_TEXT, t, tlen);
		at = tlv_put(props, at, WT_STYLE, &in->style, 2);
	}
	uint8_t state[CHM_MAX_STATE];
	uint32_t slen = blk->el->MaibraSave ? blk->el->MaibraSave(in, state, sizeof(state)) : 0;
	if (slen > sizeof(state))
		slen = 0;
	MbrManifest mf;
	memset(&mf, 0, sizeof(mf));
	if (in->has_mf)
		memcpy(&mf, &in->mf, sizeof(mf));
	else
		strncpy(mf.element, blk->el->name ? blk->el->name : "element", sizeof(mf.element) - 1);
	memset(mf.origin_app, 0, sizeof(mf.origin_app));
	strncpy(mf.origin_app, win->title ? win->title : "app", sizeof(mf.origin_app) - 1);
	mf.created_ms = _KeGetCurrentMS();

	MbrParcelBuilder pb;
	MbrParcelInit(&pb, MBR_PF_MOVE);
	MbrParcelAdd(&pb, MBR_SEC_MANIFEST, 0, &mf, sizeof(mf));
	MbrParcelAdd(&pb, MBR_SEC_WIDGET, 0, props, at);
	MbrParcelAdd(&pb, MBR_SEC_BLOCK, MBR_ARCH_ARM64, blk->raw, blk->raw_len);
	if (slen)
		MbrParcelAdd(&pb, MBR_SEC_STATE, 0, state, slen);
	void* parcel = NULL;
	uint32_t plen = 0;
	int rc = MbrParcelFinish(&pb, &parcel, &plen);
	if (rc != MBR_OK) {
		LOG("parcel build failed: %s\r\n", MaibraStrError(rc));
		return;
	}
	int gw = w->w < CHM_GHOST_W ? w->w : CHM_GHOST_W;
	int gh = w->h < CHM_GHOST_H ? w->h : CHM_GHOST_H;
	int gx = (g_fpress_x - win->info->x) - gw / 2, gy = (g_fpress_y - win->info->y) - gh / 2;
	if (gx < w->x) gx = w->x;
	if (gy < w->y) gy = w->y;
	if (gx + gw > w->x + w->w) gx = w->x + w->w - gw;
	if (gy + gh > w->y + w->h) gy = w->y + w->h - gh;
	int32_t x = -1;
	uint32_t mode = MBR_MODE_MOVE | ((blk->flags & MAIBRA_EL_DESKTOP) ? MBR_MODE_F_DESKTOP : 0);
	rc = MaibraSend(parcel, plen, mode, win->handle, gx, gy, gw, gh, &x);
	free(parcel);
	if (rc != MBR_OK) {
		LOG("send failed: %s\r\n", MaibraStrError(rc));
		return;
	}
	g_dragging = true;
	g_moving = in;
	g_moving_xfer = x;
	w->clicked = false;
	w->hover = false;
	in->hover = false;
	LOG("'%s' is being moved on from '%s' (xfer %x, %d bytes)\r\n", blk->el->name ? blk->el->name : "?",
		win->title, x, plen);
}

static int32_t receive(const MbrEvent* ev) {
	ChWindow* win = g_accept_win;
	void* data = NULL;
	uint32_t len = 0;
	MbrAccept info;
	int rc = MaibraReceive(ev->xfer, &data, &len, &info);
	if (rc != MBR_OK)
		return rc;
	int32_t result = MBR_E_INVAL;
	MbrParcelView v;
	const void* wsec;
	const void* bsec;
	uint32_t wlen, blen;
	WidgetProps wp;
	if (MbrParcelOpen(&v, data, len) != MBR_OK || MbrParcelFind(&v, MBR_SEC_WIDGET, 0, &wsec, &wlen) != MBR_OK ||
		MbrParcelFind(&v, MBR_SEC_BLOCK, MBR_ARCH_ARM64, &bsec, &blen) != MBR_OK ||
		tlv_parse((const uint8_t*)wsec, wlen, &wp) != 0 || (wp.kind != WK_BUTTON && wp.kind != WK_SURFACE)) {
		LOG("offer %x is not a parcel I can use\r\n", ev->xfer);
		free(data);
		return MBR_E_INVAL;
	}
	int slot = -1;
	for (int i = 0; i < CHM_MAX_FOREIGN; i++)
		if (!g_inst[i].used) {
			slot = i;
			break;
		}
	ChmBlock* blk = slot < 0 ? NULL : block_load((const uint8_t*)bsec, blen);
	if (!blk) {
		free(data);
		return MBR_E_INVAL;
	}
	/* same window-relative x, y if it fits; else where it was dropped */
	int x = wp.rect[0], y = wp.rect[1], w = wp.rect[2], h = wp.rect[3];
	if (g_home_win == win && blk->el->name && !strcmp(blk->el->name, g_home_name)) {
		x = g_home_x;
		y = g_home_y;
		w = g_home_w;
		h = g_home_h;
	}
	if (w <= 0 || h <= 0 || w > win->info->width || h > win->info->height - 26) {
		w = 80;
		h = 35;
	}
	if (x < 0 || y < 26 || x + w > win->info->width || y + h > win->info->height) {
		x = ev->x - w / 2;
		y = ev->y - h / 2;
		if (x < 0) x = 0;
		if (y < 26) y = 26;
		if (x + w > win->info->width) x = win->info->width - w;
		if (y + h > win->info->height) y = win->info->height - h;
	}
	blk->raw = (uint8_t*)malloc(blen);
	if (blk->raw) {
		memcpy(blk->raw, (void*)bsec, blen);
		blk->raw_len = blen;
	}
	ChWidget* wd;
	if (wp.kind == WK_SURFACE) {
		wd = (ChWidget*)malloc(sizeof(ChWidget));
		memset(wd, 0, sizeof(ChWidget));
		wd->w = w;
		wd->h = h;
		wd->ChMouseEvent = surface_mouse;
		if (!wp.text[0])
			strcpy(wp.text, blk->el->name ? blk->el->name : "element");
	} else {
		ChButton* b = ChCreateButton(0, 0, w, h, wp.text);
		if (wp.style)
			ChButtonSetStyle(b, wp.style);
		b->base.ChActionHandler = foreign_action;
		wd = (ChWidget*)b;
	}
	wd->x = x;
	wd->y = y;
	wd->ChPaintHandler = foreign_paint;
	MaibraInst* in = &g_inst[slot];
	memset(in, 0, sizeof(*in));
	in->used = true;
	in->kind = wp.kind;
	in->w = wd;
	in->win = win;
	in->blk = blk;
	strncpy(in->text, wp.text, sizeof(in->text) - 1);
	in->style = wp.style;
	{
		const void* mp0;
		uint32_t ml0;
		if (MbrParcelFind(&v, MBR_SEC_MANIFEST, 0, &mp0, &ml0) == MBR_OK && ml0 == sizeof(MbrManifest)) {
			memcpy(&in->mf, (void*)mp0, sizeof(MbrManifest));
			in->has_mf = true;
		}
	}
	const void* st = NULL;
	uint32_t stlen = 0;
	if (MbrParcelFind(&v, MBR_SEC_STATE, 0, &st, &stlen) != MBR_OK) {
		st = NULL;
		stlen = 0;
	}
	if (blk->el->MaibraAttach && blk->el->MaibraAttach(in, st, stlen) != 0) {
		LOG("element '%s' refused to attach\r\n", blk->el->name ? blk->el->name : "?");
		in->used = false;
		block_free(blk);
		free(data);
		return MBR_E_INVAL;
	}
	ChWindowAddWidget(win, wd);
	hs_repaint(in);
	if (blk->el->MaibraFrame) {
		in->last_ms = _KeGetCurrentMS();
		tick_start();
	}
	result = MBR_OK;
	MbrManifest* mf = NULL;
	const void* mp;
	uint32_t mlen;
	if (MbrParcelFind(&v, MBR_SEC_MANIFEST, 0, &mp, &mlen) == MBR_OK && mlen == sizeof(MbrManifest))
		mf = (MbrManifest*)mp;
	/* user-mode _KePrint carries five arguments at most */
	LOG("'%s' from '%s' now lives in '%s'\r\n", wp.text, mf ? mf->origin_app : "?", win->title);
	LOG("  at (%d,%d) %dx%d\r\n", x, y, w, h);
	free(data);
	return result;
}

/* ===================================================================== */
/* public                                                                 */
/* ===================================================================== */

XE_EXTERN XE_EXPORT void ChMaibraStart(ChitralekhaApp* app) {
	g_postbox_fd = app->postboxfd;
	g_main_tid = app->currentID;
	int rc = MaibraOpen(MBR_REG_POSTBOX, "app");
	if (rc != MBR_OK)
		LOG("no /dev/maibra (%s): transfers off\r\n", MaibraStrError(rc));
}

XE_EXTERN XE_EXPORT void ChMaibraAcceptDrops(ChWindow* win) {
	g_accept_win = win;
	char name[MBR_NAME_MAX];
	memset(name, 0, sizeof(name));
	strncpy(name, win && win->title ? win->title : "app", MBR_NAME_MAX - 1);
	int rc = MaibraOpen(MBR_REG_POSTBOX | MBR_REG_ACCEPT, name);
	if (rc != MBR_OK)
		LOG("cannot accept drops: %s\r\n", MaibraStrError(rc));
}

XE_EXTERN XE_EXPORT int ChMaibraMakeTransferable(ChWidget* widget, const char* block_path) {
	for (int i = 0; i < CHM_MAX_SOURCES; i++) {
		if (!g_src[i].w) {
			g_src[i].w = widget;
			strncpy(g_src[i].path, block_path, sizeof(g_src[i].path) - 1);
			g_src[i].kind = WK_BUTTON;
			return MBR_OK;
		}
	}
	return MBR_E_BUSY;
}

XE_EXTERN XE_EXPORT int ChMaibraMakeSurfaceTransferable(ChWidget* widget, const char* block_path, int elem_w,
														int elem_h, ChMaibraStateFn state) {
	for (int i = 0; i < CHM_MAX_SOURCES; i++) {
		if (!g_src[i].w) {
			g_src[i].w = widget;
			strncpy(g_src[i].path, block_path, sizeof(g_src[i].path) - 1);
			g_src[i].kind = WK_SURFACE;
			g_src[i].ew = elem_w;
			g_src[i].eh = elem_h;
			g_src[i].state = state;
			return MBR_OK;
		}
	}
	return MBR_E_BUSY;
}

XE_EXTERN XE_EXPORT void ChMaibraSetHome(ChWindow* win, const char* el_name, int x, int y, int w, int h) {
	g_home_win = win;
	memset(g_home_name, 0, sizeof(g_home_name));
	strncpy(g_home_name, el_name, sizeof(g_home_name) - 1);
	g_home_x = x;
	g_home_y = y;
	g_home_w = w;
	g_home_h = h;
}

XE_EXTERN XE_EXPORT int ChMaibraHasElement(ChWindow* win, const char* el_name) {
	int n = 0;
	for (int i = 0; i < CHM_MAX_FOREIGN; i++)
		if (g_inst[i].used && g_inst[i].win == win && g_inst[i].blk->el->name &&
			!strcmp(g_inst[i].blk->el->name, el_name))
			n++;
	return n;
}

XE_EXTERN XE_EXPORT int ChMaibraPlaceElement(ChWindow* win, const char* block_path, int x, int y, int w, int h) {
	int slot = -1;
	for (int i = 0; i < CHM_MAX_FOREIGN; i++)
		if (!g_inst[i].used) {
			slot = i;
			break;
		}
	uint32_t blen = 0;
	uint8_t* raw = slot < 0 ? NULL : read_file(block_path, &blen);
	if (!raw) {
		LOG("cannot place %s\r\n", block_path);
		return MBR_E_INVAL;
	}
	ChmBlock* blk = block_load(raw, blen);
	if (!blk) {
		free(raw);
		return MBR_E_INVAL;
	}
	blk->raw = raw;
	blk->raw_len = blen;
	ChWidget* wd = (ChWidget*)malloc(sizeof(ChWidget));
	memset(wd, 0, sizeof(ChWidget));
	wd->x = x;
	wd->y = y;
	wd->w = w;
	wd->h = h;
	wd->ChMouseEvent = surface_mouse;
	wd->ChPaintHandler = foreign_paint;
	MaibraInst* in = &g_inst[slot];
	memset(in, 0, sizeof(*in));
	in->used = true;
	in->kind = WK_SURFACE;
	in->w = wd;
	in->win = win;
	in->blk = blk;
	strncpy(in->text, blk->el->name ? blk->el->name : "element", sizeof(in->text) - 1);
	strncpy(in->mf.origin_app, win->title ? win->title : "app", sizeof(in->mf.origin_app) - 1);
	strncpy(in->mf.element, block_path, sizeof(in->mf.element) - 1);
	in->mf.element_version = blk->el->version;
	in->mf.origin_arch = MBR_ARCH_ARM64;
	in->has_mf = true;
	if (blk->el->MaibraAttach && blk->el->MaibraAttach(in, NULL, 0) != 0) {
		LOG("element '%s' refused to attach\r\n", in->text);
		in->used = false;
		block_free(blk);
		free(wd);
		return MBR_E_INVAL;
	}
	ChWindowAddWidget(win, wd);
	hs_repaint(in);
	if (blk->el->MaibraFrame) {
		in->last_ms = _KeGetCurrentMS();
		tick_start();
	}
	LOG("'%s' placed in '%s' at (%d,%d)\r\n", in->text, win->title, x, y);
	return MBR_OK;
}

XE_EXTERN XE_EXPORT void ChMaibraSetTextHost(ChMaibraLineFn line, ChMaibraInsertFn insert) {
	g_line_fn = line;
	g_insert_fn = insert;
}

XE_EXTERN XE_EXPORT void ChMaibraPaintWidgets(ChWindow* win) {
	for (int i = 0; i < CHM_MAX_FOREIGN; i++)
		if (g_inst[i].used && g_inst[i].win == win)
			hs_repaint(&g_inst[i]);
}

XE_EXTERN XE_EXPORT bool ChMaibraHandleEvent(ChWindow* win, PostEvent* e) {
	(void)win;
	if (!e)
		return false;
	if (e->type == CH_MAIBRA_TICK_EVENT) {
		/* frame clock: every element that animates gets its frame */
		g_tick_pending = 0;
		uint64_t now = _KeGetCurrentMS();
		for (int i = 0; i < CHM_MAX_FOREIGN; i++) {
			MaibraInst* in = &g_inst[i];
			if (!in->used || !in->blk->el->MaibraFrame)
				continue;
			uint32_t dt = (uint32_t)(now - in->last_ms);
			in->last_ms = now;
			in->blk->el->MaibraFrame(in, dt);
		}
		return true;
	}
	if (e->type != MBR_POSTBOX_EVENT)
		return false;
	MbrEvent ev;
	while (MaibraNextEvent(&ev, 0) == MBR_OK) {
		switch (ev.type) {
		case MBR_EVT_OFFER: {
			if (!g_accept_win) {
				MaibraReject(ev.xfer);
				break;
			}
			int32_t r = receive(&ev);
			if (r == MBR_OK)
				MaibraDone(ev.xfer, MBR_OK);
			else if (r == MBR_E_INVAL)
				MaibraDone(ev.xfer, r);
			break;
		}
		case MBR_EVT_COMPLETE:
			g_dragging = false;
			LOG("transfer %x finished: %s\r\n", ev.xfer, MaibraStrError(ev.status));
			if (ev.xfer == g_moving_xfer) {
				/* moved: it lives somewhere else now; anything else: it stays */
				if (ev.status == MBR_OK && g_moving && g_moving->used)
					inst_remove(g_moving);
				g_moving = NULL;
				g_moving_xfer = -1;
			}
			break;
		default:
			break;
		}
	}
	return true;
}

static bool inside(ChWindow* win, ChWidget* w, int x, int y) {
	return x >= win->info->x + w->x && x < win->info->x + w->x + w->w && y >= win->info->y + w->y &&
		   y < win->info->y + w->y + w->h;
}

XE_EXTERN XE_EXPORT bool ChMaibraMouse(ChWindow* win, int x, int y, int button) {
	if (!win)
		return false;
	/* received widgets lie on top of the app's own: they get the pointer first */
	if (!g_dragging) {
		for (int i = 0; i < CHM_MAX_FOREIGN; i++) {
			MaibraInst* in = &g_inst[i];
			if (!in->used || in->win != win)
				continue;
			ChWidget* w = in->w;
			if (inside(win, w, x, y)) {
				/* pressed and pulled: it goes on to another app or device */
				if (button & 1) {
					if (!g_fpress) {
						g_fpress = in;
						g_fpress_x = x;
						g_fpress_y = y;
						g_fpress_ms = _KeGetCurrentMS();
					} else if (g_fpress == in) {
						int dx = x - g_fpress_x, dy = y - g_fpress_y;
						if (dx * dx + dy * dy >= CHM_DRAG_PX * CHM_DRAG_PX &&
							_KeGetCurrentMS() - g_fpress_ms >= CHM_DRAG_MS) {
							g_fpress = NULL;
							start_foreign_drag(in);
							if (g_dragging)
								return true;
						}
					}
				}
				w->hover = true;
				w->KillFocus = false;
				in->hover = true;
				if (in->kind == WK_BUTTON) {
					/* a received button acts on release: the press may still
					 * become a drag (ChButton itself acts on the press) */
					if (button & 1)
						return true;
					bool click = g_fpress == in;
					g_fpress = NULL;
					w->clicked = false;
					if (w->ChMouseEvent)
						w->ChMouseEvent(w, win, x, y, 0);
					if (click)
						foreign_action(w, win);
					return true;
				}
				if (!(button & 1))
					g_fpress = NULL;
				if (w->ChMouseEvent)
					w->ChMouseEvent(w, win, x, y, button);
				return true;
			}
			if (in->hover) {
				in->hover = false;
				w->hover = false;
				w->KillFocus = true;
				if (w->ChMouseEvent)
					w->ChMouseEvent(w, win, x, y, button);
			}
		}
	}
	/* drag out of a transferable widget */
	if (button & 1) {
		if (g_dragging)
			return true;
		if (!g_press_w) {
			for (int i = 0; i < CHM_MAX_SOURCES; i++) {
				ChWidget* w = g_src[i].w;
				if (w && inside(win, w, x, y)) {
					g_press_w = w;
					g_press_win = win;
					g_press_x = x;
					g_press_y = y;
					g_press_ms = _KeGetCurrentMS();
					LOG("press on a transferable widget at %d,%d\r\n", x, y);
					break;
				}
			}
		} else if (g_press_win == win) {
			int dx = x - g_press_x, dy = y - g_press_y;
			if (dx * dx + dy * dy >= CHM_DRAG_PX * CHM_DRAG_PX &&
				_KeGetCurrentMS() - g_press_ms >= CHM_DRAG_MS) {
				start_drag(win, g_press_w);
				g_press_w = NULL;
				return g_dragging;
			}
		}
	} else {
		g_press_w = NULL;
		g_fpress = NULL;
		g_dragging = false;
	}
	return false;
}
