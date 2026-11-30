/*
 * maibradrag.h -- DeodhaiXR as the Maibra compositor: carries a dragged
 * widget across windows and drops it (maibradrag.cpp).
 */
#ifndef __DEODHAI_MAIBRA_DRAG_H__
#define __DEODHAI_MAIBRA_DRAG_H__

#include <stdint.h>
#include <chitralekha.h>
#include "cursor.h"

/* register as the compositor on /dev/maibra */
extern void DeodhaiMaibraInit();
/* take DRAG_BEGIN / DRAG_CANCEL from the kernel; once per frame */
extern void DeodhaiMaibraPoll(Cursor* cur);
/* the pointer during a drag; true = consumed (apps must not see it) */
extern bool DeodhaiMaibraMouse(int x, int y, int button);
extern bool DeodhaiMaibraDragging();
/* compose: undraw before windows are composed, draw before the cursor */
extern void DeodhaiMaibraUndraw(ChCanvas* canv);
extern void DeodhaiMaibraDraw(ChCanvas* canv, Cursor* cur);

#endif
