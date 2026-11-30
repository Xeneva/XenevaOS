/*
 * art.h -- Pathik and his meadow, drawn procedurally into ARGB pixels.
 *
 * Shared by the element block (blocks/pathik.cpp: the character, in an app
 * or walking on the desktop) and the app (main.cpp: the meadow when he is
 * away), so home looks the same with him and without him.
 *
 * Freestanding: no library calls (the block is a PE DLL with no imports),
 * floats only, square root by the fsqrt instruction.
 */
#ifndef __PATHIK_ART_H__
#define __PATHIK_ART_H__

#include <stdint.h>

/* the character's own box: desktop sprite size, and the size he is drawn
 * at inside the meadow */
#define PK_SPR_W 76
#define PK_SPR_H 112
#define PK_FOOT_Y 104 /* feet, from the top of the sprite */

typedef struct {
	uint32_t* px;
	int pitch, w, h;
	int flip; /* draw mirrored (facing left) */
	int ox, oy; /* where sprite (0,0) lands in the buffer */
} PkCanvas;

static inline float pk_sqrt(float v) {
#if defined(__aarch64__)
	float r;
	__asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(v));
	return r;
#else
	return __builtin_sqrtf(v); /* host preview builds */
#endif
}

static inline float pk_fabs(float v) { return v < 0 ? -v : v; }
static inline float pk_clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

/* sine for any angle in radians (range reduction + a 7th order polynomial) */
static inline float pk_sin(float x) {
	const float tau = 6.2831853f, pi = 3.14159265f;
	int k = (int)(x / tau);
	x -= (float)k * tau;
	if (x < 0)
		x += tau;
	if (x > pi)
		x -= tau;
	/* now -pi..pi; fold to -pi/2..pi/2 */
	if (x > pi / 2)
		x = pi - x;
	else if (x < -pi / 2)
		x = -pi - x;
	float x2 = x * x;
	return x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f)));
}
static inline float pk_cos(float x) { return pk_sin(x + 1.5707963f); }

/* src over dst, both ARGB (not premultiplied); cov = 0..1 coverage */
static inline void pk_blend(uint32_t* d, uint32_t c, float cov) {
	float sa = (float)(c >> 24) / 255.0f * cov;
	if (sa <= 0.003f)
		return;
	uint32_t dv = *d;
	float da = (float)(dv >> 24) / 255.0f;
	float oa = sa + da * (1.0f - sa);
	if (oa <= 0.0f)
		return;
	float r = (((c >> 16) & 0xFF) * sa + ((dv >> 16) & 0xFF) * da * (1.0f - sa)) / oa;
	float g = (((c >> 8) & 0xFF) * sa + ((dv >> 8) & 0xFF) * da * (1.0f - sa)) / oa;
	float b = ((c & 0xFF) * sa + (dv & 0xFF) * da * (1.0f - sa)) / oa;
	*d = ((uint32_t)(oa * 255.0f + 0.5f) << 24) | ((uint32_t)(r + 0.5f) << 16) | ((uint32_t)(g + 0.5f) << 8) |
		 (uint32_t)(b + 0.5f);
}

static inline uint32_t* pk_at(PkCanvas* cv, int sx, int sy) {
	int x = cv->flip ? (PK_SPR_W - 1 - sx) : sx;
	x += cv->ox;
	int y = sy + cv->oy;
	if (x < 0 || y < 0 || x >= cv->w || y >= cv->h)
		return 0;
	return cv->px + y * cv->pitch + x;
}

/* a filled ellipse in sprite coordinates, soft one-pixel edge */
static inline void pk_ellipse(PkCanvas* cv, float cx, float cy, float rx, float ry, uint32_t c) {
	int x0 = (int)(cx - rx - 1), x1 = (int)(cx + rx + 2), y0 = (int)(cy - ry - 1), y1 = (int)(cy + ry + 2);
	for (int y = y0; y < y1; y++)
		for (int x = x0; x < x1; x++) {
			float dx = ((float)x + 0.5f - cx) / rx, dy = ((float)y + 0.5f - cy) / ry;
			float d = pk_sqrt(dx * dx + dy * dy);
			float r = rx < ry ? rx : ry;
			float cov = pk_clamp01((1.0f - d) * r + 0.5f);
			if (cov > 0) {
				uint32_t* p = pk_at(cv, x, y);
				if (p)
					pk_blend(p, c, cov);
			}
		}
}

/* a thick line with round ends (limbs, scarf), soft edge */
static inline void pk_capsule(PkCanvas* cv, float ax, float ay, float bx, float by, float r, uint32_t c) {
	float minx = (ax < bx ? ax : bx) - r - 1, maxx = (ax > bx ? ax : bx) + r + 2;
	float miny = (ay < by ? ay : by) - r - 1, maxy = (ay > by ? ay : by) + r + 2;
	float vx = bx - ax, vy = by - ay;
	float len2 = vx * vx + vy * vy;
	for (int y = (int)miny; y < (int)maxy; y++)
		for (int x = (int)minx; x < (int)maxx; x++) {
			float px = (float)x + 0.5f - ax, py = (float)y + 0.5f - ay;
			float t = len2 > 0 ? (px * vx + py * vy) / len2 : 0;
			t = pk_clamp01(t);
			float dx = px - vx * t, dy = py - vy * t;
			float cov = pk_clamp01(r - pk_sqrt(dx * dx + dy * dy) + 0.5f);
			if (cov > 0) {
				uint32_t* p = pk_at(cv, x, y);
				if (p)
					pk_blend(p, c, cov);
			}
		}
}

/* a filled triangle (hat, roof), plain edges */
static inline void pk_tri(PkCanvas* cv, float x0, float y0, float x1, float y1, float x2, float y2, uint32_t c) {
	float minx = x0 < x1 ? (x0 < x2 ? x0 : x2) : (x1 < x2 ? x1 : x2);
	float maxx = x0 > x1 ? (x0 > x2 ? x0 : x2) : (x1 > x2 ? x1 : x2);
	float miny = y0 < y1 ? (y0 < y2 ? y0 : y2) : (y1 < y2 ? y1 : y2);
	float maxy = y0 > y1 ? (y0 > y2 ? y0 : y2) : (y1 > y2 ? y1 : y2);
	float area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
	if (pk_fabs(area) < 0.01f)
		return;
	for (int y = (int)miny; y <= (int)maxy; y++)
		for (int x = (int)minx; x <= (int)maxx; x++) {
			float px = (float)x + 0.5f, py = (float)y + 0.5f;
			float w0 = ((x1 - px) * (y2 - py) - (x2 - px) * (y1 - py)) / area;
			float w1 = ((x2 - px) * (y0 - py) - (x0 - px) * (y2 - py)) / area;
			float w2 = 1.0f - w0 - w1;
			if (w0 >= 0 && w1 >= 0 && w2 >= 0) {
				uint32_t* p = pk_at(cv, x, y);
				if (p)
					pk_blend(p, c, 1.0f);
			}
		}
}

/* ---- the character ------------------------------------------------- */

#define PK_SKIN 0xFFC68642u
#define PK_SKIN_DARK 0xFFA86E34u
#define PK_HAIR 0xFF24160Eu
#define PK_KURTA 0xFFF4EBDCu
#define PK_KURTA_SHADE 0xFFDCCFB8u
#define PK_DHOTI 0xFF2F4E86u
#define PK_DHOTI_DARK 0xFF223A66u
#define PK_GAMOSA 0xFFC8102Eu
#define PK_GAMOSA_W 0xFFFFF6EAu
#define PK_JAPI 0xFFC9963Bu
#define PK_JAPI_DARK 0xFF9C6E24u
#define PK_JAPI_RED 0xFFB0122Au
#define PK_BAG 0xFF8B5A2Bu
#define PK_SHOE 0xFF3B2618u

typedef struct {
	float phase;   /* walk cycle, 0..1 */
	int walking;   /* legs and arms swing */
	float wave;    /* > 0: waving, the arm's own clock */
	float breathe; /* idle clock */
} PkPose;

/* Pathik facing right with his feet at (cx, PK_FOOT_Y) of the sprite */
static inline void pk_draw_character(PkCanvas* cv, const PkPose* ps, int shadow) {
	const float cx = PK_SPR_W / 2.0f;
	float s = ps->walking ? pk_sin(ps->phase * 6.2831853f) : 0.0f;
	float bob = ps->walking ? -pk_fabs(s) * 2.2f : pk_sin(ps->breathe * 3.0f) * 0.8f;
	float leg = 24.0f, swing = s * 0.48f;
	float hipx = cx, hipy = 72.0f + bob;
	float shx = cx + 1.0f, shy = 50.0f + bob;

	if (shadow)
		pk_ellipse(cv, cx, PK_FOOT_Y + 1.0f, 17.0f, 4.0f, 0x46000000u);

	/* gamosa tail behind him, fluttering */
	float fl = pk_sin(ps->phase * 6.2831853f * 2.0f + 1.0f) * 3.0f + (ps->walking ? 0.0f : 2.0f);
	pk_capsule(cv, shx - 3, shy + 1, shx - 15, shy + 13 + fl, 3.2f, PK_GAMOSA);
	pk_capsule(cv, shx - 15, shy + 13 + fl, shx - 19, shy + 22 + fl * 1.4f, 2.6f, PK_GAMOSA_W);

	/* back leg and arm (darker) */
	float bfx = hipx + pk_sin(-swing) * leg, bfy = hipy + pk_cos(-swing) * leg;
	pk_capsule(cv, hipx - 1, hipy, bfx - 1, bfy - 2, 5.0f, PK_DHOTI_DARK);
	pk_ellipse(cv, bfx + 1.5f, bfy + 1.0f, 5.0f, 2.6f, PK_SHOE);
	float arm = 21.0f, aswing = -swing * 0.9f;
	pk_capsule(cv, shx - 2, shy + 2, shx - 2 + pk_sin(-aswing) * arm, shy + 2 + pk_cos(-aswing) * arm, 3.4f,
			   PK_SKIN_DARK);

	/* jhola (bag) on the far hip, strap over the chest */
	pk_capsule(cv, shx + 4, shy - 1, hipx - 8, hipy - 6, 1.4f, PK_BAG);
	pk_ellipse(cv, hipx - 9, hipy - 2, 7.0f, 8.0f, PK_BAG);
	pk_ellipse(cv, hipx - 9, hipy - 6, 6.0f, 2.0f, 0xFFA8743Bu);

	/* front leg */
	float ffx = hipx + pk_sin(swing) * leg, ffy = hipy + pk_cos(swing) * leg;
	pk_capsule(cv, hipx + 1, hipy, ffx + 1, ffy - 2, 5.2f, PK_DHOTI);
	pk_ellipse(cv, ffx + 3.0f, ffy + 1.0f, 5.4f, 2.8f, PK_SHOE);

	/* kurta: body, with a shaded back edge */
	pk_capsule(cv, cx, hipy - 4, cx + 1, shy + 4, 10.5f, PK_KURTA_SHADE);
	pk_capsule(cv, cx + 1, hipy - 4, cx + 2, shy + 4, 9.5f, PK_KURTA);
	pk_ellipse(cv, cx + 1, hipy - 1, 11.0f, 5.0f, PK_KURTA);

	/* gamosa round the neck */
	pk_ellipse(cv, shx, shy - 1, 8.5f, 3.6f, PK_GAMOSA);
	pk_ellipse(cv, shx, shy - 2.2f, 7.0f, 1.1f, PK_GAMOSA_W);

	/* front arm: swinging, or waving */
	if (ps->wave > 0) {
		float w = pk_sin(ps->wave * 12.0f) * 0.35f;
		float ex = shx + 10, ey = shy - 6;
		pk_capsule(cv, shx + 2, shy + 2, ex, ey, 3.6f, PK_SKIN);
		float hx = ex + pk_sin(w) * 12.0f, hy = ey - pk_cos(w) * 12.0f;
		pk_capsule(cv, ex, ey, hx, hy, 3.4f, PK_SKIN);
		pk_ellipse(cv, hx, hy - 1, 3.8f, 4.2f, PK_SKIN);
	} else {
		float hx = shx + 2 + pk_sin(aswing) * arm, hy = shy + 2 + pk_cos(aswing) * arm;
		pk_capsule(cv, shx + 2, shy + 2, hx, hy, 3.6f, PK_SKIN);
		pk_ellipse(cv, hx, hy + 1, 3.4f, 3.4f, PK_SKIN);
	}

	/* head */
	float hx = cx + 3, hy = 35.0f + bob;
	pk_ellipse(cv, hx, hy, 10.5f, 11.5f, PK_SKIN);
	pk_ellipse(cv, hx - 3, hy - 5, 9.5f, 6.0f, PK_HAIR);
	pk_ellipse(cv, hx - 8, hy + 1, 3.0f, 6.0f, PK_HAIR);
	pk_ellipse(cv, hx + 5.5f, hy - 0.5f, 1.4f, 1.8f, 0xFF1A1110u);	/* eye */
	pk_ellipse(cv, hx + 4.0f, hy + 5.0f, 2.6f, 1.6f, 0x50E06070u);	/* cheek */
	pk_capsule(cv, hx + 6.0f, hy + 5.0f, hx + 8.5f, hy + 4.0f, 0.7f, 0xFF7A3B26u); /* smile */
	pk_ellipse(cv, hx - 7.5f, hy + 2, 2.2f, 3.0f, PK_SKIN_DARK); /* ear */

	/* japi: the conical sun hat of Assam, broad brim, red band */
	float jy = hy - 9.0f;
	pk_ellipse(cv, hx, jy + 1, 21.0f, 5.0f, PK_JAPI_DARK);
	pk_ellipse(cv, hx, jy, 20.0f, 4.2f, PK_JAPI);
	pk_tri(cv, hx - 13, jy, hx + 13, jy, hx + 1, jy - 13, PK_JAPI);
	pk_tri(cv, hx - 13, jy, hx - 1, jy, hx + 1, jy - 13, PK_JAPI_DARK);
	pk_capsule(cv, hx - 11, jy - 2.5f, hx + 11, jy - 2.5f, 1.6f, PK_JAPI_RED);
	pk_ellipse(cv, hx + 1, jy - 13, 1.6f, 1.6f, PK_JAPI_RED);
}

/* ---- the meadow (his home, inside the app) ------------------------- */

static inline uint32_t pk_mix(uint32_t a, uint32_t b, float t) {
	t = pk_clamp01(t);
	uint32_t r = (uint32_t)(((a >> 16) & 0xFF) * (1 - t) + ((b >> 16) & 0xFF) * t);
	uint32_t g = (uint32_t)(((a >> 8) & 0xFF) * (1 - t) + ((b >> 8) & 0xFF) * t);
	uint32_t bl = (uint32_t)((a & 0xFF) * (1 - t) + (b & 0xFF) * t);
	return 0xFF000000u | (r << 16) | (g << 8) | bl;
}

/* where his feet go in a meadow of height h */
static inline int pk_ground(int h) { return h * 86 / 100; }

static inline void pk_draw_meadow(uint32_t* px, int pitch, int w, int h) {
	int horizon = h * 58 / 100, field = h * 70 / 100;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			uint32_t c;
			float fx = (float)x;
			float hill1 = (float)horizon + 9.0f * pk_sin(fx * 0.021f) + 5.0f * pk_sin(fx * 0.057f + 1.3f);
			float hill2 = (float)horizon + 18.0f + 7.0f * pk_sin(fx * 0.033f + 2.0f);
			int path_top = pk_ground(h) - 10, path_bot = pk_ground(h) + 8;
			if (y < hill1)
				c = pk_mix(0xFF8CC8EEu, 0xFFE3F3FAu, (float)y / (float)horizon);
			else if (y < hill2)
				c = pk_mix(0xFF8FBF6Eu, 0xFF7BAF5Cu, (y - hill1) / 30.0f);
			else if (y < field)
				c = 0xFF6AA650u;
			else if (y >= path_top && y < path_bot)
				c = pk_mix(0xFFD8B985u, 0xFFC6A16Au, (float)(y - path_top) / (float)(path_bot - path_top));
			else
				c = pk_mix(0xFF5E9C48u, 0xFF4E8A3Cu, (float)(y - field) / (float)(h - field));
			/* tea bushes, rows on the far field */
			if (y >= hill2 && y < field && ((x + (y / 6) * 7) % 22) < 12 && (y % 6) < 4)
				c = pk_mix(c, 0xFF3F7E35u, 0.55f);
			px[y * pitch + x] = c;
		}
	}
	PkCanvas cv = {px, pitch, w, h, 0, 0, 0};
	/* sun */
	pk_ellipse(&cv, w * 0.82f, h * 0.17f, 26.0f, 26.0f, 0x40FFE89Au);
	pk_ellipse(&cv, w * 0.82f, h * 0.17f, 16.0f, 16.0f, 0xFFFFD75Eu);
	/* chang ghar: a house on bamboo stilts, thatched roof */
	float bx = 46.0f, by = (float)pk_ground(h) - 4.0f;
	for (int i = 0; i < 4; i++)
		pk_capsule(&cv, bx + i * 16.0f, by, bx + i * 16.0f, by - 26.0f, 2.0f, 0xFF8A6A3Au);
	pk_capsule(&cv, bx - 4, by - 26.0f, bx + 52, by - 26.0f, 2.5f, 0xFF7A5A2Au);
	for (int i = 0; i < 9; i++)
		pk_capsule(&cv, bx + i * 6.0f, by - 28.0f, bx + i * 6.0f, by - 54.0f, 2.9f, i % 2 ? 0xFFD9B26Fu : 0xFFCFA562u);
	pk_tri(&cv, bx - 12, by - 52.0f, bx + 64, by - 52.0f, bx + 26, by - 84.0f, 0xFF8A6B3Au);
	pk_tri(&cv, bx - 6, by - 55.0f, bx + 58, by - 55.0f, bx + 26, by - 80.0f, 0xFFA98549u);
	pk_capsule(&cv, bx + 20, by - 30.0f, bx + 20, by - 46.0f, 4.5f, 0xFF4A3420u); /* door */
	/* banana plant on the right */
	float tx = (float)w - 54.0f, ty = (float)pk_ground(h) - 6.0f;
	pk_capsule(&cv, tx, ty, tx + 2, ty - 46, 4.5f, 0xFF7C8F3Cu);
	pk_capsule(&cv, tx + 2, ty - 44, tx - 26, ty - 58, 7.0f, 0xFF5FA03Eu);
	pk_capsule(&cv, tx + 2, ty - 46, tx + 28, ty - 62, 7.0f, 0xFF4F9234u);
	pk_capsule(&cv, tx + 2, ty - 46, tx - 4, ty - 74, 6.0f, 0xFF66AA44u);
	pk_capsule(&cv, tx + 2, ty - 44, tx + 22, ty - 40, 5.5f, 0xFF5A9A3Au);
}

#endif
