/*
 * pbframe.cpp -- a frame of Phulbari as a Maibra element block
 * (Docs/Development/Maibra.md §5, §12). Built into pbframe.mbk together
 * with the unchanged animation engine (../scene.cpp): a PE DLL with no
 * imports, entry point MaibraCodePointer.
 *
 * Dragged out of Phulbari, the element carries the cut that was on screen.
 * In the receiving app it renders the scene at its own size and keeps
 * playing that frame, one cut every PB_CUT_MS on the host's frame clock
 * (MaibraFrame), looping back to the frame's first cut at its end. A click
 * pauses and resumes it.
 *
 * Each placed element is its own copy of the block, so the engine's
 * globals (one scene) are per element.
 *
 * Freestanding: malloc and free come from the host table; the few string
 * functions the engine needs are defined here.
 */
#include <stdint.h>
#include <stddef.h>
#include "../../../Libs/Maibra/maibra_block.h"
#include "../phulbari.h"

/* the state Phulbari puts in the parcel (MBR_SEC_STATE) */
typedef struct {
	uint32_t cut;   /* cut of the loop on screen when it was dragged */
	uint32_t frame; /* 1..9 */
} PbFrameState;

static const MaibraHost* H;
static MaibraInst* g_inst;
static uint32_t* g_px; /* the element's own surface, w x h ARGB */
static int g_w, g_h;
static uint32_t g_start, g_end, g_frame;
static uint32_t g_acc;
static bool g_paused;
static uint32_t g_steps;

/* ---- what the engine (and the compiler) need from a C library ---- */

extern "C" void* malloc(unsigned int n) {
	return H->xe->malloc(n);
}

extern "C" void free(void* p) {
	if (p)
		H->xe->free(p);
}

extern "C" void* memset(void* d, int c, size_t n) {
	unsigned char* p = (unsigned char*)d;
	while (n--)
		*p++ = (unsigned char)c;
	return d;
}

extern "C" void* memcpy(void* d, void* s, size_t n) {
	unsigned char* p = (unsigned char*)d;
	const unsigned char* q = (const unsigned char*)s;
	while (n--)
		*p++ = *q++;
	return d;
}

extern "C" int memcmp(const void* a, const void* b, size_t n) {
	const unsigned char* p = (const unsigned char*)a;
	const unsigned char* q = (const unsigned char*)b;
	for (; n; n--, p++, q++)
		if (*p != *q)
			return *p - *q;
	return 0;
}

/* ---- a log line without printf ---- */

static char* put_str(char* d, const char* s) {
	while (*s)
		*d++ = *s++;
	*d = 0;
	return d;
}

static char* put_u(char* d, uint32_t v) {
	char t[12];
	int n = 0;
	do {
		t[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (n)
		*d++ = t[--n];
	*d = 0;
	return d;
}

static void log_cut(const char* what) {
	char line[96];
	char* p = put_str(line, "phulbari.frame ");
	p = put_u(p, g_frame);
	p = put_str(p, ": ");
	p = put_str(p, what);
	p = put_str(p, " cut ");
	put_u(p, PbLoopCut());
	H->log(line);
}

/* ---- drawing ---- */

static void show_all() {
	PbRender(g_px, g_w, true, NULL, NULL, NULL, NULL);
	H->present(g_inst, g_px, g_w, 0, 0, g_w, g_h);
}

static void show_changes() {
	int x, y, w, h;
	if (PbRender(g_px, g_w, false, &x, &y, &w, &h))
		H->present(g_inst, g_px, g_w, x, y, w, h);
}

/* ---- standard callbacks ---- */

static int attach(MaibraInst* in, const void* state, uint32_t len) {
	g_inst = in;
	H->get_size(in, &g_w, &g_h);
	g_px = (uint32_t*)H->xe->malloc((size_t)g_w * g_h * 4);
	if (!g_px || !PbInit(g_w, g_h)) {
		H->log("phulbari.frame: too small or out of memory");
		return -1;
	}
	uint32_t cut = 0;
	if (state && len >= sizeof(PbFrameState))
		cut = ((const PbFrameState*)state)->cut;
	g_frame = (uint32_t)PbFrameOf(cut, &g_start, &g_end);
	PbSeek(cut);
	log_cut("attached at");
	return 0;
}

static void frame(MaibraInst* in, uint32_t dt_ms) {
	(void)in;
	if (!g_px || g_paused)
		return;
	g_acc += dt_ms;
	if (g_acc < PB_CUT_MS)
		return;
	/* one cut per call: a late tick does not make the scene jump */
	g_acc = g_acc >= 2 * PB_CUT_MS ? 0 : g_acc - PB_CUT_MS;
	if (PbLoopCut() + 1 >= g_end) {
		PbSeek(g_start); /* the frame is over: play it again */
		show_all();
		log_cut("looped to");
	} else {
		PbStep();
		show_changes();
	}
	if (++g_steps % 40 == 0)
		log_cut("playing");
}

static void paint(MaibraInst* in, MaibraCanvas* cv) {
	(void)in;
	(void)cv;
	if (g_px)
		H->present(g_inst, g_px, g_w, 0, 0, g_w, g_h); /* the surface holds the last cut */
}

static void action(MaibraInst* in) {
	(void)in;
	g_paused = !g_paused;
	log_cut(g_paused ? "paused at" : "resumed at");
}

static uint32_t save(MaibraInst* in, void* buf, uint32_t cap) {
	(void)in;
	if (cap < sizeof(PbFrameState))
		return 0;
	PbFrameState* s = (PbFrameState*)buf;
	s->cut = PbLoopCut();
	s->frame = g_frame;
	return sizeof(PbFrameState);
}

static void detach(MaibraInst* in) {
	(void)in;
	PbShutdown();
	if (g_px)
		H->xe->free(g_px);
	g_px = NULL;
}

static const MaibraElement E = {
	MAIBRA_ABI_VERSION,
	sizeof(MaibraElement),
	"phulbari.frame",
	1,
	attach,
	save,
	detach,
	action,
	NULL,
	NULL,
	paint,
	frame,
};

extern "C" const MaibraElement* MaibraCodePointer(const MaibraHost* host) {
	if (!host || host->abi < MAIBRA_ABI_VERSION || host->size < sizeof(MaibraHost))
		return NULL;
	H = host;
	return &E;
}
