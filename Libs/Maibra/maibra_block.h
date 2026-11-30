/**
 * maibra_block.h -- the MaibraCapsule <-> element block ABI
 * (Docs/Development/Maibra.md §5).
 *
 * An element block is a small PE DLL with no imports. Its entry point is
 * MaibraCodePointer: the host (the MaibraCapsule inside every Maibra app) calls
 * it once with a table of host services and gets back the block's standard
 * callbacks. Everything the block does to the outside world goes through the
 * host table, so the same bytes run inside any app that receives them.
 *
 * Build a block freestanding: no CRT, no imports, entry MaibraCodePointer.
 * The tables are append-only; read `size` before using a later entry.
 */
#ifndef __MAIBRA_BLOCK_H__
#define __MAIBRA_BLOCK_H__

#include <stdint.h>
#include <stddef.h>

#define MAIBRA_ABI_VERSION 1

typedef struct _MaibraInst_ MaibraInst;     /* one placed widget, opaque */
typedef struct _MaibraCanvas_ MaibraCanvas; /* element-local surface, opaque */

typedef struct {
	uint32_t abi;            /* MAIBRA_ABI_VERSION the block was built against */
	uint32_t size;           /* sizeof(MaibraElement) at build time            */
	const char* name;        /* e.g. "calc.equals"                             */
	uint32_t version;

	int      (*MaibraAttach)(MaibraInst* inst, const void* state, uint32_t len);
	uint32_t (*MaibraSave)(MaibraInst* inst, void* buf, uint32_t cap);
	void     (*MaibraDetach)(MaibraInst* inst);

	void (*MaibraActionHandle)(MaibraInst* inst);
	void (*MaibraMouseEvent)(MaibraInst* inst, int x, int y, int button);
	void (*MaibraTouchEvent)(MaibraInst* inst, int x, int y, int phase);
	void (*MaibraPaint)(MaibraInst* inst, MaibraCanvas* cv);   /* NULL: standard painter */

	void (*MaibraFrame)(MaibraInst* inst, uint32_t dt_ms);     /* moving graphics: called on the
	                                                              host's frame clock (~50 ms) */

	/* appended later: a block built before it has a smaller size and is
	 * read as flags 0 (MAIBRA_EL_SIZE_V1 is the size without it) */
	uint32_t flags;                                            /* MAIBRA_EL_* */
} MaibraElement;

#define MAIBRA_EL_SIZE_V1 ((uint32_t)__builtin_offsetof(MaibraElement, flags))

/* the element can live on the desktop: the compositor hosts it when it is
 * dropped outside any window, or when it arrives from another device */
#define MAIBRA_EL_DESKTOP 0x1

typedef struct {
	uint32_t size;
	void* (*malloc)(size_t n);              /* tracked per block, freed on unload */
	void  (*free)(void* p);
	void* (*memcpy)(void* d, const void* s, size_t n);
	void* (*memset)(void* d, int c, size_t n);
	size_t (*strlen)(const char* s);
	uint64_t (*time_ms)(void);
} MaibraXeServices;

typedef struct {
	uint32_t size;
	void (*fill_rect)(MaibraCanvas* cv, int x, int y, int w, int h, uint32_t argb);
	void (*draw_text)(MaibraCanvas* cv, int x, int y, const char* s, uint32_t argb);
	int  (*text_width)(MaibraCanvas* cv, const char* s);
} MaibraChServices;

typedef struct {
	uint32_t abi;
	uint32_t size;
	const MaibraXeServices* xe;
	const MaibraChServices* ch;
	void  (*repaint)(MaibraInst* inst);
	void  (*set_user)(MaibraInst* inst, void* data);
	void* (*get_user)(MaibraInst* inst);
	void  (*get_size)(MaibraInst* inst, int* w, int* h);
	int   (*get_text)(MaibraInst* inst, char* buf, uint32_t cap);   /* widget label */
	void  (*set_text)(MaibraInst* inst, const char* s);
	/* the host app's document, if it offers one (ChMaibraSetTextHost):
	 * the line the user is on, and text inserted at the cursor */
	int   (*host_line)(MaibraInst* inst, char* buf, uint32_t cap);
	int   (*host_insert)(MaibraInst* inst, const char* s);
	void  (*log)(const char* s);
	/* copy a rectangle of the block's own pixels (ARGB, pitch in pixels,
	 * element-local x, y) onto the widget and update the window there.
	 * An animated element renders into its own surface and presents what
	 * changed from MaibraFrame or MaibraPaint. */
	void  (*present)(MaibraInst* inst, const uint32_t* px, int pitch, int x, int y, int w, int h);

	/* appended later (check host->size >= MAIBRA_HOST_SIZE_V2) */
	/* 1 when the compositor hosts the element on the desktop: no window,
	 * transparent pixels (alpha) show the screen behind */
	int   (*on_desktop)(MaibraInst* inst);
	/* desktop only: move the element dx pixels along the ground; returns
	 * how far it actually went (0 at the screen's edge) */
	int   (*walk)(MaibraInst* inst, int dx);
} MaibraHost;

#define MAIBRA_HOST_SIZE_V2 ((uint32_t)sizeof(MaibraHost))

/* the block's entry point (PE AddressOfEntryPoint) */
typedef const MaibraElement* (*MaibraCodePointerFn)(const MaibraHost* host);

#endif
