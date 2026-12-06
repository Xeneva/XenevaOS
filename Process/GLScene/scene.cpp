/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

/*
 * The scene, see scene.h. Every mesh is one vertex buffer (position,
 * normal, texture coordinate interleaved) and one index buffer, drawn
 * with glDrawElements; colours come from glColor through
 * GL_COLOR_MATERIAL, shine from glMaterial.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../../Libs/GLES/xegl.h"
#include "scene.h"

#define PI 3.14159265358979f

typedef struct {
	float p[3], n[3], t[2];
} Vtx;

typedef struct {
	GLuint vbo, ibo;
	int indices;
} Mesh;

/* a mesh being built */
typedef struct {
	Vtx* v;
	uint16_t* i;
	int nv, ni, cv, ci;
} Builder;

static Mesh knot, sphere, cube, floor_mesh;
static GLuint checker;
static int tris;
static float aspect = 1.0f;

static void b_vertex(Builder* b, float x, float y, float z, float nx, float ny, float nz, float u,
					 float v) {
	if (b->nv == b->cv) {
		b->cv = b->cv ? b->cv * 2 : 256;
		b->v = (Vtx*)realloc(b->v, (unsigned int)(b->cv * sizeof(Vtx)));
	}
	Vtx* t = &b->v[b->nv++];
	t->p[0] = x, t->p[1] = y, t->p[2] = z;
	t->n[0] = nx, t->n[1] = ny, t->n[2] = nz;
	t->t[0] = u, t->t[1] = v;
}

static void b_tri(Builder* b, int a, int c, int d) {
	if (b->ni + 3 > b->ci) {
		b->ci = b->ci ? b->ci * 2 : 768;
		b->i = (uint16_t*)realloc(b->i, (unsigned int)(b->ci * sizeof(uint16_t)));
	}
	b->i[b->ni++] = (uint16_t)a;
	b->i[b->ni++] = (uint16_t)c;
	b->i[b->ni++] = (uint16_t)d;
}

/* a (rows + 1) x (cols + 1) vertex grid as triangles; 'flip' turns the
 * winding round so they are counterclockwise seen from the side the
 * normals point to */
static void b_grid(Builder* b, int base, int rows, int cols, bool flip) {
	for (int r = 0; r < rows; r++)
		for (int c = 0; c < cols; c++) {
			int i0 = base + r * (cols + 1) + c, i1 = i0 + 1;
			int i2 = i0 + cols + 1, i3 = i2 + 1;
			if (flip) {
				b_tri(b, i0, i1, i2);
				b_tri(b, i1, i3, i2);
			} else {
				b_tri(b, i0, i2, i1);
				b_tri(b, i1, i2, i3);
			}
		}
}

static Mesh b_upload(Builder* b) {
	Mesh m;
	glGenBuffers(1, &m.vbo);
	glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
	glBufferData(GL_ARRAY_BUFFER, b->nv * (GLsizeiptr)sizeof(Vtx), b->v, GL_STATIC_DRAW);
	glGenBuffers(1, &m.ibo);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m.ibo);
	glBufferData(GL_ELEMENT_ARRAY_BUFFER, b->ni * (GLsizeiptr)sizeof(uint16_t), b->i,
				 GL_STATIC_DRAW);
	m.indices = b->ni;
	free(b->v);
	free(b->i);
	memset(b, 0, sizeof(*b));
	return m;
}

static void norm3(float* v) {
	float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	if (l > 0.0f)
		v[0] /= l, v[1] /= l, v[2] /= l;
}

static void cross3(const float* a, const float* b, float* o) {
	o[0] = a[1] * b[2] - a[2] * b[1];
	o[1] = a[2] * b[0] - a[0] * b[2];
	o[2] = a[0] * b[1] - a[1] * b[0];
}

/* the (2, 3) torus knot's centre line */
static void knot_point(float t, float* o) {
	float r = 2.0f + cosf(3.0f * t);
	o[0] = r * cosf(2.0f * t) * 0.55f;
	o[1] = r * sinf(2.0f * t) * 0.55f;
	o[2] = -sinf(3.0f * t) * 0.55f;
}

static Mesh make_knot(int segs, int sides, float radius) {
	Builder b;
	memset(&b, 0, sizeof(b));
	for (int s = 0; s <= segs; s++) {
		float t = 2.0f * PI * (float)s / (float)segs;
		float c[3], n1[3], T[3];
		knot_point(t, c);
		knot_point(t + 0.001f, n1);
		T[0] = n1[0] - c[0], T[1] = n1[1] - c[1], T[2] = n1[2] - c[2];
		norm3(T);
		/* a frame around the tangent: from the centre line away from the
		 * knot's axis */
		float N[3], B[3];
		cross3(T, c, B);
		norm3(B);
		cross3(B, T, N);
		norm3(N);
		for (int k = 0; k <= sides; k++) {
			float a = 2.0f * PI * (float)k / (float)sides;
			float ca = cosf(a), sa = sinf(a);
			float n[3] = {ca * N[0] + sa * B[0], ca * N[1] + sa * B[1], ca * N[2] + sa * B[2]};
			b_vertex(&b, c[0] + radius * n[0], c[1] + radius * n[1], c[2] + radius * n[2], n[0],
					 n[1], n[2], (float)s / segs * 8.0f, (float)k / sides);
		}
	}
	/* around the tube runs from N to B, along it T: (B x T = N) outward */
	b_grid(&b, 0, segs, sides, true);
	return b_upload(&b);
}

static Mesh make_sphere(int slices, int stacks) {
	Builder b;
	memset(&b, 0, sizeof(b));
	for (int st = 0; st <= stacks; st++) {
		float phi = PI * (float)st / (float)stacks;
		for (int sl = 0; sl <= slices; sl++) {
			float th = 2.0f * PI * (float)sl / (float)slices;
			float x = sinf(phi) * cosf(th), y = cosf(phi), z = -sinf(phi) * sinf(th);
			b_vertex(&b, x, y, z, x, y, z, (float)sl / slices, (float)st / stacks);
		}
	}
	b_grid(&b, 0, stacks, slices, false);
	return b_upload(&b);
}

static Mesh make_cube() {
	Builder b;
	memset(&b, 0, sizeof(b));
	/* each face: normal, and two edge directions whose cross is the normal */
	static const float f[6][9] = {
		{0, 0, 1, 1, 0, 0, 0, 1, 0},  {0, 0, -1, -1, 0, 0, 0, 1, 0}, {1, 0, 0, 0, 0, -1, 0, 1, 0},
		{-1, 0, 0, 0, 0, 1, 0, 1, 0}, {0, 1, 0, 1, 0, 0, 0, 0, -1},  {0, -1, 0, 1, 0, 0, 0, 0, 1},
	};
	for (int i = 0; i < 6; i++) {
		const float* n = f[i];
		const float* u = f[i] + 3;
		const float* v = f[i] + 6;
		int base = b.nv;
		for (int k = 0; k < 4; k++) {
			float su = (k == 1 || k == 2) ? 1.0f : -1.0f;
			float sv = (k >= 2) ? 1.0f : -1.0f;
			b_vertex(&b, n[0] + su * u[0] + sv * v[0], n[1] + su * u[1] + sv * v[1],
					 n[2] + su * u[2] + sv * v[2], n[0], n[1], n[2], su * 0.5f + 0.5f,
					 sv * 0.5f + 0.5f);
		}
		b_tri(&b, base, base + 1, base + 2);
		b_tri(&b, base, base + 2, base + 3);
	}
	return b_upload(&b);
}

static Mesh make_floor(int cells, float size) {
	Builder b;
	memset(&b, 0, sizeof(b));
	for (int r = 0; r <= cells; r++)
		for (int c = 0; c <= cells; c++) {
			float x = -size + 2.0f * size * (float)c / cells;
			float z = size - 2.0f * size * (float)r / cells;
			b_vertex(&b, x, 0.0f, z, 0, 1, 0, x * 0.25f, z * 0.25f);
		}
	b_grid(&b, 0, cells, cells, true);
	return b_upload(&b);
}

static void make_checker() {
	static uint8_t px[64 * 64 * 4];
	for (int y = 0; y < 64; y++)
		for (int x = 0; x < 64; x++) {
			bool dark = ((x / 32) ^ (y / 32)) & 1;
			/* a little grain so the tiles are not flat colour */
			int grain = ((x * 7 + y * 13) % 9) - 4;
			int v = (dark ? 70 : 200) + grain;
			uint8_t* p = &px[(y * 64 + x) * 4];
			p[0] = (uint8_t)v;
			p[1] = (uint8_t)(v * 0.95f);
			p[2] = (uint8_t)(v * 0.85f);
			p[3] = 255;
		}
	glGenTextures(1, &checker);
	glBindTexture(GL_TEXTURE_2D, checker);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
	glBindTexture(GL_TEXTURE_2D, 0);
}

static void draw(const Mesh* m) {
	glBindBuffer(GL_ARRAY_BUFFER, m->vbo);
	glVertexPointer(3, GL_FLOAT, sizeof(Vtx), (const void*)offsetof(Vtx, p));
	glNormalPointer(GL_FLOAT, sizeof(Vtx), (const void*)offsetof(Vtx, n));
	glTexCoordPointer(2, GL_FLOAT, sizeof(Vtx), (const void*)offsetof(Vtx, t));
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, m->ibo);
	glDrawElements(GL_TRIANGLES, m->indices, GL_UNSIGNED_SHORT, 0);
	tris += m->indices / 3;
}

static void shine(float s, float r, float g, float b) {
	GLfloat spec[4] = {r, g, b, 1.0f};
	glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, spec);
	glMaterialf(GL_FRONT_AND_BACK, GL_SHININESS, s);
}

static void glow(float r, float g, float b) {
	GLfloat e[4] = {r, g, b, 1.0f};
	glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, e);
}

static const float sky[4] = {0.55f, 0.68f, 0.85f, 1.0f};

bool SceneInit() {
	knot = make_knot(160, 14, 0.32f);
	sphere = make_sphere(18, 12);
	cube = make_cube();
	floor_mesh = make_floor(16, 24.0f);
	make_checker();
	if (glGetError() != GL_NO_ERROR)
		return false;

	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_LEQUAL);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	glShadeModel(GL_SMOOTH);
	glEnable(GL_LIGHTING);
	glEnable(GL_NORMALIZE);
	glEnable(GL_COLOR_MATERIAL);
	glEnable(GL_LIGHT0);
	glEnable(GL_LIGHT1);
	GLfloat amb[4] = {0.25f, 0.25f, 0.3f, 1.0f};
	glLightModelfv(GL_LIGHT_MODEL_AMBIENT, amb);
	GLfloat sun[4] = {1.0f, 0.95f, 0.85f, 1.0f};
	glLightfv(GL_LIGHT0, GL_DIFFUSE, sun);
	glLightfv(GL_LIGHT0, GL_SPECULAR, sun);
	GLfloat lamp[4] = {0.35f, 0.65f, 1.0f, 1.0f};
	glLightfv(GL_LIGHT1, GL_DIFFUSE, lamp);
	glLightfv(GL_LIGHT1, GL_SPECULAR, lamp);
	glLightf(GL_LIGHT1, GL_LINEAR_ATTENUATION, 0.12f);
	glLightf(GL_LIGHT1, GL_QUADRATIC_ATTENUATION, 0.02f);

	glEnable(GL_FOG);
	glFogf(GL_FOG_MODE, (GLfloat)GL_LINEAR);
	glFogf(GL_FOG_START, 14.0f);
	glFogf(GL_FOG_END, 38.0f);
	glFogfv(GL_FOG_COLOR, sky);
	glClearColor(sky[0], sky[1], sky[2], 1.0f);

	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_NORMAL_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	return glGetError() == GL_NO_ERROR;
}

void SceneResize(int w, int h) {
	glViewport(0, 0, w, h);
	aspect = h > 0 ? (float)w / (float)h : 1.0f;
}

int SceneTriangles() {
	return tris;
}

void SceneDraw(float t) {
	tris = 0;
	glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	xeglPerspective(55.0f, aspect, 0.3f, 60.0f);

	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	float ca = t * 0.25f;
	float camr = 8.6f + 1.0f * sinf(t * 0.17f);
	xeglLookAt(camr * cosf(ca), 3.2f + 1.2f * sinf(t * 0.31f), camr * sinf(ca), 0.0f, 1.6f, 0.0f,
			   0.0f, 1.0f, 0.0f);

	/* lights in world coordinates: given under the camera transform */
	GLfloat sun_dir[4] = {0.45f, 1.0f, 0.35f, 0.0f};
	glLightfv(GL_LIGHT0, GL_POSITION, sun_dir);
	float la = t * 1.1f;
	GLfloat lamp_pos[4] = {3.0f * cosf(la), 2.2f + 0.6f * sinf(t * 2.0f), 3.0f * sinf(la), 1.0f};
	glLightfv(GL_LIGHT1, GL_POSITION, lamp_pos);

	/* the courtyard floor: textured, no shine */
	glEnable(GL_TEXTURE_2D);
	glBindTexture(GL_TEXTURE_2D, checker);
	shine(0.0f, 0, 0, 0);
	glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
	draw(&floor_mesh);
	glDisable(GL_TEXTURE_2D);

	/* a ring of pillars */
	shine(8.0f, 0.15f, 0.15f, 0.15f);
	for (int i = 0; i < 8; i++) {
		float a = 2.0f * PI * (float)i / 8.0f + PI / 8.0f;
		glPushMatrix();
		glTranslatef(13.5f * cosf(a), 2.0f, 13.5f * sinf(a));
		glPushMatrix();
		glScalef(0.45f, 2.0f, 0.45f);
		glColor4f(0.78f, 0.74f, 0.68f, 1.0f);
		draw(&cube);
		glPopMatrix();
		glTranslatef(0.0f, 2.15f, 0.0f);
		glScalef(0.7f, 0.15f, 0.7f);
		glColor4f(0.62f, 0.58f, 0.52f, 1.0f);
		draw(&cube);
		glPopMatrix();
	}

	/* the golden knot */
	glPushMatrix();
	glTranslatef(0.0f, 2.0f + 0.25f * sinf(t * 1.3f), 0.0f);
	glRotatef(t * 40.0f, 0.0f, 1.0f, 0.0f);
	glRotatef(t * 23.0f, 1.0f, 0.0f, 0.0f);
	shine(48.0f, 1.0f, 0.9f, 0.65f);
	glColor4f(0.95f, 0.68f, 0.22f, 1.0f);
	draw(&knot);
	glPopMatrix();

	/* spheres orbiting it */
	static const float colors[3][3] = {{0.85f, 0.2f, 0.25f}, {0.2f, 0.75f, 0.4f},
									   {0.3f, 0.4f, 0.95f}};
	shine(64.0f, 0.9f, 0.9f, 0.9f);
	for (int i = 0; i < 3; i++) {
		float a = t * 0.8f + 2.0f * PI * (float)i / 3.0f;
		glPushMatrix();
		glTranslatef(4.6f * cosf(a), 1.0f + 0.5f * sinf(t * 1.7f + (float)i), 4.6f * sinf(a));
		glScalef(0.6f, 0.6f, 0.6f);
		glColor4f(colors[i][0], colors[i][1], colors[i][2], 1.0f);
		draw(&sphere);
		glPopMatrix();
	}

	/* the lamp itself: glowing, unaffected by its own light */
	glPushMatrix();
	glTranslatef(lamp_pos[0], lamp_pos[1], lamp_pos[2]);
	glScalef(0.18f, 0.18f, 0.18f);
	glow(0.4f, 0.7f, 1.0f);
	glColor4f(0.2f, 0.3f, 0.4f, 1.0f);
	draw(&sphere);
	glow(0.0f, 0.0f, 0.0f);
	glPopMatrix();
}
