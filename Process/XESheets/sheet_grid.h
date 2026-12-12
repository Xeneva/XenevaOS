/**
 * @file sheet_grid.h
 * @brief Virtualized interactive spreadsheet grid widget for XESheets
 */

#ifndef __SHEET_GRID_H__
#define __SHEET_GRID_H__

#include <chitralekha.h>
#include <widgets/window.h>
#include "sheet_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Extended AT scancodes forwarded by virtio-keyboard in XenevaOS */
#define SHEET_KEY_UP_EXT     0xE048
#define SHEET_KEY_DOWN_EXT   0xE050
#define SHEET_KEY_LEFT_EXT   0xE04B
#define SHEET_KEY_RIGHT_EXT  0xE04D
#define SHEET_KEY_HOME_EXT   0xE047
#define SHEET_KEY_END_EXT    0xE04F
#define SHEET_KEY_PGUP_EXT   0xE049
#define SHEET_KEY_PGDN_EXT   0xE051
#define SHEET_KEY_DEL_EXT    0xE053

/* Standard make scancodes */
#define SHEET_KEY_ENTER_STD  0x1C
#define SHEET_KEY_TAB_STD    0x0F
#define SHEET_KEY_ESC_STD    0x01
#define SHEET_KEY_BS_STD     0x0E

typedef struct _SheetGridWidget {
    ChWidget base;
    SheetWorkbook* workbook;
    ChFont* font;

    /* Range selection */
    int activeCol;
    int activeRow;
    int anchorCol;
    int anchorRow;
    SheetRange selRange;
    bool isRangeSelecting;

    /* Column / Row drag resizing */
    bool isResizingCol;
    int resizingColIdx;
    int resizeStartX;
    int resizeStartW;
    bool isResizingRow;
    int resizingRowIdx;
    int resizeStartY;
    int resizeStartH;

    /* Interactive Fill Handle drag */
    bool isFillDragging;
    int fillEndCol;
    int fillEndRow;

    /* Column divider double-click auto-fit */
    size_t lastDivClickTick;
    int lastDivCol;

    /* Right-click callback (for context menu in Phase 5) */
    void (*OnRightClick)(struct _SheetGridWidget* grid, ChWindow* win, int screenX, int screenY);
    /* Formula pointing callback (inserts clicked cell/range into formula) */
    bool (*OnFormulaPoint)(struct _SheetGridWidget* grid, ChWindow* win, int startCol, int startRow, int endCol, int endRow);
    /* Pre-mouse filter (returns true if an overlay menu/popup owns this coordinate) */
    bool (*OnPreMouse)(struct _SheetGridWidget* grid, ChWindow* win, int screenX, int screenY);
    /* Header right-click callback (isCol=true for col header, false for row header) */
    void (*OnHeaderRightClick)(struct _SheetGridWidget* grid, ChWindow* win, bool isCol, int index, int screenX, int screenY);
    /* Data validation dropdown click callback */
    bool (*OnValidationClick)(struct _SheetGridWidget* grid, ChWindow* win, int col, int row);
    /* Active formula expression query (for color-coded range highlights while editing) */
    const char* (*OnGetFormulaExpr)(struct _SheetGridWidget* grid);

    /* Viewport scroll */
    int scrollCol;
    int scrollRow;

    /* View & Auditing toggles */
    bool showFormulas;
    bool tracePrecedents;

    /* In-cell editing */
    bool isEditing;
    char editBuffer[SHEET_CELL_TEXT_LEN];
    int editCursor;

    /* Callback when selection or edit state changes (syncs with Formula Bar & Status Bar) */
    void (*OnSelectionChanged)(struct _SheetGridWidget* grid, ChWindow* win);
    void (*OnCellEdited)(struct _SheetGridWidget* grid, ChWindow* win, int col, int row, const char* text);
} SheetGridWidget;

/* Create and initialize virtualized grid widget */
SheetGridWidget* SheetGridCreate(int x, int y, int w, int h, SheetWorkbook* wb, ChFont* font);

/* Commit currently editing cell */
void SheetGridCommitEdit(SheetGridWidget* grid, ChWindow* win);

/* Cancel currently editing cell */
void SheetGridCancelEdit(SheetGridWidget* grid, ChWindow* win);

/* Start editing currently active cell with initial text (or NULL to keep current text) */
void SheetGridStartEdit(SheetGridWidget* grid, ChWindow* win, const char* initialText);

/* Handle key event dispatched to the grid widget */
bool SheetGridHandleKey(SheetGridWidget* grid, ChWindow* win, int keycode, char ascii);

/* Ensure active cell is within visible viewport, scrolling if necessary */
void SheetGridScrollToActive(SheetGridWidget* grid);

/* Repaint grid widget onto canvas and update window surface */
void SheetGridRepaint(SheetGridWidget* grid, ChWindow* win);

/* Get window-relative bounding rect of the active cell */
void SheetGridGetActiveCellRect(SheetGridWidget* grid, int* outX, int* outY, int* outW, int* outH);

/* Ultra-fast 60 FPS in-cell editing repaint: repaints only active cell dirty rect */
void SheetGridRepaintActiveCell(SheetGridWidget* grid, ChWindow* win);

/* Repaint only a single cell (and optional active border), used for fast localized navigation */
void SheetGridRepaintCell(SheetGridWidget* grid, ChWindow* win, int col, int row);

/* Scroll grid viewport by delta cols/rows (returns true if scroll changed) */
bool SheetGridScrollBy(SheetGridWidget* grid, ChWindow* win, int dCol, int dRow, bool repaint);

/* Copy, Cut, Paste operations on active selection */
void SheetGridCopySelection(SheetGridWidget* grid);
void SheetGridCutSelection(SheetGridWidget* grid, ChWindow* win);
void SheetGridPasteSelection(SheetGridWidget* grid, ChWindow* win, bool valuesOnly);
void SheetGridAutoFitCol(SheetGridWidget* grid, int col);

/* Safe window update helper ensuring compositor dirty flags are preserved */
static inline void SheetWindowUpdate(ChWindow* win, int x, int y, int w, int h, bool updateEntire) {
    if (updateEntire) {
        ChWindowUpdate(win, x, y, w, h, true, true);
    } else {
        ChWindowUpdate(win, x, y, w, h, false, true);
    }
}

#ifdef __cplusplus
}
#endif

#endif /* __SHEET_GRID_H__ */
