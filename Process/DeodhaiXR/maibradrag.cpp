/*
 * maibradrag.cpp -- DeodhaiXR as the Maibra compositor
 * (Docs/Development/Maibra.md §9, §11).
 *
 * Local drag: an app starts a Maibra drag, the kernel tells us
 * (MBR_EVT_DRAG_BEGIN with the source window and the widget's rectangle in
 * it). Until the button comes up the pointer belongs to the drag: the
 * widget's pixels, copied out of the source window's back buffer, follow
 * the cursor, and on release the transfer is dropped on the window under
 * the pointer -- or, when the release is over a device portal, sent to that
 * device. Over the desktop or the source window it is cancelled.
 *
 * Device portals: while anything is carried, every peer maibrad knows
 * (discovered on the network, MBR_EVT_PEERS) is shown as a portal on the
 * right edge of the screen.
 *
 * Remote arrival: a transfer that came from another device begins with no
 * window and with its origin peer set. Nobody holds a button on this
 * screen, so it follows the pointer; a left click places it on the window
 * under the pointer (or sends it on, or back, through a portal), a right
 * click turns it away.
 *
 * Everything drawn here is an overlay, saved and restored around each
 * frame like the cursor, so the windows below compose as usual.
 */
#include "maibradrag.h"
#include "window.h"
#include "cursor.h"
#include "dirty.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <_xeneva.h>
#include <font.h>
#include <sys/_ketime.h>
#include "../../Libs/Maibra/maibra.h"
#include "../../Libs/Maibra/mbrparcel.h"
#include "../../Libs/Maibra/mbrblock.h"
#include <sys/_keproc.h>

extern Window* _get_root_window();
extern Window* _get_always_on_top();
extern Window* _get_focused_window();
extern bool DeodhaiCheckWindowPointOcclusion(Window* win, int x, int y);
extern Window* Deodhai3DWindowAt(int x, int y, int* wx, int* wy);
extern bool Deodhai3DEnabled();
extern void DeodhaiMaibraDragBegan(uint32_t src_handle);
extern bool Deodhai3DWindowSendToBack(Window* win);

#define GHOST_MAX_W 320
#define GHOST_MAX_H 200
#define REMOTE_GHOST_W 200
#define REMOTE_GHOST_H 72

#define MAX_PORTALS 4
#define PORTAL_W 176
#define PORTAL_H 64
#define PORTAL_GAP 12
#define PORTAL_MARGIN 12

#define BTN_LEFT 1
#define BTN_RIGHT 2

#define COL_PANEL 0xFF1E2A3Au
#define COL_TEXT 0xFFEDE3CFu
#define COL_TEXT_SOFT 0xFFB8AE9Cu
#define COL_ACCENT 0xFFC8102Eu
#define COL_REMOTE 0xFF3B6EA5u

/* what maibrad is doing (MBR_EVT_NOTE), at the bottom of the screen: a
 * board without a serial console has nothing else to tell */
#define NOTE_W_MAX 560
#define NOTE_H 34
#define NOTE_MS 5000

/* a rectangle drawn over the composed frame, with what was under it */
typedef struct {
	int x, y, w, h;
	uint32_t* back;
	int cap; /* pixels back can hold */
	bool drawn;
} Overlay;

static bool g_on;
static ChFont* g_font;
static MbrPeerList g_peers;
static Overlay g_portal[MAX_PORTALS];
static int g_hover_portal = -1;
static int g_screen_w, g_screen_h;
static bool g_swallow_release; /* the release of the click that placed a remote arrival */
static Overlay g_note_ov;
static char g_note[96];
static uint64_t g_note_until;

static struct {
	bool active;
	bool remote;
	int32_t xfer;
	uint32_t src_handle;
	char origin_name[MBR_NAME_MAX];
	int w, h;
	int offx, offy; /* cursor minus ghost top-left */
	uint32_t* ghost;
	bool logged;
	Overlay ov;
	uint32_t mode;     /* MBR_MODE_* | MBR_MODE_F_DESKTOP */
	int desk;          /* the desktop element being carried, -1 if none */
	bool alpha_ghost;  /* ghost pixels carry alpha (a desktop element) */
} g = {false, false, 0, 0, {0}, 0, 0, 0, 0, NULL, false, {0, 0, 0, 0, NULL, 0, false}, 0, -1, false};

/* ------------------------------------------------------------------ */
/* overlays                                                           */
/* ------------------------------------------------------------------ */

static void ov_alloc(Overlay* o, int maxpix) {
	o->back = (uint32_t*)malloc((size_t)maxpix * 4);
	o->cap = o->back ? maxpix : 0;
	o->drawn = false;
}

static void ov_copy(ChCanvas* canv, Overlay* o, bool save) {
	for (int r = 0; r < o->h; r++) {
		int cy = o->y + r;
		if (cy < 0 || cy >= (int)canv->canvasHeight)
			continue;
		for (int c = 0; c < o->w; c++) {
			int cx = o->x + c;
			if (cx < 0 || cx >= (int)canv->canvasWidth)
				continue;
			uint32_t* px = (uint32_t*)canv->buffer + cy * canv->canvasWidth + cx;
			if (save)
				o->back[r * o->w + c] = *px;
			else
				*px = o->back[r * o->w + c];
		}
	}
}

/* take an overlay away: what was under it comes back */
static void ov_restore(ChCanvas* canv, Overlay* o) {
	if (!o->drawn)
		return;
	ov_copy(canv, o, false);
	AddDirtyClip(o->x, o->y, o->w, o->h);
	o->drawn = false;
}

/* remember what is under the overlay at its new place */
static bool ov_save(ChCanvas* canv, Overlay* o, int x, int y, int w, int h) {
	if (!o->back || w * h > o->cap)
		return false;
	o->x = x;
	o->y = y;
	o->w = w;
	o->h = h;
	ov_copy(canv, o, true);
	o->drawn = true;
	AddDirtyClip(x, y, w, h);
	return true;
}

static inline uint32_t blend(uint32_t s, uint32_t d, uint32_t a /* 0..256 */) {
	uint32_t r = (((s >> 16) & 0xFF) * a + ((d >> 16) & 0xFF) * (256 - a)) >> 8;
	uint32_t gg = (((s >> 8) & 0xFF) * a + ((d >> 8) & 0xFF) * (256 - a)) >> 8;
	uint32_t b = ((s & 0xFF) * a + (d & 0xFF) * (256 - a)) >> 8;
	return 0xFF000000u | (r << 16) | (gg << 8) | b;
}

static void fill_blend(ChCanvas* canv, int x, int y, int w, int h, uint32_t col, uint32_t a) {
	for (int r = 0; r < h; r++) {
		int cy = y + r;
		if (cy < 0 || cy >= (int)canv->canvasHeight)
			continue;
		for (int c = 0; c < w; c++) {
			int cx = x + c;
			if (cx < 0 || cx >= (int)canv->canvasWidth)
				continue;
			uint32_t* px = (uint32_t*)canv->buffer + cy * canv->canvasWidth + cx;
			*px = blend(col, *px, a);
		}
	}
}

static void frame_rect(ChCanvas* canv, int x, int y, int w, int h, int t, uint32_t col) {
	fill_blend(canv, x, y, w, t, col, 256);
	fill_blend(canv, x, y + h - t, w, t, col, 256);
	fill_blend(canv, x, y, t, h, col, 256);
	fill_blend(canv, x + w - t, y, t, h, col, 256);
}

static void text_at(ChCanvas* canv, const char* s, int x, int baseline, int size, uint32_t col) {
	if (!g_font)
		return;
	ChFontSetSize(g_font, size);
	ChFontDrawText(canv, g_font, (char*)s, x, baseline, size, col);
}

static int text_w(const char* s, int size) {
	if (!g_font)
		return 0;
	ChFontSetSize(g_font, size);
	return (int)ChFontGetWidth(g_font, (char*)s);
}

/* ------------------------------------------------------------------ */
/* windows and portals under the pointer                               */
/* ------------------------------------------------------------------ */

static Window* find_handle(uint32_t handle) {
	if (!handle)
		return NULL;
	for (Window* w = _get_root_window(); w; w = w->next)
		if (w->handle == handle)
			return w;
	for (Window* w = _get_always_on_top(); w; w = w->next)
		if (w->handle == handle)
			return w;
	return NULL;
}

static bool contains(Window* w, int x, int y) {
	WinSharedInfo* i = (WinSharedInfo*)w->sharedInfo;
	return !i->hide && x >= i->x && x < i->x + i->width && y >= i->y && y < i->y + i->height;
}

/* the window the user sees under (x, y), same rule as DeodhaiBroadcastMouse */
static Window* window_at_2d(int x, int y) {
	Window* f = _get_focused_window();
	if (f && contains(f, x, y))
		return f;
	for (Window* w = _get_root_window(); w; w = w->next)
		if (contains(w, x, y) && !DeodhaiCheckWindowPointOcclusion(w, x, y) && !(w->flags & WINDOW_FLAG_POPUP))
			return w;
	return NULL;
}

/* the 3D view picks by ray, the flat desktop by rectangle */
static Window* window_at(int x, int y, int* wx, int* wy) {
	if (Deodhai3DEnabled())
		return Deodhai3DWindowAt(x, y, wx, wy);
	Window* t = window_at_2d(x, y);
	if (t) {
		WinSharedInfo* i = (WinSharedInfo*)t->sharedInfo;
		*wx = x - i->x;
		*wy = y - i->y;
	}
	return t;
}

static int portal_count() {
	return g_peers.count < MAX_PORTALS ? (int)g_peers.count : MAX_PORTALS;
}

static void portal_rect(int i, int* x, int* y) {
	int n = portal_count();
	int total = n * PORTAL_H + (n - 1) * PORTAL_GAP;
	*x = g_screen_w - PORTAL_W - PORTAL_MARGIN;
	*y = g_screen_h / 2 - total / 2 + i * (PORTAL_H + PORTAL_GAP);
}

static int portal_at(int px, int py) {
	if (!g_screen_w)
		return -1;
	for (int i = 0; i < portal_count(); i++) {
		int x, y;
		portal_rect(i, &x, &y);
		if (px >= x && px < x + PORTAL_W && py >= y && py < y + PORTAL_H)
			return i;
	}
	return -1;
}

static const char* peer_name(uint32_t id) {
	for (uint32_t i = 0; i < g_peers.count; i++)
		if (g_peers.peers[i].id == id)
			return g_peers.peers[i].name;
	return NULL;
}

/* ------------------------------------------------------------------ */
/* drag life                                                          */
/* ------------------------------------------------------------------ */


/* ------------------------------------------------------------------ */
/* elements on the desktop                                            */
/* ------------------------------------------------------------------ */
/* An element whose block says MAIBRA_EL_DESKTOP can live here, outside
 * any window: dropped on the desktop, or arriving from another device.
 * The compositor loads the same block an app would (Libs/Maibra/mbrblock)
 * and is its host: the block draws into the element's own pixels (alpha
 * shows the screen behind) and walks it along the ground with host->walk.
 * Pressed and dragged, the element leaves as a move with the compositor
 * as the source: it goes when the next host has it, stays otherwise. */

#define MAX_DESK 4
#define DESK_W 80
#define DESK_H 120
#define DESK_GROUND_GAP 70 /* above the taskbar */
#define DESK_FRAME_MS 33
#define DESK_DRAG_PX 8
#define WT_TYPE 1
#define WT_RECT 2
#define WK_SURFACE 2

struct _MaibraInst_ {
	int idx;
	void* user;
};

typedef struct {
	bool used;
	bool carried; /* being dragged away: hidden */
	int32_t xfer; /* the transfer carrying it away, -1 */
	MaibraInst inst;
	MbrBlock blk;
	uint8_t* raw;
	uint32_t raw_len;
	uint8_t props[160];
	uint32_t props_len;
	MbrManifest mf;
	uint32_t* pix;
	int x, y;
	uint64_t last_ms;
	Overlay ov;
} DeskEl;

static DeskEl g_desk[MAX_DESK];
static int g_desk_press = -1;
static int g_desk_px, g_desk_py, g_desk_offx, g_desk_offy;
static int32_t g_desk_xfer = -1; /* a drag this compositor started */
static uint8_t g_desk_state[256];

static DeskEl* desk_of(MaibraInst* in) {
	return (in && in->idx >= 0 && in->idx < MAX_DESK && g_desk[in->idx].used) ? &g_desk[in->idx] : NULL;
}

static int desk_ground() {
	int h = g_screen_h ? g_screen_h : 768;
	return h - DESK_H - DESK_GROUND_GAP;
}

/* ---- host services ---- */
static void* dx_malloc(size_t n) { return malloc(n); }
static void dx_free(void* p) { free(p); }
static void* dx_memcpy(void* d, const void* s, size_t n) { return memcpy(d, (void*)s, n); }
static void* dx_memset(void* d, int c, size_t n) { return memset(d, c, n); }
static size_t dx_strlen(const char* s) { return strlen(s); }
static uint64_t dx_time(void) { return _KeGetCurrentMS(); }
static void dc_fill(MaibraCanvas* cv, int x, int y, int w, int h, uint32_t c) { (void)cv, (void)x, (void)y, (void)w, (void)h, (void)c; }
static void dc_text(MaibraCanvas* cv, int x, int y, const char* s, uint32_t c) { (void)cv, (void)x, (void)y, (void)s, (void)c; }
static int dc_width(MaibraCanvas* cv, const char* s) { (void)cv; return (int)strlen(s) * 7; }
static void dh_repaint(MaibraInst* in) { (void)in; }
static void dh_set_user(MaibraInst* in, void* d) { in->user = d; }
static void* dh_get_user(MaibraInst* in) { return in->user; }
static void dh_get_size(MaibraInst* in, int* w, int* h) { (void)in; *w = DESK_W; *h = DESK_H; }
static int dh_get_text(MaibraInst* in, char* b, uint32_t cap) { (void)in; if (cap) b[0] = 0; return 0; }
static void dh_set_text(MaibraInst* in, const char* s) { (void)in, (void)s; }
static int dh_line(MaibraInst* in, char* b, uint32_t cap) { (void)in, (void)b, (void)cap; return -1; }
static int dh_insert(MaibraInst* in, const char* s) { (void)in, (void)s; return -1; }
static void dh_log(const char* s) { _KePrint("[maibra-block] %s\r\n", s); }
static void dh_present(MaibraInst* in, const uint32_t* px, int pitch, int x, int y, int w, int h) {
	DeskEl* d = desk_of(in);
	if (!d || !d->pix || !px)
		return;
	for (int r = 0; r < h; r++) {
		int yy = y + r;
		if (yy < 0 || yy >= DESK_H)
			continue;
		for (int c = 0; c < w; c++) {
			int xx = x + c;
			if (xx >= 0 && xx < DESK_W)
				d->pix[yy * DESK_W + xx] = px[(y + r) * pitch + x + c];
		}
	}
}
static int dh_on_desktop(MaibraInst* in) { (void)in; return 1; }
static int dh_walk(MaibraInst* in, int dx) {
	DeskEl* d = desk_of(in);
	if (!d || d->carried)
		return 0;
	int maxx = (g_screen_w ? g_screen_w : 1024) - DESK_W;
	int nx = d->x + dx;
	if (nx < 0)
		nx = 0;
	if (nx > maxx)
		nx = maxx;
	int moved = nx - d->x;
	d->x = nx;
	return moved;
}

static const MaibraXeServices g_dxe = {sizeof(MaibraXeServices), dx_malloc, dx_free, dx_memcpy, dx_memset, dx_strlen, dx_time};
static const MaibraChServices g_dch = {sizeof(MaibraChServices), dc_fill, dc_text, dc_width};
static const MaibraHost g_dhost = {MAIBRA_ABI_VERSION, sizeof(MaibraHost), &g_dxe, &g_dch, dh_repaint, dh_set_user,
									dh_get_user, dh_get_size, dh_get_text, dh_set_text, dh_line, dh_insert,
									dh_log, dh_present, dh_on_desktop, dh_walk};

static void desk_free(DeskEl* d) {
	const char* n = d->blk.el && d->blk.el->name ? d->blk.el->name : "?";
	_KePrint("[deodhaiXR]: '%s' left the desktop\r\n", n);
	if (d->blk.el && d->blk.el->MaibraDetach)
		d->blk.el->MaibraDetach(&d->inst);
	MbrBlockUnload(&d->blk);
	free(d->raw);
	free(d->pix);
	free(d->ov.back);
	memset(d, 0, sizeof(*d));
	d->xfer = -1;
}

/* an OFFER to the compositor itself: the element comes to live here.
 * x < 0: it arrived from another device and walks in from the left edge */
static void desk_take(const MbrEvent* ev) {
	void* data = NULL;
	uint32_t len = 0;
	MbrAccept info;
	int rc = MaibraReceive(ev->xfer, &data, &len, &info);
	if (rc != MBR_OK) {
		_KePrint("[deodhaiXR]: cannot take %x onto the desktop: %s\r\n", ev->xfer, MaibraStrError(rc));
		return;
	}
	int slot = -1;
	for (int i = 0; i < MAX_DESK; i++)
		if (!g_desk[i].used) {
			slot = i;
			break;
		}
	MbrParcelView v;
	const void *bsec = NULL, *wsec = NULL, *st = NULL, *mp = NULL;
	uint32_t blen = 0, wlen = 0, stlen = 0, mlen = 0;
	if (slot < 0 || MbrParcelOpen(&v, data, len) != MBR_OK ||
		MbrParcelFind(&v, MBR_SEC_BLOCK, MBR_ARCH_ARM64, &bsec, &blen) != MBR_OK) {
		_KePrint("[deodhaiXR]: %x is not something the desktop can hold\r\n", ev->xfer);
		free(data);
		MaibraDone(ev->xfer, MBR_E_INVAL);
		return;
	}
	if (MbrParcelFind(&v, MBR_SEC_WIDGET, 0, &wsec, &wlen) != MBR_OK)
		wsec = NULL, wlen = 0;
	if (MbrParcelFind(&v, MBR_SEC_STATE, 0, &st, &stlen) != MBR_OK)
		st = NULL, stlen = 0;
	if (MbrParcelFind(&v, MBR_SEC_MANIFEST, 0, &mp, &mlen) != MBR_OK)
		mp = NULL, mlen = 0;
	DeskEl* d = &g_desk[slot];
	memset(d, 0, sizeof(*d));
	d->xfer = -1;
	d->inst.idx = slot;
	d->raw = (uint8_t*)malloc(blen);
	d->pix = (uint32_t*)malloc(DESK_W * DESK_H * 4);
	ov_alloc(&d->ov, DESK_W * DESK_H);
	if (!d->raw || !d->pix || !d->ov.back) {
		free(d->raw), free(d->pix), free(d->ov.back);
		memset(d, 0, sizeof(*d));
		free(data);
		MaibraDone(ev->xfer, MBR_E_NOMEM);
		return;
	}
	memcpy(d->raw, (void*)bsec, blen);
	d->raw_len = blen;
	memset(d->pix, 0, DESK_W * DESK_H * 4);
	if (wsec && wlen <= sizeof(d->props)) {
		memcpy(d->props, (void*)wsec, wlen);
		d->props_len = wlen;
	}
	if (mp && mlen == sizeof(MbrManifest))
		memcpy(&d->mf, (void*)mp, sizeof(MbrManifest));
	d->used = true;
	if (MbrBlockLoad(d->raw, blen, &g_dhost, &d->blk) != MBR_OK || !(d->blk.flags & MAIBRA_EL_DESKTOP)) {
		_KePrint("[deodhaiXR]: %x: its block cannot live on the desktop\r\n", ev->xfer);
		MbrBlockUnload(&d->blk);
		free(d->raw), free(d->pix), free(d->ov.back);
		memset(d, 0, sizeof(*d));
		free(data);
		MaibraDone(ev->xfer, MBR_E_INVAL);
		return;
	}
	int sw = g_screen_w ? g_screen_w : 1024;
	d->x = ev->x < 0 ? 4 : ev->x - DESK_W / 2;
	if (d->x < 0)
		d->x = 0;
	if (d->x > sw - DESK_W)
		d->x = sw - DESK_W;
	d->y = desk_ground();
	d->last_ms = _KeGetCurrentMS();
	if (d->blk.el->MaibraAttach && d->blk.el->MaibraAttach(&d->inst, st, stlen) != 0) {
		_KePrint("[deodhaiXR]: '%s' refused the desktop\r\n", d->blk.el->name ? d->blk.el->name : "?");
		desk_free(d);
		free(data);
		MaibraDone(ev->xfer, MBR_E_INVAL);
		return;
	}
	free(data);
	MaibraDone(ev->xfer, MBR_OK);
	_KePrint("[deodhaiXR]: '%s' now walks on the desktop at x %d (%s)\r\n", d->blk.el->name ? d->blk.el->name : "?",
			 d->x, ev->x < 0 ? "from another device" : "dropped here");
}

/* a desktop element left (or failed to leave) through the drag we started */
static void desk_complete(const MbrEvent* ev) {
	for (int i = 0; i < MAX_DESK; i++) {
		DeskEl* d = &g_desk[i];
		if (!d->used || d->xfer != ev->xfer)
			continue;
		if (ev->status == MBR_OK) {
			desk_free(d);
		} else {
			d->carried = false;
			d->xfer = -1;
			_KePrint("[deodhaiXR]: '%s' stays on the desktop (%s)\r\n", d->blk.el->name ? d->blk.el->name : "?",
					 MaibraStrError(ev->status));
		}
		return;
	}
}

static int desk_at(int x, int y) {
	for (int i = MAX_DESK - 1; i >= 0; i--) {
		DeskEl* d = &g_desk[i];
		if (!d->used || d->carried)
			continue;
		int lx = x - d->x, ly = y - d->y;
		if (lx < 0 || ly < 0 || lx >= DESK_W || ly >= DESK_H)
			continue;
		if ((d->pix[ly * DESK_W + lx] >> 24) > 40) /* on him, not the air around him */
			return i;
	}
	return -1;
}

static uint32_t tlv_add(uint8_t* p, uint32_t at, uint16_t tag, const void* v, uint16_t len) {
	memcpy(p + at, &tag, 2);
	memcpy(p + at + 2, &len, 2);
	memcpy(p + at + 4, (void*)v, len);
	return at + 4 + len;
}

/* pick a desktop element up: it leaves as a move, the compositor its source */
static void desk_drag(int i) {
	DeskEl* d = &g_desk[i];
	const MaibraElement* el = d->blk.el;
	uint8_t props[160];
	uint32_t plen = d->props_len;
	if (plen)
		memcpy(props, d->props, plen);
	else {
		uint32_t kind = WK_SURFACE;
		int32_t rect[4] = {-1, -1, 400, 280};
		plen = tlv_add(props, 0, WT_TYPE, &kind, 4);
		plen = tlv_add(props, plen, WT_RECT, rect, 16);
	}
	uint32_t slen = el->MaibraSave ? el->MaibraSave(&d->inst, g_desk_state, sizeof(g_desk_state)) : 0;
	if (slen > sizeof(g_desk_state))
		slen = 0;
	MbrManifest mf = d->mf;
	memset(mf.origin_app, 0, sizeof(mf.origin_app));
	strncpy(mf.origin_app, "desktop", sizeof(mf.origin_app) - 1);
	mf.created_ms = _KeGetCurrentMS();
	MbrParcelBuilder pb;
	MbrParcelInit(&pb, MBR_PF_MOVE);
	MbrParcelAdd(&pb, MBR_SEC_MANIFEST, 0, &mf, sizeof(mf));
	MbrParcelAdd(&pb, MBR_SEC_WIDGET, 0, props, plen);
	MbrParcelAdd(&pb, MBR_SEC_BLOCK, MBR_ARCH_ARM64, d->raw, d->raw_len);
	if (slen)
		MbrParcelAdd(&pb, MBR_SEC_STATE, 0, g_desk_state, slen);
	void* parcel = NULL;
	uint32_t len = 0;
	if (MbrParcelFinish(&pb, &parcel, &len) != MBR_OK)
		return;
	int32_t x = -1;
	int rc = MaibraSend(parcel, len, MBR_MODE_MOVE | MBR_MODE_F_DESKTOP, 0, 0, 0, DESK_W, DESK_H, &x);
	free(parcel);
	if (rc != MBR_OK) {
		_KePrint("[deodhaiXR]: cannot pick '%s' up: %s\r\n", el->name ? el->name : "?", MaibraStrError(rc));
		return;
	}
	d->xfer = x;
	d->carried = true;
	g_desk_xfer = x;
	_KePrint("[deodhaiXR]: '%s' picked up from the desktop (xfer %x, %d bytes)\r\n", el->name ? el->name : "?", x, len);
}

/* every frame: each element gets its frame, then is drawn over the screen */
static void desk_draw(ChCanvas* canv) {
	uint64_t now = _KeGetCurrentMS();
	for (int i = 0; i < MAX_DESK; i++) {
		DeskEl* d = &g_desk[i];
		if (!d->used)
			continue;
		uint32_t dt = (uint32_t)(now - d->last_ms);
		if (dt >= DESK_FRAME_MS && d->blk.el->MaibraFrame) {
			d->last_ms = now;
			d->blk.el->MaibraFrame(&d->inst, dt);
		}
		if (d->carried)
			continue;
		d->y = desk_ground();
		if (!ov_save(canv, &d->ov, d->x, d->y, DESK_W, DESK_H))
			continue;
		for (int r = 0; r < DESK_H; r++) {
			int cy = d->y + r;
			if (cy < 0 || cy >= (int)canv->canvasHeight)
				continue;
			uint32_t* row = (uint32_t*)canv->buffer + cy * canv->canvasWidth;
			for (int c = 0; c < DESK_W; c++) {
				int cx = d->x + c;
				if (cx < 0 || cx >= (int)canv->canvasWidth)
					continue;
				uint32_t s = d->pix[r * DESK_W + c];
				uint32_t a = s >> 24;
				if (a)
					row[cx] = blend(s, row[cx], a + (a >> 7));
			}
		}
	}
}

static void desk_undraw(ChCanvas* canv) {
	for (int i = MAX_DESK - 1; i >= 0; i--)
		if (g_desk[i].used)
			ov_restore(canv, &g_desk[i].ov);
}

void DeodhaiMaibraInit() {
	/* ACCEPT: elements dropped on the desktop or arriving from another
	 * device come to the compositor itself (MBR_TARGET_PID, our pid) */
	int rc = MaibraOpen(MBR_ROLE_COMPOSITOR | MBR_REG_ACCEPT, "deodhaixr");
	g_on = rc == MBR_OK;
	_KePrint("[deodhaiXR]: maibra compositor %s\r\n", g_on ? "registered" : MaibraStrError(rc));
	g.ghost = (uint32_t*)malloc(GHOST_MAX_W * GHOST_MAX_H * 4);
	ov_alloc(&g.ov, GHOST_MAX_W * GHOST_MAX_H);
	ov_alloc(&g_note_ov, NOTE_W_MAX * NOTE_H);
	for (int i = 0; i < MAX_PORTALS; i++)
		ov_alloc(&g_portal[i], PORTAL_W * PORTAL_H);
	memset(&g_peers, 0, sizeof(g_peers));
	if (g_on) {
		g_font = ChInitialiseFont((char*)XENEVA_DEFAULT_FONT);
		MaibraGetPeers(&g_peers);
	}
}

bool DeodhaiMaibraDragging() {
	return g.active;
}

static void begin(const MbrEvent* ev, Cursor* cur) {
	/* from another device, and it can live on the desktop: it walks in,
	 * whatever the pointer is doing */
	if (ev->peer != 0 && !find_handle(ev->window) && (ev->mode & MBR_MODE_F_DESKTOP)) {
		int rc = MaibraDrop(ev->xfer, MBR_TARGET_PID, _KeGetProcessID(), 0, -1, 0);
		_KePrint("[deodhaiXR]: maibra %x from another device onto the desktop: %s\r\n", ev->xfer, MaibraStrError(rc));
		return;
	}
	if (g.active || !g.ghost) {
		MaibraDrop(ev->xfer, MBR_TARGET_CANCEL, 0, 0, 0, 0);
		return;
	}
	Window* src = find_handle(ev->window);
	g.remote = !src && ev->peer != 0;
	g.mode = ev->mode;
	g.desk = -1;
	g.alpha_ghost = false;
	/* a desktop element we picked up: its own pixels are the ghost */
	if (ev->xfer == g_desk_xfer) {
		g_desk_xfer = -1;
		for (int i = 0; i < MAX_DESK; i++)
			if (g_desk[i].used && g_desk[i].xfer == ev->xfer)
				g.desk = i;
		if (g.desk >= 0) {
			DeskEl* d = &g_desk[g.desk];
			memcpy(g.ghost, d->pix, DESK_W * DESK_H * 4);
			g.w = DESK_W;
			g.h = DESK_H;
			g.xfer = ev->xfer;
			g.src_handle = 0;
			g.offx = g_desk_offx;
			g.offy = g_desk_offy;
			g.alpha_ghost = true;
			g.logged = false;
			g.active = true;
			g_hover_portal = -1;
			_KePrint("[deodhaiXR]: maibra drag %x from the desktop\r\n", ev->xfer);
			return;
		}
	}
	int w = ev->w > 0 ? ev->w : 80, h = ev->h > 0 ? ev->h : 35;
	if (g.remote) {
		w = REMOTE_GHOST_W;
		h = REMOTE_GHOST_H;
	}
	if (w > GHOST_MAX_W)
		w = GHOST_MAX_W;
	if (h > GHOST_MAX_H)
		h = GHOST_MAX_H;
	g.w = w;
	g.h = h;
	g.xfer = ev->xfer;
	g.src_handle = src ? ev->window : 0;
	memset(g.origin_name, 0, sizeof(g.origin_name));
	if (g.remote) {
		const char* n = peer_name(ev->peer);
		strncpy(g.origin_name, n ? n : "another device", MBR_NAME_MAX - 1);
	}
	if (src) {
		/* the widget as it looks right now, from the source back buffer */
		WinSharedInfo* i = (WinSharedInfo*)src->sharedInfo;
		for (int r = 0; r < h; r++)
			for (int c = 0; c < w; c++) {
				int sx = ev->x + c, sy = ev->y + r;
				g.ghost[r * w + c] = (sx >= 0 && sy >= 0 && sx < i->width && sy < i->height)
										 ? src->backBuffer[sy * i->width + sx]
										 : 0xFF808080;
			}
		g.offx = cur->xpos - (i->x + ev->x);
		g.offy = cur->ypos - (i->y + ev->y);
		if (g.offx < 0 || g.offx >= w)
			g.offx = w / 2;
		if (g.offy < 0 || g.offy >= h)
			g.offy = h / 2;
	} else {
		for (int k = 0; k < w * h; k++)
			g.ghost[k] = COL_REMOTE;
		g.offx = w / 2;
		g.offy = h / 2;
	}
	g.logged = false;
	g.active = true;
	g_hover_portal = -1;
	if (g.remote)
		_KePrint("[deodhaiXR]: maibra %x arrived from '%s', click to place it\r\n", ev->xfer, g.origin_name);
	else
		_KePrint("[deodhaiXR]: maibra drag %x %dx%d from window %d\r\n", ev->xfer, w, h, ev->window);
	if (src) {
		DeodhaiMaibraDragBegan(ev->window);
		/* the 3D view stacks by distance, not focus: a window that covers
		 * most of the screen (Phulbari) steps back, so what lies behind it
		 * can be dropped on. Smaller ones stay where they are. */
		WinSharedInfo* si = (WinSharedInfo*)src->sharedInfo;
		if (Deodhai3DEnabled() && g_screen_w && 2 * si->width * si->height >= g_screen_w * g_screen_h)
			Deodhai3DWindowSendToBack(src);
	}
}

static void end_drag() {
	g.active = false;
	g.remote = false;
	g.desk = -1;
	g.alpha_ghost = false;
	g_hover_portal = -1;
}

static const char* via_name(int32_t via) {
	return via == MBR_VIA_BLUETOOTH ? "Bluetooth" : via == MBR_VIA_NETWORK ? "Wi-Fi" : "nothing";
}

static void note_show(const MbrEvent* ev) {
	const char* n = peer_name(ev->peer);
	char who[MBR_NAME_MAX + 2];
	strncpy(who, n ? n : "the other device", MBR_NAME_MAX);
	who[MBR_NAME_MAX] = 0;
	switch (ev->mode) {
	case MBR_NOTE_CONNECTING:
		snprintf(g_note, sizeof(g_note), "Connecting to %s over %s ...", who, via_name(ev->status));
		break;
	case MBR_NOTE_CONNECTED:
		snprintf(g_note, sizeof(g_note), "Connected to %s over %s, sending", who, via_name(ev->status));
		break;
	case MBR_NOTE_INCOMING:
		snprintf(g_note, sizeof(g_note), "Receiving from %s over %s ...", who, via_name(ev->status));
		break;
	case MBR_NOTE_DELIVERED:
		if (ev->status == MBR_OK)
			snprintf(g_note, sizeof(g_note), "%s took it", who);
		else
			snprintf(g_note, sizeof(g_note), "%s did not take it: %s", who, MaibraStrError(ev->status));
		break;
	case MBR_NOTE_FAILED:
		switch (ev->x) {
		case MBR_WHY_PAGE:
			snprintf(g_note, sizeof(g_note), "%s did not answer over Bluetooth, retrying", who);
			break;
		case MBR_WHY_CHANNEL:
			snprintf(g_note, sizeof(g_note), "%s refused the Bluetooth channel, retrying", who);
			break;
		case MBR_WHY_BUSY:
			snprintf(g_note, sizeof(g_note), "Bluetooth is busy with another device, retrying");
			break;
		case MBR_WHY_CONNECT:
			snprintf(g_note, sizeof(g_note), "%s is not reachable over Wi-Fi, retrying", who);
			break;
		case MBR_WHY_LOST:
			snprintf(g_note, sizeof(g_note), "Lost the %s connection to %s", via_name(ev->status), who);
			break;
		default:
			snprintf(g_note, sizeof(g_note), "%s is out of reach (no Bluetooth, no Wi-Fi)", who);
			break;
		}
		break;
	default:
		return;
	}
	g_note_until = _KeGetCurrentMS() + NOTE_MS;
	_KePrint("[deodhaiXR]: maibra note: %s\r\n", g_note);
}

static void note_draw(ChCanvas* canv) {
	if (!g_note[0] || _KeGetCurrentMS() > g_note_until || !g_font)
		return;
	int tw = text_w(g_note, 13);
	int w = tw + 40;
	if (w > NOTE_W_MAX)
		w = NOTE_W_MAX;
	int x = (g_screen_w - w) / 2, y = g_screen_h - 130;
	if (!ov_save(canv, &g_note_ov, x, y, w, NOTE_H))
		return;
	fill_blend(canv, x, y, w, NOTE_H, COL_PANEL, 235);
	fill_blend(canv, x, y, 4, NOTE_H, COL_ACCENT, 256);
	text_at(canv, g_note, x + 20, y + 22, 13, COL_TEXT);
}

void DeodhaiMaibraPoll(Cursor* cur) {
	if (!g_on)
		return;
	MbrEvent ev;
	while (MaibraNextEvent(&ev, 0) == MBR_OK) {
		if (ev.type == MBR_EVT_DRAG_BEGIN)
			begin(&ev, cur);
		else if (ev.type == MBR_EVT_DRAG_CANCEL && g.active && ev.xfer == g.xfer)
			end_drag();
		else if (ev.type == MBR_EVT_PEERS) {
			MaibraGetPeers(&g_peers);
			_KePrint("[deodhaiXR]: maibra knows %d other device(s)\r\n", g_peers.count);
		} else if (ev.type == MBR_EVT_NOTE)
			note_show(&ev);
		else if (ev.type == MBR_EVT_OFFER)
			desk_take(&ev);
		else if (ev.type == MBR_EVT_COMPLETE)
			desk_complete(&ev);
	}
}

/* put the carried transfer down at (x, y): a portal sends it to that device,
 * a window takes it, anything else cancels it */
static void drop_at(int x, int y) {
	int rc;
	int portal = portal_at(x, y);
	if (portal >= 0) {
		const MbrPeer* p = &g_peers.peers[portal];
		rc = MaibraDrop(g.xfer, MBR_TARGET_PEER, (int32_t)p->id, 0, 0, 0);
		_KePrint("[deodhaiXR]: maibra %x sent to '%s' (peer %d): %s\r\n", g.xfer, p->name, p->id,
				 MaibraStrError(rc));
		end_drag();
		return;
	}
	int wx = 0, wy = 0;
	Window* t = window_at(x, y, &wx, &wy);
	if (t && t->handle != g.src_handle) {
		rc = MaibraDrop(g.xfer, MBR_TARGET_TID, t->ownerId, t->handle, wx, wy);
		_KePrint("[deodhaiXR]: maibra drop %x on '%s' (owner %d): %s\r\n", g.xfer, t->title ? t->title : "?",
				 t->ownerId, MaibraStrError(rc));
	} else if (!t && g.desk >= 0) {
		/* a desktop element put down elsewhere on the desktop */
		DeskEl* d = &g_desk[g.desk];
		MaibraDrop(g.xfer, MBR_TARGET_CANCEL, 0, 0, 0, 0);
		d->x = x - g.offx;
		int sw = g_screen_w ? g_screen_w : 1024;
		if (d->x < 0)
			d->x = 0;
		if (d->x > sw - DESK_W)
			d->x = sw - DESK_W;
		d->carried = false;
		d->xfer = -1;
	} else if (!t && (g.mode & MBR_MODE_F_DESKTOP)) {
		/* out of a window onto the desktop: the compositor takes it */
		rc = MaibraDrop(g.xfer, MBR_TARGET_PID, _KeGetProcessID(), 0, x, y);
		_KePrint("[deodhaiXR]: maibra drop %x on the desktop: %s\r\n", g.xfer, MaibraStrError(rc));
	} else {
		MaibraDrop(g.xfer, MBR_TARGET_CANCEL, 0, 0, 0, 0);
		_KePrint("[deodhaiXR]: maibra drag %x cancelled\r\n", g.xfer);
	}
	end_drag();
}

bool DeodhaiMaibraMouse(int x, int y, int button) {
	if (!g.active) {
		if (g_swallow_release) {
			if (!(button & (BTN_LEFT | BTN_RIGHT)))
				g_swallow_release = false;
			return true;
		}
		/* a desktop element under the pointer: a click, or picked up */
		if (button & BTN_LEFT) {
			if (g_desk_press < 0) {
				int i = desk_at(x, y);
				if (i < 0)
					return false;
				g_desk_press = i;
				g_desk_px = x;
				g_desk_py = y;
				g_desk_offx = x - g_desk[i].x;
				g_desk_offy = y - g_desk[i].y;
				return true;
			}
			DeskEl* d = &g_desk[g_desk_press];
			int dx = x - g_desk_px, dy = y - g_desk_py;
			if (d->used && !d->carried && dx * dx + dy * dy >= DESK_DRAG_PX * DESK_DRAG_PX)
				desk_drag(g_desk_press);
			return true;
		}
		if (g_desk_press >= 0) {
			DeskEl* d = &g_desk[g_desk_press];
			g_desk_press = -1;
			if (d->used && !d->carried && d->blk.el->MaibraActionHandle)
				d->blk.el->MaibraActionHandle(&d->inst);
			return true;
		}
		return false;
	}
	if (!(button & BTN_LEFT))
		g_desk_press = -1;
	g_hover_portal = portal_at(x, y);
	if (g.remote) {
		if (button & BTN_RIGHT) {
			MaibraDrop(g.xfer, MBR_TARGET_CANCEL, 0, 0, 0, 0);
			_KePrint("[deodhaiXR]: maibra %x from '%s' turned away\r\n", g.xfer, g.origin_name);
			end_drag();
			g_swallow_release = true;
			return true;
		}
		if (!(button & BTN_LEFT))
			return false; /* carried along; apps still see the pointer move */
		drop_at(x, y);
		g_swallow_release = true;
		return true;
	}
	if (button & BTN_LEFT)
		return true; /* still carrying it */
	drop_at(x, y);
	return true;
}

/* ------------------------------------------------------------------ */
/* drawing                                                            */
/* ------------------------------------------------------------------ */

void DeodhaiMaibraUndraw(ChCanvas* canv) {
	/* the reverse of the drawing order: the ghost, the portals, the note,
	 * the desktop elements */
	ov_restore(canv, &g.ov);
	for (int i = MAX_PORTALS - 1; i >= 0; i--)
		ov_restore(canv, &g_portal[i]);
	ov_restore(canv, &g_note_ov);
	desk_undraw(canv);
}

static void draw_portal(ChCanvas* canv, int i) {
	int x, y;
	portal_rect(i, &x, &y);
	if (!ov_save(canv, &g_portal[i], x, y, PORTAL_W, PORTAL_H))
		return;
	bool hot = i == g_hover_portal;
	uint32_t edge = hot ? COL_ACCENT : COL_TEXT_SOFT;
	fill_blend(canv, x, y, PORTAL_W, PORTAL_H, COL_PANEL, hot ? 245 : 215);
	frame_rect(canv, x, y, PORTAL_W, PORTAL_H, hot ? 3 : 2, edge);
	const MbrPeer* p = &g_peers.peers[i];
	char how[48];
	if (p->via == MBR_VIA_BLUETOOTH)
		snprintf(how, sizeof(how), "send via Bluetooth  %d dBm", (int)p->rssi);
	else if (p->via == MBR_VIA_NETWORK)
		snprintf(how, sizeof(how), "send via Wi-Fi");
	else
		snprintf(how, sizeof(how), "out of range");
	text_at(canv, how, x + 14, y + 24, 11, p->via == MBR_VIA_NONE ? COL_ACCENT : COL_TEXT_SOFT);
	text_at(canv, p->name, x + 14, y + 46, 15, COL_TEXT);
	/* an arrow pointing off the screen */
	for (int k = 0; k < 9; k++)
		fill_blend(canv, x + PORTAL_W - 30 + k, y + PORTAL_H / 2 - (9 - k), 1, 2 * (9 - k), edge, 256);
	if (!g.logged)
		_KePrint("[deodhaiXR]: maibra portal '%s' (peer %d) at %d,%d\r\n", p->name, p->id, x, y);
}

void DeodhaiMaibraDraw(ChCanvas* canv, Cursor* cur) {
	g_screen_w = (int)canv->canvasWidth;
	g_screen_h = (int)canv->canvasHeight;
	desk_draw(canv);
	note_draw(canv);
	if (!g.active)
		return;
	for (int i = 0; i < portal_count(); i++)
		draw_portal(canv, i);
	g.logged = true;

	int x = cur->xpos - g.offx, y = cur->ypos - g.offy;
	if (!ov_save(canv, &g.ov, x, y, g.w, g.h))
		return;
	for (int r = 0; r < g.h; r++) {
		int cy = y + r;
		if (cy < 0 || cy >= (int)canv->canvasHeight)
			continue;
		for (int c = 0; c < g.w; c++) {
			int cx = x + c;
			if (cx < 0 || cx >= (int)canv->canvasWidth)
				continue;
			uint32_t* px = (uint32_t*)canv->buffer + cy * canv->canvasWidth + cx;
			uint32_t sp = g.ghost[r * g.w + c];
			if (g.alpha_ghost) {
				/* a desktop element: its own alpha, a little see-through */
				uint32_t a = (sp >> 24) * 220 / 255;
				if (a)
					*px = blend(sp, *px, a);
			} else {
				/* 3/4 widget, 1/4 what is under it */
				*px = blend(sp, *px, 192);
			}
		}
	}
	if (g.remote) {
		frame_rect(canv, x, y, g.w, g.h, 2, COL_TEXT);
		char line[MBR_NAME_MAX + 8];
		strcpy(line, "from ");
		strncat(line, g.origin_name, MBR_NAME_MAX);
		text_at(canv, line, x + (g.w - text_w(line, 13)) / 2, y + 30, 13, COL_TEXT);
		const char* hint = "click to place";
		text_at(canv, hint, x + (g.w - text_w(hint, 10)) / 2, y + 52, 10, COL_TEXT_SOFT);
	}
}
