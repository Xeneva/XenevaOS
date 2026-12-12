/**
 * @file sheet_ui.h
 * @brief User interface shell, Action Ribbon, Formula Bar, Tab Strip, and Status Bar for XESheets
 */

#ifndef __SHEET_UI_H__
#define __SHEET_UI_H__

#include <chitralekha.h>
#include <widgets/window.h>
#include <widgets/button.h>
#include "sheet_types.h"
#include "sheet_grid.h"

#ifdef __cplusplus
extern "C" {
#endif

enum RibbonIconId {
    ICON_TEXT_LABEL = 0,
    ICON_UNDO,
    ICON_REDO,
    ICON_PAINT,
    ICON_NUM123,
    ICON_FONT_DEC,
    ICON_FONT_SIZE,
    ICON_FONT_INC,
    ICON_BOLD,
    ICON_ITALIC,
    ICON_UNDERLINE,
    ICON_WRAP,
    ICON_DEC_DEC,
    ICON_DEC_INC,
    ICON_TXT_COLOR,
    ICON_FILL_COLOR,
    ICON_BORDERS,
    ICON_MERGE,
    ICON_ALIGN,
    ICON_SORT,
    ICON_FILTER,
    ICON_COND,
    ICON_VIEW,
    ICON_CLEAR
};

typedef struct _SheetRibbonBtn {
    ChWidget base;
    const char* label;
    const char* tooltip;
    uint8_t iconId;
    void (*action)(void);
    bool prevHover;
} SheetRibbonBtn;

typedef struct _SheetUI {
    ChWindow* window;
    ChFont* font;
    SheetWorkbook workbook;
    SheetGridWidget* grid;

    /* Ribbon bar & buttons */
    ChWidget ribbonBar;
    SheetRibbonBtn* buttons[24];
    int buttonCount;

    /* Formula Bar */
    ChWidget formulaBar;
    char formulaText[SHEET_CELL_TEXT_LEN];
    bool formulaFocused;
    int formulaCursor;

    /* Tab Strip */
    ChWidget tabStrip;
    bool tabRenaming;
    int renamingTabIdx;
    char renameBuffer[SHEET_TAB_NAME_LEN];
    int renameCursor;
    size_t lastTabClickTick;
    int lastClickedTab;

    /* Status Bar */
    ChWidget statusBar;
    char statusMsg[64];
    SheetStats activeStats;

    /* In-app Prompt (0=none, 1=Open, 2=SaveAs, 3=Find, 4=ReplaceFind, 5=ReplaceWith, 6=Filter) */
    int filePromptMode;
    char filePromptBuf[SHEET_PATH_MAX];
    int filePromptCursor;

    /* Name Box editing */
    bool nameBoxFocused;
    char nameBoxBuf[32];
    int nameBoxCursor;

    /* Format Painter */
    bool fmtPainterActive;
    uint16_t fmtPainterFormat;
    uint8_t fmtPainterNumFmt;
    uint8_t fmtPainterBorders;
    uint8_t fmtPainterFontSize;
    uint32_t fmtPainterBg;
    uint32_t fmtPainterFg;
    uint32_t fmtPainterBdrCol;
    char fontSizeLabel[8];

    /* Find & Replace */
    char findQuery[64];
    char replaceQuery[64];

    /* Floating Right-Click Context Menu Widget */
    ChWidget ctxMenu;
    bool ctxMenuOpen;
    int ctxMenuHover;

    /* Floating Formula Autocomplete Popup (appears when typing '=' in cell or formula bar) */
    ChWidget formulaPopup;
    bool formulaPopupOpen;
    int formulaPopupSel;
    const char* formulaPopupItems[8];
    int formulaPopupCount;
    int formulaPopupTokStart;
    int formulaPopupTokEnd;

    /* Floating Ribbon Dropdown / Color Picker */
    ChWidget ribbonMenu;
    int ribbonMenuMode; /* 0=none, 1=Align, 2=Fill, 3=Txt, 4=Num, 5=Bdr, 6=File, 7=Sort, 8=Cond, 9=View, 10=FontSize, 11=HeaderCtx, 12=ValList */
    int ribbonMenuHover;

    /* Header Context & Validation & Unsaved Guard */
    bool ctxHeaderIsCol;
    int ctxHeaderIdx;
    char valOptionsBuf[128];
    const char* valItemPtrs[16];
    int valItemCount;
    int pendingDirtyAction; /* 0=none, 1=New, 2=Open, 3=Close */
    int tabCtxIdx;
    double goalTargetVal;
} SheetUI;

extern SheetUI g_SheetUI;

/* Initialize and assemble all UI components in main window */
void SheetUIInit(SheetUI* ui, ChWindow* win, ChFont* font);

/* Synchronize Formula Bar & Status Bar with currently selected cell */
void SheetUISyncSelection(SheetUI* ui);

/* Repaint entire UI (formula bar, grid, tab strip, status bar) and flush to compositor */
void SheetUIRefresh(SheetUI* ui);

/* Update status bar text message */
void SheetUISetStatus(SheetUI* ui, const char* msg);

/* Handle key event for Formula Bar or shortcuts */
bool SheetUIHandleKey(SheetUI* ui, int keycode, char ascii, bool ctrlHeld);

/* Relayout UI components on window resize */
void SheetUIRelayout(SheetUI* ui, int winW, int winH);

/* Trigger Alt+= AutoSum on active cell */
void SheetUITriggerAutoSum(SheetUI* ui);

/* Prompt on unsaved changes before closing; returns true if safe to close now */
bool SheetUIConfirmClose(SheetUI* ui);

#ifdef __cplusplus
}
#endif

#endif /* __SHEET_UI_H__ */
