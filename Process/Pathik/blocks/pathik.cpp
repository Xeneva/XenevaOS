/*
 * pathik.cpp -- Pathik, a little traveller, as a Maibra element block
 * (Docs/Development/Maibra.md). Built into pathik.mbk: a PE DLL with no
 * imports, entry point MaibraCodePointer.
 *
 * The same code runs wherever he is:
 *   in an app      his meadow (art.h) with him walking along the path,
 *                  stopping, looking around; presents only what changed
 *   on the desktop the compositor hosts the block (host->on_desktop): he is
 *                  drawn alone on transparent pixels and walks along the
 *                  bottom of the screen by asking the host to move him
 *                  (host->walk), turning round at the edges
 *
 * What travels with him (MaibraSave): how many trips he has made and which
 * way he was facing. Arriving somewhere, he waves.
 *
 * Each placed element is its own copy of the block: the globals are his.
 */
#include <stdint.h>
#include <stddef.h>
#include "../../../Libs/Maibra/maibra_block.h"
#include "../art.h"

#define PK_STATE_MAGIC 0x4B485450u /* "PTHK" */

typedef struct {
	uint32_t magic;
	uint32_t trips;
	int32_t facing; /* 1 right, -1 left */
	uint32_t reserved;
} PkState;

static const MaibraHost* H;
static MaibraInst* g_inst;
static bool g_desktop;
static int g_w, g_h;
static uint32_t* g_bg;	 /* app: the meadow */
static uint32_t* g_out;	 /* what is presented */
static float g_x;		 /* app: feet x in the meadow; desktop: unused */
static int g_facing = 1;
static float g_carry;	 /* desktop: fractional pixels not yet walked */
static PkPose g_pose;
static uint32_t g_trips;
static int g_mode;		 /* 0 walk, 1 idle, 2 wave */
static float g_mode_left;
static uint32_t g_rng = 0x2545F491u;
static int g_last_x0, g_last_x1; /* app: the sprite's last columns */

/* ---- what the compiler may call ---- */

extern "C" void* memset(void* d, int c, size_t n) {
	unsigned char* p = (unsigned char*)d;
	while (n--)
		*p++ = (unsigned char)c;
	return d;
}

extern "C" void* memcpy(void* d, const void* s, size_t n) {
	unsigned char* p = (unsigned char*)d;
	const unsigned char* q = (const unsigned char*)s;
	while (n--)
		*p++ = *q++;
	return d;
}

static float rnd01() {
	g_rng = g_rng * 1664525u + 1013904223u;
	return (float)((g_rng >> 8) & 0xFFFF) / 65535.0f;
}

static void say(const char* what) {
	char line[80];
	char* p = line;
	const char* a = "pathik: ";
	while (*a)
		*p++ = *a++;
	while (*what && p < line + 60)
		*p++ = *what++;
	*p++ = ' ';
	*p++ = '(';
	uint32_t t = g_trips;
	char d[10];
	int n = 0;
	do {
		d[n++] = (char)('0' + t % 10);
		t /= 10;
	} while (t && n < 9);
	while (n)
		*p++ = d[--n];
	const char* b = " trips)";
	while (*b)
		*p++ = *b++;
	*p = 0;
	H->log(line);
}

static void next_mode() {
	float r = rnd01();
	if (g_mode == 0 && r < 0.45f) {
		g_mode = 1; /* stop, look around */
		g_mode_left = 1.4f + rnd01() * 2.0f;
	} else {
		if (g_mode != 0 && rnd01() < 0.35f)
			g_facing = -g_facing;
		g_mode = 0;
		g_mode_left = 3.0f + rnd01() * 4.0f;
	}
}

/* ---- drawing ---- */

/* the desktop: him alone, transparent around him */
static void draw_desktop() {
	for (int i = 0; i < g_w * g_h; i++)
		g_out[i] = 0;
	PkCanvas cv = {g_out, g_w, g_w, g_h, g_facing < 0, (g_w - PK_SPR_W) / 2, g_h - PK_SPR_H};
	pk_draw_character(&cv, &g_pose, 1);
	H->present(g_inst, g_out, g_w, 0, 0, g_w, g_h);
}

/* the app: the meadow, him on the path; only the columns that changed */
static void draw_app(bool all) {
	int foot = pk_ground(g_h);
	int sx = (int)g_x - PK_SPR_W / 2, sy = foot - PK_FOOT_Y;
	int x0 = sx, x1 = sx + PK_SPR_W;
	int ux0 = all ? 0 : (x0 < g_last_x0 ? x0 : g_last_x0);
	int ux1 = all ? g_w : (x1 > g_last_x1 ? x1 : g_last_x1);
	if (ux0 < 0)
		ux0 = 0;
	if (ux1 > g_w)
		ux1 = g_w;
	int uy0 = all ? 0 : (sy < 0 ? 0 : sy), uy1 = all ? g_h : (sy + PK_SPR_H > g_h ? g_h : sy + PK_SPR_H);
	for (int y = uy0; y < uy1; y++)
		memcpy(g_out + y * g_w + ux0, g_bg + y * g_w + ux0, (size_t)(ux1 - ux0) * 4);
	PkCanvas cv = {g_out, g_w, g_w, g_h, g_facing < 0, sx, sy};
	pk_draw_character(&cv, &g_pose, 1);
	g_last_x0 = x0;
	g_last_x1 = x1;
	if (ux1 > ux0 && uy1 > uy0)
		H->present(g_inst, g_out, g_w, ux0, uy0, ux1 - ux0, uy1 - uy0);
}

/* ---- standard callbacks ---- */

static int attach(MaibraInst* in, const void* state, uint32_t len) {
	g_inst = in;
	g_desktop = H->size >= MAIBRA_HOST_SIZE_V2 && H->on_desktop && H->on_desktop(in);
	H->get_size(in, &g_w, &g_h);
	if (g_w < PK_SPR_W || g_h < PK_SPR_H) {
		H->log("pathik: too small a place to stand");
		return -1;
	}
	g_rng ^= (uint32_t)H->xe->time_ms() * 2654435761u;
	g_out = (uint32_t*)H->xe->malloc((size_t)g_w * g_h * 4);
	if (!g_out)
		return -1;
	if (!g_desktop) {
		g_bg = (uint32_t*)H->xe->malloc((size_t)g_w * g_h * 4);
		if (!g_bg)
			return -1;
		pk_draw_meadow(g_bg, g_w, g_w, g_h);
		memcpy(g_out, g_bg, (size_t)g_w * g_h * 4);
		g_x = (float)g_w * 0.45f;
		g_last_x0 = g_last_x1 = 0;
	}
	const PkState* st = (const PkState*)state;
	if (st && len >= sizeof(PkState) && st->magic == PK_STATE_MAGIC) {
		g_trips = st->trips + 1; /* he just travelled to get here */
		g_facing = st->facing < 0 ? -1 : 1;
	}
	/* arriving anywhere (or starting out): wave first */
	g_mode = 2;
	g_mode_left = 2.2f;
	g_pose.wave = 0.01f;
	say(g_desktop ? "walking on the desktop" : "home in the meadow");
	return 0;
}

static uint32_t save(MaibraInst* in, void* buf, uint32_t cap) {
	(void)in;
	if (cap < sizeof(PkState))
		return 0;
	PkState* s = (PkState*)buf;
	s->magic = PK_STATE_MAGIC;
	s->trips = g_trips;
	s->facing = g_facing;
	s->reserved = 0;
	return sizeof(PkState);
}

static void detach(MaibraInst* in) {
	(void)in;
	say("leaving");
	if (g_out)
		H->xe->free(g_out);
	if (g_bg)
		H->xe->free(g_bg);
	g_out = g_bg = 0;
}

static void frame(MaibraInst* in, uint32_t dt_ms) {
	(void)in;
	if (!g_out)
		return;
	float dt = (float)(dt_ms > 200 ? 200 : dt_ms) / 1000.0f;
	g_mode_left -= dt;
	if (g_mode_left <= 0) {
		if (g_mode == 2)
			g_pose.wave = 0;
		next_mode();
	}
	g_pose.walking = g_mode == 0;
	g_pose.breathe += dt;
	if (g_mode == 2)
		g_pose.wave += dt;
	if (g_pose.walking) {
		g_pose.phase += dt / 0.85f;
		if (g_pose.phase >= 1.0f)
			g_pose.phase -= 1.0f;
		float speed = g_desktop ? 46.0f : 30.0f;
		if (g_desktop) {
			g_carry += speed * dt * (float)g_facing;
			int step = (int)g_carry;
			if (step) {
				int moved = H->walk(in, step);
				g_carry -= (float)step;
				if (moved != step) {
					g_facing = -g_facing; /* the edge of the screen */
					g_carry = 0;
				}
			}
		} else {
			g_x += speed * dt * (float)g_facing;
			float lo = 112.0f, hi = (float)g_w - 30.0f;
			if (g_x < lo) {
				g_x = lo;
				g_facing = 1;
			} else if (g_x > hi) {
				g_x = hi;
				g_facing = -1;
			}
		}
	}
	if (g_desktop)
		draw_desktop();
	else
		draw_app(false);
}

static void paint(MaibraInst* in, MaibraCanvas* cv) {
	(void)in;
	(void)cv;
	if (!g_out)
		return;
	if (g_desktop)
		draw_desktop();
	else
		draw_app(true);
}

static void action(MaibraInst* in) {
	(void)in;
	/* a click: he waves back */
	g_mode = 2;
	g_mode_left = 1.6f;
	g_pose.wave = 0.01f;
}

static const MaibraElement E = {
	MAIBRA_ABI_VERSION,
	sizeof(MaibraElement),
	"pathik",
	1,
	attach,
	save,
	detach,
	action,
	NULL,
	NULL,
	paint,
	frame,
	MAIBRA_EL_DESKTOP,
};

extern "C" const MaibraElement* MaibraCodePointer(const MaibraHost* host) {
	if (!host || host->abi < MAIBRA_ABI_VERSION || host->size < MAIBRA_HOST_SIZE_V2 - 2 * sizeof(void*))
		return NULL;
	H = host;
	return &E;
}
