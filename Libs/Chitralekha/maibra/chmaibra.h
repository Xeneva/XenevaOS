/**
 * chmaibra.h -- Maibra inside Chitralekha: the MaibraCapsule
 * (Docs/Development/Maibra.md).
 *
 * Every Chitralekha app opens /dev/maibra in ChitralekhaStartApp and can then
 * send widgets. An app that wants to receive them:
 *
 *   ChMaibraAcceptDrops(mainWin);                 after the window exists
 *   ... in its postbox loop, before its own switch:
 *   if (ChMaibraHandleEvent(mainWin, &e)) { memset(&e, 0, sizeof(e)); }
 *
 * An app that offers a widget:
 *
 *   ChMaibraMakeTransferable((ChWidget*)button, "/calceq.mbk");
 *
 * Press on the widget and drag it (8 px after 200 ms) to start a transfer;
 * the compositor carries it and drops it on the window under the pointer.
 */
#ifndef __CH_MAIBRA_H__
#define __CH_MAIBRA_H__

#include <stdint.h>
#include <aumaibra.h>
#include <sys/_keipcpostbox.h>
#include "../widgets/window.h"

/* PostEvent::type of the MaibraCapsule's frame clock: the capsule's tick
 * thread posts it to the app's own postbox, ChMaibraHandleEvent takes it */
#define CH_MAIBRA_TICK_EVENT 191

#ifdef __cplusplus
XE_EXTERN {
#endif

	/* the line the user is on, and text inserted at the cursor: lets a
	 * received element work on the receiving app's document */
	typedef int (*ChMaibraLineFn)(char* buf, uint32_t cap);
	typedef int (*ChMaibraInsertFn)(const char* text);

	/* called by ChitralekhaStartApp: registers this app as a Maibra source */
	XE_LIB void ChMaibraStart(ChitralekhaApp * app);

	/* take widgets dropped on this window */
	XE_LIB void ChMaibraAcceptDrops(ChWindow * win);

	/* widget can be dragged out; block_path is its element block (.mbk) */
	XE_LIB int ChMaibraMakeTransferable(ChWidget * widget, const char* block_path);

	/* the state a source puts in the parcel when it is dragged out (bytes
	 * written to buf, at most cap); the block gets them in MaibraAttach */
	typedef uint32_t (*ChMaibraStateFn)(ChWidget* widget, void* buf, uint32_t cap);

	/* an area the app draws itself (an animation, a canvas) can be dragged
	 * out as an element of elem_w x elem_h that its block draws in the
	 * receiver; it lands where it is dropped */
	XE_LIB int ChMaibraMakeSurfaceTransferable(ChWidget * widget, const char* block_path, int elem_w, int elem_h,
											   ChMaibraStateFn state);

	/* handles MBR_POSTBOX_EVENT (offers, results); true if the event was one */
	XE_LIB bool ChMaibraHandleEvent(ChWindow * win, PostEvent * e);

	/* from ChWindowHandleMouse: drag start, and received widgets get the
	 * pointer before the widgets they lie on. true = consumed */
	XE_LIB bool ChMaibraMouse(ChWindow * win, int x, int y, int button);

	/* repaint received widgets (after the app repainted what lies under them) */
	XE_LIB void ChMaibraPaintWidgets(ChWindow * win);

	XE_LIB void ChMaibraSetTextHost(ChMaibraLineFn line, ChMaibraInsertFn insert);

	/* host an element from a block file as if it had been dropped here: the
	 * app's own element that can be dragged out (as a move) and come back */
	XE_LIB int ChMaibraPlaceElement(ChWindow * win, const char* block_path, int x, int y, int w, int h);

	/* where the element named el_name (MaibraElement.name) lands when it is
	 * dropped anywhere on win: its home in the window */
	XE_LIB void ChMaibraSetHome(ChWindow * win, const char* el_name, int x, int y, int w, int h);

	/* how many elements named el_name live in win now */
	XE_LIB int ChMaibraHasElement(ChWindow * win, const char* el_name);

#ifdef __cplusplus
}
#endif

#endif
