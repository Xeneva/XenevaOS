/**
 * @file sheet_ui.cpp
 * @brief User interface shell, Action Ribbon, Formula Bar, Tab Strip, and Status Bar for XESheets
 */

#include "sheet_ui.h"
#include "sheet_model.h"
#include "sheet_eval.h"
#include "sheet_fs.h"
#include "sheet_chart.h"
#include <keycode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/_keproc.h>

SheetUI g_SheetUI;

#define COLOR_RIBBON_BG         0xFFF8F9FA
#define COLOR_RIBBON_BORDER     0xFFDADCE0
#define COLOR_FORMULA_BG        0xFFFFFFFF
#define COLOR_FORMULA_BORDER    0xFFDADCE0
#define COLOR_FORMULA_FX        0xFF107C41
#define COLOR_TAB_BAR_BG        0xFFF1F3F4
#define COLOR_TAB_ACTIVE_BG     0xFFFFFFFF
#define COLOR_TAB_INACTIVE_BG   0xFFE8EAED
#define COLOR_STATUS_BG         0xFF107C41
#define COLOR_STATUS_TEXT       0xFFFFFFFF

/* -------------------------------------------------------------
 * UI Refresh Helper
 * ------------------------------------------------------------- */

static const char* kDefaultFuncs[] = {
    "SUM", "AVERAGE", "COUNT", "MIN", "MAX", "IF", "VLOOKUP"
};
static const int kFormulaPopupItemH = 20;
static const int kFormulaPopupW = 156;

static bool GetActiveFormulaBuffer(SheetUI* ui, char** outBuf, int* outCap, int** outCursor, bool* outInCell) {
    if (!ui) return false;
    if (ui->grid && ui->grid->isEditing && ui->grid->editBuffer[0] == '=') {
        if (outBuf) *outBuf = ui->grid->editBuffer;
        if (outCap) *outCap = (int)sizeof(ui->grid->editBuffer);
        if (outCursor) *outCursor = &ui->grid->editCursor;
        if (outInCell) *outInCell = true;
        return true;
    }
    if (ui->formulaFocused && ui->formulaText[0] == '=') {
        if (outBuf) *outBuf = ui->formulaText;
        if (outCap) *outCap = (int)sizeof(ui->formulaText);
        if (outCursor) *outCursor = &ui->formulaCursor;
        if (outInCell) *outInCell = false;
        return true;
    }
    return false;
}

static void UpdateFormulaPopup(SheetUI* ui) {
    if (!ui || !ui->window || !ui->window->info) return;
    char* buf = NULL;
    int cap = 0;
    int* curPtr = NULL;
    bool inCell = false;
    if (!GetActiveFormulaBuffer(ui, &buf, &cap, &curPtr, &inCell)) {
        ui->formulaPopupOpen = false;
        ui->formulaPopup.visible = false;
        ui->formulaPopupCount = 0;
        return;
    }

    int len = (int)strlen(buf);
    int end = *curPtr;
    if (end < 0) end = 0;
    if (end > len) end = len;

    int start = end;
    while (start > 1 && ((buf[start - 1] >= 'A' && buf[start - 1] <= 'Z') ||
                         (buf[start - 1] >= 'a' && buf[start - 1] <= 'z'))) {
        start--;
    }

    /* Hide if cursor is right after '(' or inside sheet ref after '!' */
    if (end > 1 && buf[end - 1] == '!') {
        ui->formulaPopupOpen = false;
        ui->formulaPopup.visible = false;
        ui->formulaPopupCount = 0;
        return;
    }
    if (start > 1 && buf[start - 1] == '!') {
        ui->formulaPopupOpen = false;
        ui->formulaPopup.visible = false;
        ui->formulaPopupCount = 0;
        return;
    }

    int plen = end - start;
    ui->formulaPopupCount = 0;
    ui->formulaPopupTokStart = start;
    ui->formulaPopupTokEnd = end;

    if (plen == 0) {
        /* Show common functions immediately when '=' is typed */
        char prev = (end > 0) ? buf[end - 1] : '\0';
        if (prev == '=') {
            int defCnt = (int)(sizeof(kDefaultFuncs) / sizeof(kDefaultFuncs[0]));
            for (int i = 0; i < defCnt && ui->formulaPopupCount < 7; i++) {
                ui->formulaPopupItems[ui->formulaPopupCount++] = kDefaultFuncs[i];
            }
        }
    } else if (plen < 30) {
        int fc = SheetGetFuncCount();
        for (int i = 0; i < fc && ui->formulaPopupCount < 7; i++) {
            const char* fn = SheetGetFuncName(i);
            bool ok = true;
            for (int j = 0; j < plen; j++) {
                char a = buf[start + j];
                if (a >= 'a' && a <= 'z') a -= 32;
                if (fn[j] != a) { ok = false; break; }
            }
            if (ok) {
                ui->formulaPopupItems[ui->formulaPopupCount++] = fn;
            }
        }
    }

    if (ui->formulaPopupCount <= 0) {
        ui->formulaPopupOpen = false;
        ui->formulaPopup.visible = false;
        return;
    }

    if (ui->formulaPopupSel < 0 || ui->formulaPopupSel >= ui->formulaPopupCount) {
        ui->formulaPopupSel = 0;
    }

    int px = ui->formulaBar.x + 90;
    int py = ui->formulaBar.y + ui->formulaBar.h;
    if (inCell && ui->grid) {
        int cx = 0, cy = 0, cw = 0, ch = 0;
        SheetGridGetActiveCellRect(ui->grid, &cx, &cy, &cw, &ch);
        px = cx;
        py = cy + ch;
    }
    int ph = ui->formulaPopupCount * kFormulaPopupItemH + 4;
    if (px + kFormulaPopupW > ui->window->info->width - 4) {
        px = ui->window->info->width - kFormulaPopupW - 4;
    }
    if (py + ph > ui->window->info->height - 28 && inCell && ui->grid) {
        int cy = 0;
        SheetGridGetActiveCellRect(ui->grid, NULL, &cy, NULL, NULL);
        if (cy - ph >= 26) py = cy - ph;
    }
    if (px < 4) px = 4;

    ui->formulaPopup.x = px;
    ui->formulaPopup.y = py;
    ui->formulaPopup.w = kFormulaPopupW;
    ui->formulaPopup.h = ph;
    ui->formulaPopup.visible = true;
    ui->formulaPopupOpen = true;
}

static void ApplyFormulaPopupSelection(SheetUI* ui, int idx) {
    if (!ui || idx < 0 || idx >= ui->formulaPopupCount) return;
    char* buf = NULL;
    int cap = 0;
    int* curPtr = NULL;
    if (!GetActiveFormulaBuffer(ui, &buf, &cap, &curPtr, NULL)) return;

    const char* fn = ui->formulaPopupItems[idx];
    int mlen = (int)strlen(fn);
    int start = ui->formulaPopupTokStart;
    int end = ui->formulaPopupTokEnd;
    int len = (int)strlen(buf);
    int plen = end - start;
    if (len - plen + mlen + 1 < cap) {
        memmove(&buf[start + mlen + 1], &buf[end], (size_t)(len - end + 1));
        memcpy(&buf[start], (void*)fn, (size_t)mlen);
        buf[start + mlen] = '(';
        *curPtr = start + mlen + 1;
    }
    ui->formulaPopupSel = 0;
    UpdateFormulaPopup(ui);
    SheetUIRefresh(ui);
}

static void FormulaPopupPaint(ChWidget* wid, ChWindow* win) {
    if (!g_SheetUI.formulaPopupOpen || !wid->visible || g_SheetUI.formulaPopupCount <= 0) return;
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, 0xFFFFFFFF);
    ChDrawRectUnfilled(win->canv, wid->x, wid->y, wid->w, wid->h, 0xFF107C41);
    ChFontSetSize(g_SheetUI.font, 12);
    for (int i = 0; i < g_SheetUI.formulaPopupCount; i++) {
        int iy = wid->y + 2 + i * kFormulaPopupItemH;
        bool sel = (i == g_SheetUI.formulaPopupSel);
        if (sel) {
            ChDrawRect(win->canv, wid->x + 2, iy, wid->w - 4, kFormulaPopupItemH, 0xFFE6F4EA);
        }
        ChFontDrawText(win->canv, g_SheetUI.font, (char*)"fx", wid->x + 6, iy + 14, 11, 0xFF107C41);
        ChFontDrawText(win->canv, g_SheetUI.font, (char*)g_SheetUI.formulaPopupItems[i],
                       wid->x + 26, iy + 14, 12, sel ? 0xFF107C41 : 0xFF202124);
    }
}

static void FormulaPopupMouseEvent(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    (void)x;
    if (!g_SheetUI.formulaPopupOpen || !win || !win->info) return;
    int ry = y - win->info->y;
    int idx = (ry - wid->y - 2) / kFormulaPopupItemH;
    if (idx >= 0 && idx < g_SheetUI.formulaPopupCount && idx != g_SheetUI.formulaPopupSel) {
        g_SheetUI.formulaPopupSel = idx;
        FormulaPopupPaint(wid, win);
        ChWindowUpdate(win, wid->x, wid->y, wid->w, wid->h, 0, 1);
    }
    if (button == 1 && idx >= 0 && idx < g_SheetUI.formulaPopupCount) {
        ApplyFormulaPopupSelection(&g_SheetUI, idx);
    }
}

/* Full 60-color Google Sheets palette (10 cols x 6 rows: grayscale + spectrum shades) */
static const uint32_t kPalette60[60] = {
    0xFF000000, 0xFF434343, 0xFF666666, 0xFF999999, 0xFFB7B7B7, 0xFFCCCCCC, 0xFFD9D9D9, 0xFFEFEFEF, 0xFFF3F3F3, 0xFFFFFFFF,
    0xFF980000, 0xFFFF0000, 0xFFFF9900, 0xFFFFFF00, 0xFF00FF00, 0xFF00FFFF, 0xFF4A86E8, 0xFF0000FF, 0xFF9900FF, 0xFFFF00FF,
    0xFFE6B8AF, 0xFFF4CCCC, 0xFFFCE5CD, 0xFFFFF2CC, 0xFFD9EAD3, 0xFFD0E0E3, 0xFFC9DAF8, 0xFFCFE2F3, 0xFFD9D2E9, 0xFFEAD1DC,
    0xFFDD7E6B, 0xFFEA9999, 0xFFF9CB9C, 0xFFFFE599, 0xFFB6D7A8, 0xFFA2C4C9, 0xFFA4C2F4, 0xFF9FC5E8, 0xFFB4A7D6, 0xFFD5A6BD,
    0xFFCC4125, 0xFFE06666, 0xFFF6B26B, 0xFFFFD966, 0xFF93C47D, 0xFF76A5AF, 0xFF6D9EEB, 0xFF6FA8DC, 0xFF8E7CC3, 0xFFC27BA0,
    0xFFA61C00, 0xFFCC0000, 0xFFE69138, 0xFFF1C232, 0xFF6AA84F, 0xFF45818E, 0xFF3C78D8, 0xFF3D85C6, 0xFF674EA7, 0xFFA64D79
};
static const char* kAlignItems[3] = { "Align Left", "Align Center", "Align Right" };
static const char* kNumItems[10] = {
    "General", "0.00", "#,##0", "0.0%", "Rs #,##0.00", "$#,##0.00", "YYYY-MM-DD", "0.00E+00",
    "Accounting", "Comma 0.00"
};
static const char* kHeaderCtxItems[5] = {
    "Insert", "Delete", "Hide", "Unhide All", "Auto-Fit"
};
static const char* kBdrItems[4] = { "All Borders", "Bottom Border", "Double Bottom", "No Borders" };

static const char* kFileItems[11] = {
    "New", "Open...", "Save", "Save As...",
    "Tpl: Invoice", "Tpl: Budget", "Tpl: GST", "Tpl: Loan",
    "Export HTML", "Export MD", "Export PDF"
};
static const char* kSortItems[6] = {
    "Sort A - Z", "Sort Z - A", "Pivot Table", "Remove Dupes", "Split Cols", "Goal Seek"
};
static const char* kCondItems[4] = { "Highlight > 0", "Highlight < 0", "Data Bars", "Clear Rules" };
static const char* kViewItems[8] = {
    "Freeze Panes", "Unfreeze Panes", "Toggle Grid", "Show Formulas",
    "Trace Refs", "Column Chart", "Line Chart", "Pie Chart"
};
static const char* kTabCtxItems[8] = {
    "Duplicate", "Color: Green", "Color: Blue", "Color: Red",
    "Color: Clear", "Move Left", "Move Right", "Delete Tab"
};
static const char* kFontSizeItems[10] = { "9", "10", "11", "12", "13", "14", "16", "18", "20", "24" };
static const uint8_t kFontSizeVals[10] = { 9, 10, 11, 12, 13, 14, 16, 18, 20, 24 };

static void ActionNew(void);
static void ActionOpen(void);
static void ActionSave(void);
static void ActionSaveAs(void);
static void ActionSortAsc(void);
static void ActionSortDesc(void);

static bool g_MenuWaitRelease = false;

static void CloseRibbonMenu(void) {
    g_SheetUI.ribbonMenuMode = 0;
    g_SheetUI.ribbonMenu.visible = false;
    g_SheetUI.ribbonMenuHover = -1;
    g_MenuWaitRelease = false;
}

static void OpenRibbonMenu(int mode, const char* btnLabel) {
    if (g_SheetUI.ribbonMenuMode == mode) {
        CloseRibbonMenu();
        SheetUIRefresh(&g_SheetUI);
        return;
    }
    int bx = 8, by = 58;
    for (int i = 0; i < g_SheetUI.buttonCount; i++) {
        if (g_SheetUI.buttons[i] && g_SheetUI.buttons[i]->label &&
            strcmp(g_SheetUI.buttons[i]->label, btnLabel) == 0) {
            bx = g_SheetUI.buttons[i]->base.x;
            by = g_SheetUI.buttons[i]->base.y + g_SheetUI.buttons[i]->base.h + 1;
            break;
        }
    }
    int mw = 120, mh = 64;
    if (mode == 1) { mw = 104; mh = 3 * 20 + 4; }
    else if (mode == 2 || mode == 3) { mw = 198; mh = 132; }
    else if (mode == 4) { mw = 132; mh = 10 * 20 + 4; }
    else if (mode == 5) { mw = 122; mh = 4 * 20 + 4; }
    else if (mode == 6) { mw = 122; mh = 11 * 20 + 4; }
    else if (mode == 7) { mw = 124; mh = 6 * 20 + 4; }
    else if (mode == 8) { mw = 124; mh = 4 * 20 + 4; }
    else if (mode == 9) { mw = 132; mh = 8 * 20 + 4; }
    else if (mode == 10) { mw = 56; mh = 10 * 20 + 4; }
    else if (mode == 11) { mw = 112; mh = 5 * 20 + 4; }
    else if (mode == 12) { mw = 136; mh = g_SheetUI.valItemCount * 20 + 4; }
    else if (mode == 13) { mw = 120; mh = 8 * 20 + 4; }

    if (g_SheetUI.window && g_SheetUI.window->info && bx + mw > g_SheetUI.window->info->width - 4) {
        bx = g_SheetUI.window->info->width - mw - 4;
    }
    g_SheetUI.ribbonMenu.x = bx;
    g_SheetUI.ribbonMenu.y = by;
    g_SheetUI.ribbonMenu.w = mw;
    g_SheetUI.ribbonMenu.h = mh;
    g_SheetUI.ribbonMenu.visible = true;
    g_SheetUI.ribbonMenuMode = mode;
    g_SheetUI.ribbonMenuHover = -1;
    g_MenuWaitRelease = true;
    g_SheetUI.ctxMenuOpen = false;
    g_SheetUI.ctxMenu.visible = false;
    SheetUIRefresh(&g_SheetUI);
}

static void RibbonMenuPaint(ChWidget* wid, ChWindow* win) {
    int mode = g_SheetUI.ribbonMenuMode;
    if (mode == 0 || !wid->visible) return;
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, 0xFFFFFFFF);
    ChDrawRectUnfilled(win->canv, wid->x, wid->y, wid->w, wid->h, 0xFFBDC1C6);

    if (mode == 2 || mode == 3) {
        /* Reset button at top (hover index 60) */
        bool rstHov = (g_SheetUI.ribbonMenuHover == 60);
        ChDrawRect(win->canv, wid->x + 5, wid->y + 4, wid->w - 10, 18, rstHov ? 0xFFE6F4EA : 0xFFF8F9FA);
        ChDrawRectUnfilled(win->canv, wid->x + 5, wid->y + 4, wid->w - 10, 18, 0xFFDADCE0);
        ChFontSetSize(g_SheetUI.font, 11);
        ChFontDrawText(win->canv, g_SheetUI.font, (char*)"Reset", wid->x + 78, wid->y + 16, 11, 0xFF3C4043);
        for (int i = 0; i < 60; i++) {
            int col = i % 10, row = i / 10;
            int sx = wid->x + 6 + col * 19;
            int sy = wid->y + 26 + row * 17;
            ChDrawRect(win->canv, sx, sy, 16, 14, kPalette60[i]);
            uint32_t bdr = (i == g_SheetUI.ribbonMenuHover) ? 0xFF107C41 : 0xFFDADCE0;
            ChDrawRectUnfilled(win->canv, sx, sy, 16, 14, bdr);
        }
        return;
    }

    const char** items = kAlignItems;
    int count = 3;
    if (mode == 4) { items = kNumItems; count = 10; }
    else if (mode == 5) { items = kBdrItems; count = 4; }
    else if (mode == 6) { items = kFileItems; count = 11; }
    else if (mode == 7) { items = kSortItems; count = 6; }
    else if (mode == 8) { items = kCondItems; count = 4; }
    else if (mode == 9) { items = kViewItems; count = 8; }
    else if (mode == 10) { items = kFontSizeItems; count = 10; }
    else if (mode == 11) { items = kHeaderCtxItems; count = 5; }
    else if (mode == 12) { items = g_SheetUI.valItemPtrs; count = g_SheetUI.valItemCount; }
    else if (mode == 13) { items = kTabCtxItems; count = 8; }

    ChFontSetSize(g_SheetUI.font, 12);
    for (int i = 0; i < count; i++) {
        int iy = wid->y + 2 + i * 20;
        if (i == g_SheetUI.ribbonMenuHover) {
            ChDrawRect(win->canv, wid->x + 2, iy, wid->w - 4, 20, 0xFFE6F4EA);
        }
        ChFontDrawText(win->canv, g_SheetUI.font, (char*)items[i], wid->x + 10, iy + 14, 12, 0xFF202124);
    }
}

static void StartExportPrompt(int mode, const char* ext, const char* label) {
    SheetTab* tab = SheetModelGetActiveTab(&g_SheetUI.workbook);
    const char* base = "REPORT";
    if (tab && tab->name[0]) {
        bool hasSpace = false;
        for (int i = 0; tab->name[i]; ++i) {
            if (tab->name[i] == ' ') { hasSpace = true; break; }
        }
        if (!hasSpace) base = tab->name;
    }
    snprintf(g_SheetUI.filePromptBuf, sizeof(g_SheetUI.filePromptBuf), "/sheet/%s.%s", base, ext);
    g_SheetUI.filePromptMode = mode;
    g_SheetUI.filePromptCursor = (int)strlen(g_SheetUI.filePromptBuf);
    g_SheetUI.formulaFocused = false;
    g_SheetUI.nameBoxFocused = false;
    g_SheetUI.tabRenaming = false;
    char msg[96];
    snprintf(msg, sizeof(msg), "%s path: Enter to export, Esc to cancel", label);
    SheetUISetStatus(&g_SheetUI, msg);
    SheetUIRefresh(&g_SheetUI);
}

static void RibbonMenuMouseEvent(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    int mode = g_SheetUI.ribbonMenuMode;
    if (mode == 0 || !win || !win->info) return;
    int rx = x - win->info->x;
    int ry = y - win->info->y;

    int idx = -1;
    if (mode == 2 || mode == 3) {
        if (ry >= wid->y + 4 && ry < wid->y + 22 && rx >= wid->x + 5 && rx < wid->x + wid->w - 5) {
            idx = 60; /* Reset */
        } else {
            int col = (rx - wid->x - 6) / 19;
            int row = (ry - wid->y - 26) / 17;
            if (col >= 0 && col < 10 && row >= 0 && row < 6) idx = row * 10 + col;
        }
    } else {
        int count = 3;
        if (mode == 4 || mode == 10) count = 10;
        else if (mode == 6) count = 11;
        else if (mode == 5 || mode == 8) count = 4;
        else if (mode == 7) count = 6;
        else if (mode == 9 || mode == 13) count = 8;
        else if (mode == 11) count = 5;
        else if (mode == 12) count = g_SheetUI.valItemCount;
        int i = (ry - wid->y - 2) / 20;
        if (i >= 0 && i < count) idx = i;
    }

    if (idx != g_SheetUI.ribbonMenuHover) {
        g_SheetUI.ribbonMenuHover = idx;
        RibbonMenuPaint(wid, win);
        ChWindowUpdate(win, wid->x, wid->y, wid->w, wid->h, 0, 1);
    }
    if (button == 0) {
        g_MenuWaitRelease = false;
        return;
    }
    if (button != 1 || g_MenuWaitRelease || idx < 0) return;

    SheetGridWidget* grid = g_SheetUI.grid;
    if (mode == 1) {
        SheetModelPushUndo(&g_SheetUI.workbook, &grid->selRange);
        SheetModelSetRangeFormat(&g_SheetUI.workbook, &grid->selRange, CELL_FMT_ALIGN_CENTER | CELL_FMT_ALIGN_RIGHT, false);
        if (idx == 1) SheetModelSetRangeFormat(&g_SheetUI.workbook, &grid->selRange, CELL_FMT_ALIGN_CENTER, true);
        else if (idx == 2) SheetModelSetRangeFormat(&g_SheetUI.workbook, &grid->selRange, CELL_FMT_ALIGN_RIGHT, true);
        SheetUISetStatus(&g_SheetUI, kAlignItems[idx]);
    } else if (mode == 2) {
        uint32_t col = (idx == 60) ? 0xFFFFFFFF : kPalette60[idx];
        SheetModelSetRangeColors(&g_SheetUI.workbook, &grid->selRange, col, 0, true, false);
        SheetUISetStatus(&g_SheetUI, idx == 60 ? "Fill reset" : "Fill color applied");
    } else if (mode == 3) {
        uint32_t col = (idx == 60) ? 0xFF000000 : kPalette60[idx];
        SheetModelSetRangeColors(&g_SheetUI.workbook, &grid->selRange, 0, col, false, true);
        SheetUISetStatus(&g_SheetUI, idx == 60 ? "Text color reset" : "Text color applied");
    } else if (mode == 4) {
        SheetModelSetRangeNumFormat(&g_SheetUI.workbook, &grid->selRange, (uint8_t)idx);
        SheetUISetStatus(&g_SheetUI, kNumItems[idx]);
        SheetUISyncSelection(&g_SheetUI);
    } else if (mode == 5) {
        static const uint8_t kBdrMasks[4] = {
            CELL_BORDER_TOP | CELL_BORDER_RIGHT | CELL_BORDER_BOTTOM | CELL_BORDER_LEFT,
            CELL_BORDER_BOTTOM,
            CELL_BORDER_DOUBLE_B,
            0
        };
        SheetModelSetRangeBorders(&g_SheetUI.workbook, &grid->selRange, kBdrMasks[idx], 0xFF3C4043);
        SheetUISetStatus(&g_SheetUI, kBdrItems[idx]);
    } else if (mode == 6) {
        CloseRibbonMenu();
        if (idx == 0) ActionNew();
        else if (idx == 1) ActionOpen();
        else if (idx == 2) ActionSave();
        else if (idx == 3) ActionSaveAs();
        else if (idx >= 4 && idx <= 7) {
            SheetModelLoadTemplate(&g_SheetUI.workbook, idx - 4);
            grid->activeCol = 0; grid->activeRow = 0;
            grid->selRange = {0, 0, 0, 0};
            SheetUISetStatus(&g_SheetUI, kFileItems[idx]);
            SheetUISyncSelection(&g_SheetUI);
            SheetUIRefresh(&g_SheetUI);
        } else if (idx == 8) {
            StartExportPrompt(11, "HTML", "Export HTML");
        } else if (idx == 9) {
            StartExportPrompt(12, "MD", "Export MD");
        } else if (idx == 10) {
            StartExportPrompt(13, "PDF", "Export PDF");
        }
        return;
    } else if (mode == 7) {
        CloseRibbonMenu();
        if (idx == 0) ActionSortAsc();
        else if (idx == 1) ActionSortDesc();
        else if (idx == 2) {
            int valOff = (grid->selRange.endCol > grid->selRange.startCol) ? 1 : 0;
            bool ok = SheetModelBuildPivot(&g_SheetUI.workbook, &grid->selRange, 0, valOff, 0);
            SheetUISetStatus(&g_SheetUI, ok ? "Pivot tab created" : "Select table (2+ rows) for Pivot");
            SheetUISyncSelection(&g_SheetUI);
            SheetUIRefresh(&g_SheetUI);
        } else if (idx == 3) {
            int rem = SheetModelRemoveDuplicates(&g_SheetUI.workbook, &grid->selRange);
            char msg[48];
            snprintf(msg, sizeof(msg), "Removed %d duplicate(s)", rem);
            SheetUISetStatus(&g_SheetUI, msg);
            SheetUISyncSelection(&g_SheetUI);
            SheetUIRefresh(&g_SheetUI);
        } else if (idx == 4) {
            int sp = SheetModelSplitTextToColumns(&g_SheetUI.workbook, &grid->selRange, ',');
            char msg[48];
            snprintf(msg, sizeof(msg), "Split %d row(s) by comma", sp);
            SheetUISetStatus(&g_SheetUI, msg);
            SheetUISyncSelection(&g_SheetUI);
            SheetUIRefresh(&g_SheetUI);
        } else if (idx == 5) {
            g_SheetUI.filePromptMode = 9;
            g_SheetUI.filePromptBuf[0] = '\0';
            g_SheetUI.filePromptCursor = 0;
            SheetUISetStatus(&g_SheetUI, "Goal Seek Step 1 (Target value for active cell): Enter");
            SheetUIRefresh(&g_SheetUI);
        }
        return;
    } else if (mode == 8) {
        SheetCondRule r;
        memset(&r, 0, sizeof(r));
        r.range = grid->selRange;
        if (idx == 0) {
            r.op = COND_OP_GT; r.val = 0.0; r.bgColor = 0xFFE6F4EA; r.textColor = 0xFF137333;
            SheetModelAddCondRule(&g_SheetUI.workbook, &r);
            SheetUISetStatus(&g_SheetUI, "Rule: > 0");
        } else if (idx == 1) {
            r.op = COND_OP_LT; r.val = 0.0; r.bgColor = 0xFFFCE8E6; r.textColor = 0xFFC5221F;
            SheetModelAddCondRule(&g_SheetUI.workbook, &r);
            SheetUISetStatus(&g_SheetUI, "Rule: < 0");
        } else if (idx == 2) {
            r.op = COND_OP_DATABAR; r.bgColor = 0xFF93C5FD;
            SheetModelAddCondRule(&g_SheetUI.workbook, &r);
            SheetUISetStatus(&g_SheetUI, "Data Bars added");
        } else {
            SheetModelClearCondRules(&g_SheetUI.workbook, &grid->selRange);
            SheetUISetStatus(&g_SheetUI, "Conditional rules cleared");
        }
    } else if (mode == 9) {
        SheetTab* vt = SheetModelGetActiveTab(&g_SheetUI.workbook);
        if (idx == 0) {
            int fr = grid->activeRow > 0 ? grid->activeRow : 1;
            SheetModelSetFreeze(&g_SheetUI.workbook, fr, grid->activeCol);
            SheetUISetStatus(&g_SheetUI, "Panes frozen");
        } else if (idx == 1) {
            SheetModelSetFreeze(&g_SheetUI.workbook, 0, 0);
            SheetUISetStatus(&g_SheetUI, "Panes unfrozen");
        } else if (idx == 2 && vt) {
            vt->hideGridlines = !vt->hideGridlines;
            SheetUISetStatus(&g_SheetUI, vt->hideGridlines ? "Gridlines hidden" : "Gridlines shown");
        } else if (idx == 3) {
            grid->showFormulas = !grid->showFormulas;
            SheetUISetStatus(&g_SheetUI, grid->showFormulas ? "Showing formulas" : "Showing values");
        } else if (idx == 4) {
            grid->tracePrecedents = !grid->tracePrecedents;
            SheetUISetStatus(&g_SheetUI, grid->tracePrecedents ? "Trace precedents ON" : "Trace precedents OFF");
        } else {
            uint8_t ct = (idx == 5) ? CHART_TYPE_COLUMN : ((idx == 6) ? CHART_TYPE_LINE : CHART_TYPE_PIE);
            const char* ctitle = (idx == 5) ? "Column Chart" : ((idx == 6) ? "Line Chart" : "Pie Chart");
            SheetModelAddChart(&g_SheetUI.workbook, ct, &grid->selRange, 180, 60, 240, 160, ctitle);
            SheetUISetStatus(&g_SheetUI, ctitle);
        }
    } else if (mode == 10) {
        SheetModelSetRangeFontSize(&g_SheetUI.workbook, &grid->selRange, 0, kFontSizeVals[idx]);
        snprintf(g_SheetUI.fontSizeLabel, sizeof(g_SheetUI.fontSizeLabel), "%u", (unsigned)kFontSizeVals[idx]);
        char msg[32];
        snprintf(msg, sizeof(msg), "Font size: %s", kFontSizeItems[idx]);
        SheetUISetStatus(&g_SheetUI, msg);
    } else if (mode == 11) {
        int hIdx = g_SheetUI.ctxHeaderIdx;
        bool isCol = g_SheetUI.ctxHeaderIsCol;
        if (idx == 0) { if (isCol) SheetModelInsertCol(&g_SheetUI.workbook, hIdx); else SheetModelInsertRow(&g_SheetUI.workbook, hIdx); }
        else if (idx == 1) { if (isCol) SheetModelDeleteCol(&g_SheetUI.workbook, hIdx); else SheetModelDeleteRow(&g_SheetUI.workbook, hIdx); }
        else if (idx == 2) { if (isCol) SheetModelSetColHidden(&g_SheetUI.workbook, hIdx, true); else SheetModelSetRowHidden(&g_SheetUI.workbook, hIdx, true); }
        else if (idx == 3) { SheetModelUnhideAll(&g_SheetUI.workbook); }
        else if (idx == 4 && isCol) { SheetGridAutoFitCol(grid, hIdx); }
        SheetUISetStatus(&g_SheetUI, kHeaderCtxItems[idx]);
    } else if (mode == 12 && idx < g_SheetUI.valItemCount) {
        SheetModelSetCellText(&g_SheetUI.workbook, grid->activeCol, grid->activeRow, g_SheetUI.valItemPtrs[idx]);
        SheetUISyncSelection(&g_SheetUI);
    } else if (mode == 13) {
        int ti = g_SheetUI.tabCtxIdx;
        if (idx == 0) SheetModelDuplicateTab(&g_SheetUI.workbook, ti);
        else if (idx == 1 && ti >= 0 && ti < g_SheetUI.workbook.tabCount) g_SheetUI.workbook.tabs[ti].tabColor = 0xFF107C41;
        else if (idx == 2 && ti >= 0 && ti < g_SheetUI.workbook.tabCount) g_SheetUI.workbook.tabs[ti].tabColor = 0xFF1A73E8;
        else if (idx == 3 && ti >= 0 && ti < g_SheetUI.workbook.tabCount) g_SheetUI.workbook.tabs[ti].tabColor = 0xFFD93025;
        else if (idx == 4 && ti >= 0 && ti < g_SheetUI.workbook.tabCount) g_SheetUI.workbook.tabs[ti].tabColor = 0;
        else if (idx == 5) SheetModelMoveTab(&g_SheetUI.workbook, ti, -1);
        else if (idx == 6) SheetModelMoveTab(&g_SheetUI.workbook, ti, 1);
        else if (idx == 7) SheetModelDeleteTab(&g_SheetUI.workbook, ti);
        SheetUISyncSelection(&g_SheetUI);
    }

    CloseRibbonMenu();
    SheetUIRefresh(&g_SheetUI);
}

void SheetUIRefresh(SheetUI* ui) {
    if (!ui || !ui->window) return;
    ChWindow* win = ui->window;
    if (ui->formulaBar.ChPaintHandler) {
        ui->formulaBar.ChPaintHandler(&ui->formulaBar, win);
    }
    if (ui->grid && ui->grid->base.ChPaintHandler) {
        ui->grid->base.ChPaintHandler((ChWidget*)ui->grid, win);
    }
    if (ui->tabStrip.ChPaintHandler) {
        ui->tabStrip.ChPaintHandler(&ui->tabStrip, win);
    }
    if (ui->statusBar.ChPaintHandler) {
        ui->statusBar.ChPaintHandler(&ui->statusBar, win);
    }
    if (ui->ctxMenuOpen && ui->ctxMenu.visible && ui->ctxMenu.ChPaintHandler) {
        ui->ctxMenu.ChPaintHandler(&ui->ctxMenu, win);
    }
    UpdateFormulaPopup(ui);
    if (ui->formulaPopupOpen && ui->formulaPopup.visible && ui->formulaPopup.ChPaintHandler) {
        ui->formulaPopup.ChPaintHandler(&ui->formulaPopup, win);
    } else {
        /* Show compact function syntax hint when cursor is inside FUNC(...) */
        char* fbuf = NULL;
        int fcap = 0, *fcur = NULL;
        bool inCell = false;
        if (GetActiveFormulaBuffer(ui, &fbuf, &fcap, &fcur, &inCell)) {
            int p = *fcur;
            int depth = 0, parenPos = -1;
            for (int i = p - 1; i >= 1; i--) {
                if (fbuf[i] == ')') depth++;
                else if (fbuf[i] == '(') {
                    if (depth == 0) { parenPos = i; break; }
                    depth--;
                }
            }
            if (parenPos > 1) {
                int fnStart = parenPos;
                while (fnStart > 1 && ((fbuf[fnStart - 1] >= 'A' && fbuf[fnStart - 1] <= 'Z') ||
                                       (fbuf[fnStart - 1] >= 'a' && fbuf[fnStart - 1] <= 'z'))) {
                    fnStart--;
                }
                if (parenPos - fnStart > 0 && parenPos - fnStart < 24) {
                    char fn[24];
                    memcpy(fn, &fbuf[fnStart], (size_t)(parenPos - fnStart));
                    fn[parenPos - fnStart] = '\0';
                    const char* sig = SheetGetFuncSignature(fn);
                    if (sig) {
                        int sx = ui->formulaBar.x + 90;
                        int sy = ui->formulaBar.y + ui->formulaBar.h;
                        if (inCell && ui->grid) {
                            int cx = 0, cy = 0, cw = 0, ch = 0;
                            SheetGridGetActiveCellRect(ui->grid, &cx, &cy, &cw, &ch);
                            sx = cx; sy = cy + ch;
                        }
                        ChFontSetSize(ui->font, 11);
                        int sw = (int)ChFontGetWidth(ui->font, (char*)sig) + 14;
                        if (sx + sw > win->info->width - 4) sx = win->info->width - sw - 4;
                        if (sx < 4) sx = 4;
                        ChDrawRect(win->canv, sx, sy, sw, 18, 0xFFFFFDE7);
                        ChDrawRectUnfilled(win->canv, sx, sy, sw, 18, 0xFF107C41);
                        ChFontDrawText(win->canv, ui->font, (char*)sig, sx + 6, sy + 13, 11, 0xFF107C41);
                    }
                }
            }
        }
    }
    if (ui->ribbonMenuMode != 0 && ui->ribbonMenu.visible && ui->ribbonMenu.ChPaintHandler) {
        ui->ribbonMenu.ChPaintHandler(&ui->ribbonMenu, win);
    }
    ChWindowUpdate(win, 0, 26, win->info->width, win->info->height - 26, 0, 1);
}

/* -------------------------------------------------------------
 * Action Handlers
 * ------------------------------------------------------------- */

static void ExecuteNewWorkbook(void) {
    SheetModelInit(&g_SheetUI.workbook);
    g_SheetUI.grid->activeCol = 0;
    g_SheetUI.grid->activeRow = 0;
    g_SheetUI.grid->anchorCol = 0;
    g_SheetUI.grid->anchorRow = 0;
    g_SheetUI.grid->selRange.startCol = 0;
    g_SheetUI.grid->selRange.endCol = 0;
    g_SheetUI.grid->selRange.startRow = 0;
    g_SheetUI.grid->selRange.endRow = 0;
    SheetUISetStatus(&g_SheetUI, "New workbook created");
    SheetUISyncSelection(&g_SheetUI);
    SheetUIRefresh(&g_SheetUI);
}

static void ExecuteOpenPrompt(void) {
    g_SheetUI.filePromptMode = 1;
    const char* defPath = g_SheetUI.workbook.filepath[0] ? g_SheetUI.workbook.filepath : "/sheet/SHEET1.CSV";
    strncpy(g_SheetUI.filePromptBuf, defPath, sizeof(g_SheetUI.filePromptBuf) - 1);
    g_SheetUI.filePromptBuf[sizeof(g_SheetUI.filePromptBuf) - 1] = '\0';
    g_SheetUI.filePromptCursor = (int)strlen(g_SheetUI.filePromptBuf);
    g_SheetUI.formulaFocused = false;
    g_SheetUI.tabRenaming = false;
    SheetUISetStatus(&g_SheetUI, "Open path (.xes/.csv): Enter to load, Esc to cancel");
    SheetUIRefresh(&g_SheetUI);
}

static void PromptUnsaved(int action) {
    g_SheetUI.pendingDirtyAction = action;
    g_SheetUI.filePromptMode = 7;
    strncpy(g_SheetUI.filePromptBuf, "Unsaved changes! Enter/Y=Discard, S=Save, Esc=Cancel", sizeof(g_SheetUI.filePromptBuf) - 1);
    g_SheetUI.filePromptBuf[sizeof(g_SheetUI.filePromptBuf) - 1] = '\0';
    g_SheetUI.filePromptCursor = 0;
    g_SheetUI.formulaFocused = false;
    g_SheetUI.nameBoxFocused = false;
    SheetUISetStatus(&g_SheetUI, "Unsaved changes: Y=Discard, S=Save, Esc=Cancel");
    SheetUIRefresh(&g_SheetUI);
}

bool SheetUIConfirmClose(SheetUI* ui) {
    if (!ui || !ui->workbook.isDirty) return true;
    PromptUnsaved(3);
    return false;
}

static void ActionNew(void) {
    if (g_SheetUI.workbook.isDirty) { PromptUnsaved(1); return; }
    ExecuteNewWorkbook();
}

static void ActionOpen(void) {
    if (g_SheetUI.workbook.isDirty) { PromptUnsaved(2); return; }
    ExecuteOpenPrompt();
}

static void ActionSaveAs(void) {
    g_SheetUI.filePromptMode = 2;
    const char* defPath = g_SheetUI.workbook.filepath[0] ? g_SheetUI.workbook.filepath : "/sheet/WORKBOOK.XES";
    strncpy(g_SheetUI.filePromptBuf, defPath, sizeof(g_SheetUI.filePromptBuf) - 1);
    g_SheetUI.filePromptBuf[sizeof(g_SheetUI.filePromptBuf) - 1] = '\0';
    g_SheetUI.filePromptCursor = (int)strlen(g_SheetUI.filePromptBuf);
    g_SheetUI.formulaFocused = false;
    g_SheetUI.tabRenaming = false;
    SheetUISetStatus(&g_SheetUI, "Save As (.xes/.csv): Enter to save, Esc to cancel");
    SheetUIRefresh(&g_SheetUI);
}

static void ActionSave(void) {
    if (!g_SheetUI.workbook.filepath[0]) {
        ActionSaveAs();
        return;
    }
    if (SheetFSSaveWorkbook(&g_SheetUI.workbook, g_SheetUI.workbook.filepath)) {
        char buf[80];
        snprintf(buf, sizeof(buf), "Saved to %s", g_SheetUI.workbook.filepath);
        SheetUISetStatus(&g_SheetUI, buf);
    } else {
        SheetUISetStatus(&g_SheetUI, "Error saving file");
    }
    SheetUIRefresh(&g_SheetUI);
}

static void SortRangeHeaderAware(bool ascending) {
    SheetGridWidget* grid = g_SheetUI.grid;
    if (grid->selRange.startRow == grid->selRange.endRow) {
        SheetUISetStatus(&g_SheetUI, "Select 2+ rows to sort");
        SheetUIRefresh(&g_SheetUI);
        return;
    }
    SheetRange sr = grid->selRange;
    bool keptHeader = false;
    if (sr.endRow - sr.startRow >= 2) {
        SheetTab* tab = SheetModelGetActiveTab(&g_SheetUI.workbook);
        SheetCell* r0 = tab ? SheetTabGetCell(tab, sr.startRow, grid->activeCol) : NULL;
        SheetCell* r1 = tab ? SheetTabGetCell(tab, sr.startRow + 1, grid->activeCol) : NULL;
        if (r0 && r1 && r0->type == CELL_TYPE_TEXT && r1->type == CELL_TYPE_NUMBER) {
            sr.startRow++;
            keptHeader = true;
        }
    }
    SheetModelSortRange(&g_SheetUI.workbook, &sr, grid->activeCol, ascending);
    char colRef[16];
    SheetCoordToString(grid->activeCol, 0, colRef, sizeof(colRef));
    for (int k = 0; colRef[k]; k++) {
        if (colRef[k] >= '0' && colRef[k] <= '9') { colRef[k] = '\0'; break; }
    }
    char buf[64];
    snprintf(buf, sizeof(buf), "Sorted by %s (%s)%s",
             colRef, ascending ? "Asc" : "Desc", keptHeader ? " [header kept]" : "");
    SheetUISetStatus(&g_SheetUI, buf);
    SheetUISyncSelection(&g_SheetUI);
    SheetUIRefresh(&g_SheetUI);
}

static void ActionSortAsc(void) { SortRangeHeaderAware(true); }
static void ActionSortDesc(void) { SortRangeHeaderAware(false); }

static void ActionUndo(void) {
    if (SheetModelUndo(&g_SheetUI.workbook)) {
        SheetUISetStatus(&g_SheetUI, "Undo");
        SheetUISyncSelection(&g_SheetUI);
        SheetUIRefresh(&g_SheetUI);
    } else {
        SheetUISetStatus(&g_SheetUI, "Nothing to undo");
        SheetUIRefresh(&g_SheetUI);
    }
}

static void ActionRedo(void) {
    if (SheetModelRedo(&g_SheetUI.workbook)) {
        SheetUISetStatus(&g_SheetUI, "Redo");
        SheetUISyncSelection(&g_SheetUI);
        SheetUIRefresh(&g_SheetUI);
    } else {
        SheetUISetStatus(&g_SheetUI, "Nothing to redo");
        SheetUIRefresh(&g_SheetUI);
    }
}

static void ToggleRangeFormat(uint16_t flag, const char* btnLabel) {
    SheetGridWidget* grid = g_SheetUI.grid;
    SheetCell* act = SheetModelGetActiveCell(&g_SheetUI.workbook, grid->activeCol, grid->activeRow);
    bool enable = !(act && (act->format & flag));
    SheetModelPushUndo(&g_SheetUI.workbook, &grid->selRange);
    SheetModelSetRangeFormat(&g_SheetUI.workbook, &grid->selRange, flag, enable);
    SheetGridRepaint(grid, g_SheetUI.window);

    for (int i = 0; i < g_SheetUI.buttonCount; i++) {
        if (g_SheetUI.buttons[i] && g_SheetUI.buttons[i]->label && strcmp(g_SheetUI.buttons[i]->label, btnLabel) == 0) {
            if (g_SheetUI.buttons[i]->base.ChPaintHandler) {
                g_SheetUI.buttons[i]->base.ChPaintHandler((ChWidget*)g_SheetUI.buttons[i], g_SheetUI.window);
                ChWindowUpdate(g_SheetUI.window, g_SheetUI.buttons[i]->base.x, g_SheetUI.buttons[i]->base.y,
                               g_SheetUI.buttons[i]->base.w, g_SheetUI.buttons[i]->base.h, 0, 1);
            }
            break;
        }
    }
}

static void ActionBold(void) { ToggleRangeFormat(CELL_FMT_BOLD, "B"); }
static void ActionItalic(void) { ToggleRangeFormat(CELL_FMT_ITALIC, "I"); }
static void ActionUnderline(void) { ToggleRangeFormat(CELL_FMT_UNDERLINE, "U"); }
static void ActionWrap(void) { ToggleRangeFormat(CELL_FMT_WRAP, "Wrap"); }

static void ActionDecDec(void) {
    SheetModelAdjustRangeDecimals(&g_SheetUI.workbook, &g_SheetUI.grid->selRange, -1);
    SheetUISetStatus(&g_SheetUI, "Decreased decimals");
    SheetUISyncSelection(&g_SheetUI);
    SheetUIRefresh(&g_SheetUI);
}

static void ActionDecInc(void) {
    SheetModelAdjustRangeDecimals(&g_SheetUI.workbook, &g_SheetUI.grid->selRange, 1);
    SheetUISetStatus(&g_SheetUI, "Increased decimals");
    SheetUISyncSelection(&g_SheetUI);
    SheetUIRefresh(&g_SheetUI);
}

static void SyncFontSizeLabel(void) {
    if (!g_SheetUI.grid) return;
    SheetCell* c = SheetModelGetActiveCell(&g_SheetUI.workbook, g_SheetUI.grid->activeCol, g_SheetUI.grid->activeRow);
    int fsz = (c && c->fontSize >= 9 && c->fontSize <= 24) ? (int)c->fontSize : 13;
    snprintf(g_SheetUI.fontSizeLabel, sizeof(g_SheetUI.fontSizeLabel), "%d", fsz);
}

static void ActionFontDec(void) {
    SheetModelSetRangeFontSize(&g_SheetUI.workbook, &g_SheetUI.grid->selRange, -1, 0);
    SyncFontSizeLabel();
    char msg[32];
    snprintf(msg, sizeof(msg), "Font size: %s", g_SheetUI.fontSizeLabel);
    SheetUISetStatus(&g_SheetUI, msg);
    SheetUIRefresh(&g_SheetUI);
}

static void ActionFontInc(void) {
    SheetModelSetRangeFontSize(&g_SheetUI.workbook, &g_SheetUI.grid->selRange, 1, 0);
    SyncFontSizeLabel();
    char msg[32];
    snprintf(msg, sizeof(msg), "Font size: %s", g_SheetUI.fontSizeLabel);
    SheetUISetStatus(&g_SheetUI, msg);
    SheetUIRefresh(&g_SheetUI);
}

static void ActionFontSizeMenu(void) { OpenRibbonMenu(10, g_SheetUI.fontSizeLabel); }

static void ActionFileMenu(void) { OpenRibbonMenu(6, "File"); }
static void ActionSortMenu(void) { OpenRibbonMenu(7, "Sort"); }
static void ActionCondMenu(void) { OpenRibbonMenu(8, "Cond"); }
static void ActionViewMenu(void) { OpenRibbonMenu(9, "View"); }

static void ActionAlign(void) { OpenRibbonMenu(1, "Align"); }
static void ActionFillColor(void) { OpenRibbonMenu(2, "Fill"); }
static void ActionTextColor(void) { OpenRibbonMenu(3, "Txt"); }

static void ActionClear(void) {
    SheetGridWidget* grid = g_SheetUI.grid;
    SheetModelClearRange(&g_SheetUI.workbook, &grid->selRange);
    SheetUISyncSelection(&g_SheetUI);
    SheetUIRefresh(&g_SheetUI);
}

static void ActionNumFmt(void) { OpenRibbonMenu(4, "123"); }
static void ActionBorders(void) { OpenRibbonMenu(5, "Bdr"); }

static void ActionFmtPainter(void) {
    if (g_SheetUI.fmtPainterActive) {
        g_SheetUI.fmtPainterActive = false;
        SheetUISetStatus(&g_SheetUI, "Format Painter cancelled");
        SheetUIRefresh(&g_SheetUI);
        return;
    }
    SheetGridWidget* grid = g_SheetUI.grid;
    SheetCell* c = SheetModelGetActiveCell(&g_SheetUI.workbook, grid->activeCol, grid->activeRow);
    g_SheetUI.fmtPainterActive = true;
    g_SheetUI.fmtPainterFormat = c ? c->format : 0;
    g_SheetUI.fmtPainterNumFmt = c ? c->numFmt : NUM_FMT_GENERAL;
    g_SheetUI.fmtPainterBorders = c ? c->borders : 0;
    g_SheetUI.fmtPainterFontSize = c ? c->fontSize : 0;
    g_SheetUI.fmtPainterBg = c ? c->bgColor : 0xFFFFFFFF;
    g_SheetUI.fmtPainterFg = c ? c->textColor : 0xFF000000;
    g_SheetUI.fmtPainterBdrCol = c ? c->borderColor : 0xFF3C4043;
    SheetUISetStatus(&g_SheetUI, "Format Painter: click target cell/range");
    SheetUIRefresh(&g_SheetUI);
}

static void ActionMerge(void) {
    SheetGridWidget* grid = g_SheetUI.grid;
    SheetCell* c = SheetModelGetActiveCell(&g_SheetUI.workbook, grid->activeCol, grid->activeRow);
    if (c && c->mergeId >= 0) {
        SheetModelUnmergeRange(&g_SheetUI.workbook, &grid->selRange);
        SheetUISetStatus(&g_SheetUI, "Unmerged cells");
    } else if (SheetModelMergeRange(&g_SheetUI.workbook, &grid->selRange)) {
        SheetUISetStatus(&g_SheetUI, "Merged cells");
    } else {
        SheetUISetStatus(&g_SheetUI, "Select 2+ cells to merge");
    }
    SheetUIRefresh(&g_SheetUI);
}

static void ActionFilterPrompt(void) {
    if (g_SheetUI.filePromptMode == 6) {
        g_SheetUI.filePromptMode = 0;
        SheetUISetStatus(&g_SheetUI, "Ready");
        SheetUIRefresh(&g_SheetUI);
        return;
    }
    SheetTab* tab = SheetModelGetActiveTab(&g_SheetUI.workbook);
    if (tab && tab->filterActive) {
        SheetModelClearFilter(&g_SheetUI.workbook);
        SheetUISetStatus(&g_SheetUI, "Filter cleared");
        SheetUIRefresh(&g_SheetUI);
        return;
    }
    g_SheetUI.filePromptMode = 6;
    g_SheetUI.filePromptBuf[0] = '\0';
    g_SheetUI.filePromptCursor = 0;
    g_SheetUI.formulaFocused = false;
    g_SheetUI.nameBoxFocused = false;
    if (g_SheetUI.filePromptMode != 0) {
        g_SheetUI.filePromptMode = 0;
        SheetUISetStatus(&g_SheetUI, "Ready");
    }
    SheetUISetStatus(&g_SheetUI, "Filter active col (contains): Enter to apply, Esc to cancel");
    SheetUIRefresh(&g_SheetUI);
}

static void ActionFindPrompt(void) {
    g_SheetUI.filePromptMode = 3;
    strncpy(g_SheetUI.filePromptBuf, g_SheetUI.findQuery, sizeof(g_SheetUI.filePromptBuf) - 1);
    g_SheetUI.filePromptBuf[sizeof(g_SheetUI.filePromptBuf) - 1] = '\0';
    g_SheetUI.filePromptCursor = (int)strlen(g_SheetUI.filePromptBuf);
    g_SheetUI.formulaFocused = false;
    g_SheetUI.nameBoxFocused = false;
    SheetUISetStatus(&g_SheetUI, "Find: Enter to jump to next match, Esc to cancel");
    SheetUIRefresh(&g_SheetUI);
}

static void ActionReplacePrompt(void) {
    g_SheetUI.filePromptMode = 4;
    strncpy(g_SheetUI.filePromptBuf, g_SheetUI.findQuery, sizeof(g_SheetUI.filePromptBuf) - 1);
    g_SheetUI.filePromptBuf[sizeof(g_SheetUI.filePromptBuf) - 1] = '\0';
    g_SheetUI.filePromptCursor = (int)strlen(g_SheetUI.filePromptBuf);
    g_SheetUI.formulaFocused = false;
    g_SheetUI.nameBoxFocused = false;
    SheetUISetStatus(&g_SheetUI, "Replace Step 1 (Find what): Enter, Esc to cancel");
    SheetUIRefresh(&g_SheetUI);
}

/* -------------------------------------------------------------
 * Custom Ribbon Button Widget (Smooth flat modern styling)
 * ------------------------------------------------------------- */

static void DrawRibbonIcon(ChWindow* win, SheetRibbonBtn* btn, uint32_t fg, SheetCell* actCell) {
    int cx = btn->base.x + btn->base.w / 2;
    int cy = btn->base.y + btn->base.h / 2;
    ChCanvas* c = win->canv;

    switch (btn->iconId) {
        case ICON_UNDO:
            ChDrawHorizontalLine(c, cx - 5, cy - 2, 8, fg);
            ChDrawHorizontalLine(c, cx - 5, cy - 1, 8, fg);
            ChDrawLine(c, cx - 5, cy - 2, cx - 1, cy - 5, fg);
            ChDrawLine(c, cx - 5, cy - 1, cx - 1, cy + 2, fg);
            ChDrawVerticalLine(c, cx + 3, cy - 1, 5, fg);
            ChDrawHorizontalLine(c, cx - 2, cy + 4, 5, fg);
            break;
        case ICON_REDO:
            ChDrawHorizontalLine(c, cx - 3, cy - 2, 8, fg);
            ChDrawHorizontalLine(c, cx - 3, cy - 1, 8, fg);
            ChDrawLine(c, cx + 5, cy - 2, cx + 1, cy - 5, fg);
            ChDrawLine(c, cx + 5, cy - 1, cx + 1, cy + 2, fg);
            ChDrawVerticalLine(c, cx - 3, cy - 1, 5, fg);
            ChDrawHorizontalLine(c, cx - 3, cy + 4, 5, fg);
            break;
        case ICON_PAINT:
            ChDrawRect(c, cx - 6, cy - 6, 10, 5, fg);
            ChDrawVerticalLine(c, cx + 4, cy - 4, 5, fg);
            ChDrawHorizontalLine(c, cx - 1, cy + 1, 6, fg);
            ChDrawVerticalLine(c, cx - 1, cy + 1, 6, fg);
            ChDrawVerticalLine(c, cx, cy + 1, 6, fg);
            break;
        case ICON_UNDERLINE: {
            ChFontSetSize(g_SheetUI.font, 12);
            int w = (int)ChFontGetWidth(g_SheetUI.font, (char*)"U");
            ChFontDrawText(c, g_SheetUI.font, (char*)"U", cx - w / 2, btn->base.y + 16, 12, fg);
            ChDrawHorizontalLine(c, cx - 4, btn->base.y + 19, 9, fg);
            break;
        }
        case ICON_ITALIC: {
            ChDrawHorizontalLine(c, cx - 2, cy - 5, 6, fg);
            ChDrawLine(c, cx + 1, cy - 5, cx - 2, cy + 5, fg);
            ChDrawHorizontalLine(c, cx - 4, cy + 5, 6, fg);
            break;
        }
        case ICON_WRAP:
            ChDrawHorizontalLine(c, cx - 6, cy - 5, 12, fg);
            ChDrawHorizontalLine(c, cx - 6, cy - 1, 10, fg);
            ChDrawVerticalLine(c, cx + 4, cy - 1, 5, fg);
            ChDrawHorizontalLine(c, cx - 2, cy + 4, 7, fg);
            ChDrawLine(c, cx - 2, cy + 4, cx, cy + 2, fg);
            ChDrawLine(c, cx - 2, cy + 4, cx, cy + 6, fg);
            break;
        case ICON_DEC_DEC:
        case ICON_DEC_INC: {
            ChFontSetSize(g_SheetUI.font, 10);
            const char* lbl = (btn->iconId == ICON_DEC_DEC) ? ".0" : ".00";
            ChFontDrawText(c, g_SheetUI.font, (char*)lbl, cx - 7, btn->base.y + 13, 10, fg);
            int ay = btn->base.y + 18;
            if (btn->iconId == ICON_DEC_DEC) {
                ChDrawHorizontalLine(c, cx - 4, ay, 7, fg);
                ChDrawLine(c, cx - 4, ay, cx - 2, ay - 2, fg);
                ChDrawLine(c, cx - 4, ay, cx - 2, ay + 2, fg);
            } else {
                ChDrawHorizontalLine(c, cx - 4, ay, 7, fg);
                ChDrawLine(c, cx + 3, ay, cx + 1, ay - 2, fg);
                ChDrawLine(c, cx + 3, ay, cx + 1, ay + 2, fg);
            }
            break;
        }
        case ICON_TXT_COLOR: {
            uint32_t barCol = (actCell && actCell->textColor) ? actCell->textColor : 0xFF000000;
            ChFontSetSize(g_SheetUI.font, 12);
            int w = (int)ChFontGetWidth(g_SheetUI.font, (char*)"A");
            ChFontDrawText(c, g_SheetUI.font, (char*)"A", cx - w / 2, btn->base.y + 15, 12, fg);
            ChDrawRect(c, cx - 6, btn->base.y + 19, 13, 3, barCol);
            break;
        }
        case ICON_FILL_COLOR: {
            uint32_t barCol = (actCell && actCell->bgColor != 0xFFFFFFFF) ? actCell->bgColor : 0xFF107C41;
            ChDrawLine(c, cx - 4, cy - 2, cx, cy - 6, fg);
            ChDrawLine(c, cx, cy - 6, cx + 4, cy - 2, fg);
            ChDrawLine(c, cx + 4, cy - 2, cx, cy + 2, fg);
            ChDrawLine(c, cx, cy + 2, cx - 4, cy - 2, fg);
            ChDrawRect(c, cx + 4, cy, 2, 4, fg);
            ChDrawRect(c, cx - 6, btn->base.y + 19, 13, 3, barCol);
            break;
        }
        case ICON_BORDERS:
            ChDrawRectUnfilled(c, cx - 6, cy - 6, 12, 12, fg);
            ChDrawHorizontalLine(c, cx - 6, cy, 12, fg);
            ChDrawVerticalLine(c, cx, cy - 6, 12, fg);
            break;
        case ICON_MERGE:
            ChDrawRectUnfilled(c, cx - 7, cy - 5, 14, 10, fg);
            ChDrawHorizontalLine(c, cx - 5, cy, 4, fg);
            ChDrawHorizontalLine(c, cx + 2, cy, 4, fg);
            ChDrawLine(c, cx - 2, cy, cx - 4, cy - 2, fg);
            ChDrawLine(c, cx - 2, cy, cx - 4, cy + 2, fg);
            ChDrawLine(c, cx + 2, cy, cx + 4, cy - 2, fg);
            ChDrawLine(c, cx + 2, cy, cx + 4, cy + 2, fg);
            break;
        case ICON_ALIGN: {
            bool isCtr = actCell && (actCell->format & CELL_FMT_ALIGN_CENTER);
            bool isRgt = actCell && (actCell->format & CELL_FMT_ALIGN_RIGHT);
            for (int r = 0; r < 4; r++) {
                int lw = (r % 2 == 0) ? 12 : 8;
                int lx = isCtr ? (cx - lw / 2) : (isRgt ? (cx + 6 - lw) : (cx - 6));
                ChDrawHorizontalLine(c, lx, cy - 5 + r * 3, lw, fg);
            }
            break;
        }
        case ICON_SORT:
            ChDrawVerticalLine(c, cx - 3, cy - 5, 10, fg);
            ChDrawLine(c, cx - 3, cy - 5, cx - 6, cy - 2, fg);
            ChDrawLine(c, cx - 3, cy - 5, cx, cy - 2, fg);
            ChDrawVerticalLine(c, cx + 3, cy - 5, 10, fg);
            ChDrawLine(c, cx + 3, cy + 5, cx, cy + 2, fg);
            ChDrawLine(c, cx + 3, cy + 5, cx + 6, cy + 2, fg);
            break;
        case ICON_FILTER:
            ChDrawHorizontalLine(c, cx - 6, cy - 5, 13, fg);
            ChDrawLine(c, cx - 6, cy - 5, cx - 1, cy + 1, fg);
            ChDrawLine(c, cx + 6, cy - 5, cx + 1, cy + 1, fg);
            ChDrawVerticalLine(c, cx - 1, cy + 1, 5, fg);
            ChDrawVerticalLine(c, cx + 1, cy + 1, 5, fg);
            break;
        case ICON_COND:
            ChDrawRect(c, cx - 6, cy - 5, 12, 3, 0xFF107C41);
            ChDrawRect(c, cx - 6, cy - 1, 8, 3, 0xFF1A73E8);
            ChDrawRect(c, cx - 6, cy + 3, 5, 3, 0xFFD93025);
            break;
        case ICON_VIEW:
            ChDrawRect(c, cx - 6, cy, 3, 6, fg);
            ChDrawRect(c, cx - 1, cy - 4, 3, 10, fg);
            ChDrawRect(c, cx + 4, cy - 2, 3, 8, fg);
            break;
        case ICON_CLEAR: {
            ChFontSetSize(g_SheetUI.font, 11);
            ChFontDrawText(c, g_SheetUI.font, (char*)"Tx", cx - 6, btn->base.y + 16, 11, fg);
            ChDrawLine(c, cx - 6, cy + 5, cx + 6, cy - 5, 0xFFD93025);
            break;
        }
        default: {
            ChRect clip = { btn->base.x, btn->base.y, btn->base.w, btn->base.h };
            ChFontSetSize(g_SheetUI.font, 12);
            int textW = (int)ChFontGetWidth(g_SheetUI.font, (char*)btn->label);
            int tx = btn->base.x + (btn->base.w - textW) / 2;
            int ty = btn->base.y + 17;
            ChFontDrawTextClipped(c, g_SheetUI.font, (char*)btn->label, tx, ty, fg, &clip);
            if (btn->iconId == ICON_BOLD) {
                ChFontDrawTextClipped(c, g_SheetUI.font, (char*)btn->label, tx + 1, ty, fg, &clip);
            }
            break;
        }
    }
}

static void RibbonBtnPaint(ChWidget* wid, ChWindow* win) {
    SheetRibbonBtn* btn = (SheetRibbonBtn*)wid;
    bool isBoldActive = false;
    SheetCell* actCell = NULL;
    if (g_SheetUI.grid) {
        actCell = SheetModelGetActiveCell(&g_SheetUI.workbook, g_SheetUI.grid->activeCol, g_SheetUI.grid->activeRow);
        SheetTab* tab = SheetModelGetActiveTab(&g_SheetUI.workbook);
        if (btn->iconId == ICON_BOLD && actCell && (actCell->format & CELL_FMT_BOLD)) isBoldActive = true;
        else if (btn->iconId == ICON_ITALIC && actCell && (actCell->format & CELL_FMT_ITALIC)) isBoldActive = true;
        else if (btn->iconId == ICON_UNDERLINE && actCell && (actCell->format & CELL_FMT_UNDERLINE)) isBoldActive = true;
        else if (btn->iconId == ICON_WRAP && actCell && (actCell->format & CELL_FMT_WRAP)) isBoldActive = true;
        else if (btn->iconId == ICON_PAINT && g_SheetUI.fmtPainterActive) isBoldActive = true;
        else if (btn->iconId == ICON_FILTER && tab && tab->filterActive) isBoldActive = true;
    }

    uint32_t bg;
    uint32_t border;
    uint32_t textColor;

    if (isBoldActive) {
        bg = wid->clicked ? 0xFFBDD7EE : (wid->hover ? 0xFFCCE3FA : 0xFFD8E8F8);
        border = 0xFF107C41;
        textColor = 0xFF0D5F32;
    } else {
        bg = wid->clicked ? 0xFFE2E7EB : (wid->hover ? 0xFFEDF2F7 : 0xFFFFFFFF);
        border = wid->hover ? COLOR_FORMULA_FX : COLOR_RIBBON_BORDER;
        textColor = 0xFF3C4043;
    }

    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, bg);
    ChDrawRectUnfilled(win->canv, wid->x, wid->y, wid->w, wid->h, border);
    DrawRibbonIcon(win, btn, textColor, actCell);
}

static void RibbonBtnMouse(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    (void)x; (void)y;
    SheetRibbonBtn* btn = (SheetRibbonBtn*)wid;
    bool needsRepaint = false;

    if (button == 1) {
        bool wasClicked = wid->clicked;
        if (!wasClicked) {
            wid->clicked = true;
            if (wid->ChPaintHandler) {
                wid->ChPaintHandler(wid, win);
                ChWindowUpdate(win, wid->x, wid->y, wid->w, wid->h, 0, 1);
            }
            if (btn->action) {
                btn->action();
            }
        }
        return;
    } else if (button == 0) {
        if (wid->clicked) {
            wid->clicked = false;
            needsRepaint = true;
        }
    }

    if (wid->hover != btn->prevHover) {
        btn->prevHover = wid->hover;
        needsRepaint = true;
        if (wid->hover && btn->tooltip && g_SheetUI.statusBar.ChPaintHandler) {
            SheetUISetStatus(&g_SheetUI, btn->tooltip);
            g_SheetUI.statusBar.ChPaintHandler(&g_SheetUI.statusBar, win);
            ChWindowUpdate(win, g_SheetUI.statusBar.x, g_SheetUI.statusBar.y,
                           g_SheetUI.statusBar.w, g_SheetUI.statusBar.h, 0, 1);
        }
    }

    if (needsRepaint && wid->ChPaintHandler) {
        wid->ChPaintHandler(wid, win);
        ChWindowUpdate(win, wid->x, wid->y, wid->w, wid->h, 0, 1);
    }
}

static SheetRibbonBtn* CreateRibbonBtn(ChWindow* win, int x, int y, int w, int h,
                                       uint8_t iconId, const char* label, const char* tooltip, void (*act)(void)) {
    SheetRibbonBtn* b = (SheetRibbonBtn*)malloc(sizeof(SheetRibbonBtn));
    if (!b) return NULL;
    memset(b, 0, sizeof(SheetRibbonBtn));
    b->base.x = x;
    b->base.y = y;
    b->base.w = w;
    b->base.h = h;
    b->base.visible = true;
    b->base.ChPaintHandler = RibbonBtnPaint;
    b->base.ChMouseEvent = RibbonBtnMouse;
    b->iconId = iconId;
    b->label = label;
    b->tooltip = tooltip;
    b->action = act;
    ChWindowAddWidget(win, (ChWidget*)b);
    return b;
}

/* -------------------------------------------------------------
 * Ribbon Bar Background Widget
 * ------------------------------------------------------------- */

static void RibbonBarPaint(ChWidget* wid, ChWindow* win) {
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, COLOR_RIBBON_BG);
    ChDrawHorizontalLine(win->canv, wid->x, wid->y + wid->h - 1, wid->w, COLOR_RIBBON_BORDER);
}

/* -------------------------------------------------------------
 * Formula Bar Widget
 * ------------------------------------------------------------- */

static void FormulaBarPaint(ChWidget* wid, ChWindow* win) {
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, COLOR_RIBBON_BG);
    ChDrawHorizontalLine(win->canv, wid->x, wid->y + wid->h - 1, wid->w, COLOR_FORMULA_BORDER);

    /* Coordinate Box / Name Box e.g. [ A1 ] */
    int coordW = 62;
    bool nbActive = g_SheetUI.nameBoxFocused;
    ChDrawRect(win->canv, wid->x + 6, wid->y + 2, coordW, wid->h - 4, nbActive ? 0xFFFFFDE7 : 0xFFFFFFFF);
    ChDrawRectUnfilled(win->canv, wid->x + 6, wid->y + 2, coordW, wid->h - 4, nbActive ? COLOR_FORMULA_FX : COLOR_FORMULA_BORDER);

    char coordStr[32];
    if (nbActive) {
        strncpy(coordStr, g_SheetUI.nameBoxBuf, sizeof(coordStr) - 1);
        coordStr[sizeof(coordStr) - 1] = '\0';
    } else {
        SheetCoordToString(g_SheetUI.grid->activeCol, g_SheetUI.grid->activeRow, coordStr, sizeof(coordStr));
    }
    ChFontSetSize(g_SheetUI.font, 13);
    ChRect nbClip = {wid->x + 8, wid->y + 2, coordW - 4, wid->h - 4};
    if (nbActive) {
        ChFontDrawTextClipped(win->canv, g_SheetUI.font, coordStr, wid->x + 10, wid->y + 17, 0xFF202124, &nbClip);
    } else {
        int64_t cW = ChFontGetWidth(g_SheetUI.font, coordStr);
        ChFontDrawText(win->canv, g_SheetUI.font, coordStr, wid->x + 6 + (coordW - (int)cW) / 2, wid->y + 17, 13, COLOR_FORMULA_FX);
    }

    /* fx indicator */
    int fxX = wid->x + 6 + coordW + 6;
    ChFontSetSize(g_SheetUI.font, 14);
    ChFontDrawText(win->canv, g_SheetUI.font, (char*)"fx", fxX, wid->y + 17, 14, 0xFF70757A);

    /* Formula input text box (or File Path Prompt when active) */
    int inputX = fxX + 22;
    int inputW = wid->w - (inputX - wid->x) - 8;
    bool isPrompt = (g_SheetUI.filePromptMode != 0);
    const char* activeStr = isPrompt ? g_SheetUI.filePromptBuf : g_SheetUI.formulaText;
    int activeCursor = isPrompt ? g_SheetUI.filePromptCursor : g_SheetUI.formulaCursor;
    bool showCursor = isPrompt || g_SheetUI.formulaFocused;

    ChDrawRect(win->canv, inputX, wid->y + 2, inputW, wid->h - 4, isPrompt ? 0xFFFFFDE7 : COLOR_FORMULA_BG);
    uint32_t boxBorder = showCursor ? COLOR_FORMULA_FX : COLOR_FORMULA_BORDER;
    ChDrawRectUnfilled(win->canv, inputX, wid->y + 2, inputW, wid->h - 4, boxBorder);

    /* Formula / Prompt text */
    ChFontSetSize(g_SheetUI.font, 13);
    ChRect clip = {inputX + 4, wid->y + 2, inputW - 8, wid->h - 4};
    ChFontDrawTextClipped(win->canv, g_SheetUI.font, (char*)activeStr, inputX + 6, wid->y + 17, 0xFF202124, &clip);

    /* Cursor if focused */
    if (showCursor) {
        int curPos = activeCursor;
        if (curPos < 0) curPos = 0;
        int len = (int)strlen(activeStr);
        if (curPos > len) curPos = len;

        char sub[SHEET_CELL_TEXT_LEN];
        if (curPos >= (int)sizeof(sub)) curPos = (int)sizeof(sub) - 1;
        memcpy(sub, (void*)activeStr, (size_t)curPos);
        sub[curPos] = '\0';

        ChFontSetSize(g_SheetUI.font, 13);
        int prefixW = (curPos > 0) ? (int)ChFontGetWidth(g_SheetUI.font, sub) : 0;
        int curX = inputX + 6 + prefixW;
        if (curX < inputX + inputW - 4) {
            ChDrawVerticalLine(win->canv, curX, wid->y + 5, wid->h - 10, COLOR_FORMULA_FX);
            ChDrawVerticalLine(win->canv, curX + 1, wid->y + 5, wid->h - 10, COLOR_FORMULA_FX);
        }
    }
}

static bool IsPointInWidget(const ChWidget* w, int rx, int ry) {
    return w && w->visible && rx > w->x && rx < w->x + w->w && ry > w->y && ry < w->y + w->h;
}

static bool IsOverlayHit(ChWindow* win, int screenX, int screenY) {
    if (!win || !win->info) return false;
    int rx = screenX - win->info->x;
    int ry = screenY - win->info->y;
    if (g_SheetUI.ribbonMenuMode != 0 && IsPointInWidget(&g_SheetUI.ribbonMenu, rx, ry)) return true;
    if (g_SheetUI.ctxMenuOpen && IsPointInWidget(&g_SheetUI.ctxMenu, rx, ry)) return true;
    if (g_SheetUI.formulaPopupOpen && IsPointInWidget(&g_SheetUI.formulaPopup, rx, ry)) return true;
    return false;
}

static bool GridPreMouseCallback(SheetGridWidget* grid, ChWindow* win, int screenX, int screenY) {
    (void)grid;
    return IsOverlayHit(win, screenX, screenY);
}

static void FormulaBarMouseEvent(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    if (IsOverlayHit(win, x, y)) return;
    (void)y;
    if (button == 1) {
        if (!win || !win->info) return;

        g_SheetUI.formulaFocused = true;
        if (g_SheetUI.tabRenaming) {
            SheetModelRenameTab(&g_SheetUI.workbook, g_SheetUI.renamingTabIdx, g_SheetUI.renameBuffer);
            g_SheetUI.tabRenaming = false;
        }
        if (g_SheetUI.grid && g_SheetUI.grid->isEditing) {
            SheetGridCommitEdit(g_SheetUI.grid, win);
        }

        int winRelX = x - win->info->x;
        int coordW = 62;
        if (winRelX >= wid->x + 6 && winRelX <= wid->x + 6 + coordW) {
            g_SheetUI.formulaFocused = false;
            g_SheetUI.nameBoxFocused = true;
            SheetCoordToString(g_SheetUI.grid->activeCol, g_SheetUI.grid->activeRow,
                               g_SheetUI.nameBoxBuf, sizeof(g_SheetUI.nameBoxBuf));
            g_SheetUI.nameBoxCursor = (int)strlen(g_SheetUI.nameBoxBuf);
            if (wid->ChPaintHandler) wid->ChPaintHandler(wid, win);
            ChWindowUpdate(win, wid->x, wid->y, wid->w, wid->h, 0, 1);
            return;
        }
        g_SheetUI.nameBoxFocused = false;
        int fxX = wid->x + 6 + coordW + 6;
        int inputX = fxX + 22;
        int textStartX = inputX + 6;

        int len = (int)strlen(g_SheetUI.formulaText);
        if (winRelX <= textStartX) {
            g_SheetUI.formulaCursor = 0;
        } else {
            int clickOffset = winRelX - textStartX;
            ChFontSetSize(g_SheetUI.font, 13);

            char prefix[SHEET_CELL_TEXT_LEN];
            int prevW = 0;
            g_SheetUI.formulaCursor = len;

            for (int i = 1; i <= len; i++) {
                memcpy(prefix, g_SheetUI.formulaText, i);
                prefix[i] = '\0';
                int curW = (int)ChFontGetWidth(g_SheetUI.font, prefix);
                if (clickOffset < curW) {
                    int mid = prevW + (curW - prevW) / 2;
                    if (clickOffset < mid) {
                        g_SheetUI.formulaCursor = i - 1;
                    } else {
                        g_SheetUI.formulaCursor = i;
                    }
                    break;
                }
                prevW = curW;
            }
        }

        if (wid->ChPaintHandler) wid->ChPaintHandler(wid, win);
        ChWindowUpdate(win, wid->x, wid->y, wid->w, wid->h, 0, 1);
    }
}

/* -------------------------------------------------------------
 * Bottom Tab Strip Widget
 * ------------------------------------------------------------- */

static int GetTabWidth(int tabCount, int stripW) {
    int maxAvail = stripW - 44;
    int tabW = 80;
    if (tabCount > 0 && tabCount * (tabW + 4) > maxAvail) {
        tabW = (maxAvail / tabCount) - 4;
        if (tabW < 48) tabW = 48;
    }
    return tabW;
}

static void TabStripPaint(ChWidget* wid, ChWindow* win) {
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, COLOR_TAB_BAR_BG);
    ChDrawHorizontalLine(win->canv, wid->x, wid->y, wid->w, COLOR_FORMULA_BORDER);

    SheetWorkbook* wb = &g_SheetUI.workbook;
    int curX = wid->x + 8;
    int tabW = GetTabWidth(wb->tabCount, wid->w);
    int tabH = wid->h - 4;

    for (int i = 0; i < wb->tabCount; i++) {
        bool isActive = (i == wb->activeTab);
        bool isRenaming = (g_SheetUI.tabRenaming && i == g_SheetUI.renamingTabIdx);
        uint32_t bg = isRenaming ? 0xFFFFFFFF : (isActive ? COLOR_TAB_ACTIVE_BG : COLOR_TAB_INACTIVE_BG);
        ChDrawRect(win->canv, curX, wid->y + 2, tabW, tabH, bg);
        ChDrawRectUnfilled(win->canv, curX, wid->y + 2, tabW, tabH, isRenaming ? COLOR_FORMULA_FX : COLOR_FORMULA_BORDER);

        if ((isActive || wb->tabs[i].tabColor != 0) && !isRenaming) {
            uint32_t barCol = wb->tabs[i].tabColor ? wb->tabs[i].tabColor : COLOR_FORMULA_FX;
            ChDrawHorizontalLine(win->canv, curX, wid->y + 2, tabW, barCol);
            ChDrawHorizontalLine(win->canv, curX, wid->y + 3, tabW, barCol);
        }

        ChFontSetSize(g_SheetUI.font, 12);
        if (isRenaming) {
            int tx = curX + 6;
            ChRect clip = {curX + 2, wid->y + 2, tabW - 4, tabH};
            ChFontDrawTextClipped(win->canv, g_SheetUI.font, g_SheetUI.renameBuffer, tx, wid->y + 16, 0xFF202124, &clip);

            char sub[SHEET_TAB_NAME_LEN];
            int cpos = g_SheetUI.renameCursor;
            if (cpos < 0) cpos = 0;
            if (cpos > (int)strlen(g_SheetUI.renameBuffer)) cpos = (int)strlen(g_SheetUI.renameBuffer);
            memcpy(sub, g_SheetUI.renameBuffer, cpos);
            sub[cpos] = '\0';
            int64_t curOffset = ChFontGetWidth(g_SheetUI.font, sub);
            int cx = tx + (int)curOffset;
            if (cx < curX + tabW - 4) {
                ChDrawVerticalLine(win->canv, cx, wid->y + 5, tabH - 6, COLOR_FORMULA_FX);
                ChDrawVerticalLine(win->canv, cx + 1, wid->y + 5, tabH - 6, COLOR_FORMULA_FX);
            }
        } else {
            bool showClose = (isActive && wb->tabCount > 1);
            int labelAreaW = showClose ? (tabW - 14) : tabW;
            int64_t tw = ChFontGetWidth(g_SheetUI.font, wb->tabs[i].name);
            int tx = curX + (labelAreaW - (int)tw) / 2;
            if (tx < curX + 4) tx = curX + 4;
            uint32_t textColor = isActive ? COLOR_FORMULA_FX : 0xFF5F6368;
            ChRect tclip = {curX + 2, wid->y + 2, labelAreaW - 2, tabH};
            ChFontDrawTextClipped(win->canv, g_SheetUI.font, wb->tabs[i].name, tx, wid->y + 16, textColor, &tclip);
            if (showClose) {
                ChFontDrawText(win->canv, g_SheetUI.font, (char*)"x", curX + tabW - 12, wid->y + 15, 11, 0xFF5F6368);
            }
        }

        curX += tabW + 4;
    }

    /* [+] Add sheet button */
    if (wb->tabCount < SHEET_MAX_TABS) {
        int addW = 24;
        ChDrawRect(win->canv, curX, wid->y + 2, addW, tabH, COLOR_TAB_INACTIVE_BG);
        ChDrawRectUnfilled(win->canv, curX, wid->y + 2, addW, tabH, COLOR_FORMULA_BORDER);
        ChFontSetSize(g_SheetUI.font, 14);
        ChFontDrawText(win->canv, g_SheetUI.font, (char*)"+", curX + 7, wid->y + 17, 14, COLOR_FORMULA_FX);
    }
}

static void TabStripMouseEvent(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    (void)y;
    if (button != 1 && button != 2) return;
    if (!win || !win->info) return;

    int localX = x - win->info->x - wid->x;
    SheetWorkbook* wb = &g_SheetUI.workbook;
    int curX = 8;
    int tabW = GetTabWidth(wb->tabCount, wid->w);
    size_t now = _KeGetSystemTimerTick();

    for (int i = 0; i < wb->tabCount; i++) {
        if (localX >= curX && localX < curX + tabW) {
            if (button == 2) {
                g_SheetUI.tabCtxIdx = i;
                int mw = 120, mh = 8 * 20 + 4;
                int rx = curX;
                if (rx + mw > win->info->width - 4) rx = win->info->width - mw - 4;
                int ry = wid->y - mh - 2;
                if (ry < 30) ry = 30;
                g_SheetUI.ribbonMenu.x = rx;
                g_SheetUI.ribbonMenu.y = ry;
                g_SheetUI.ribbonMenu.w = mw;
                g_SheetUI.ribbonMenu.h = mh;
                g_SheetUI.ribbonMenu.visible = true;
                g_SheetUI.ribbonMenuMode = 13;
                g_SheetUI.ribbonMenuHover = -1;
                SheetUIRefresh(&g_SheetUI);
                return;
            }
            if (g_SheetUI.tabRenaming) {
                if (g_SheetUI.renamingTabIdx == i) {
                    return;
                }
                SheetModelRenameTab(wb, g_SheetUI.renamingTabIdx, g_SheetUI.renameBuffer);
                g_SheetUI.tabRenaming = false;
            }

            /* Close 'x' button on active tab when >1 tab exists */
            if (i == wb->activeTab && wb->tabCount > 1 && localX >= curX + tabW - 15) {
                SheetModelDeleteTab(wb, i);
                SheetUISetStatus(&g_SheetUI, "Deleted sheet");
                SheetUISyncSelection(&g_SheetUI);
                SheetUIRefresh(&g_SheetUI);
                return;
            }

            /* Double-click check: same tab clicked within 500 ms */
            if (g_SheetUI.lastClickedTab == i && (now - g_SheetUI.lastTabClickTick < 500)) {
                g_SheetUI.tabRenaming = true;
                g_SheetUI.renamingTabIdx = i;
                strncpy(g_SheetUI.renameBuffer, wb->tabs[i].name, sizeof(g_SheetUI.renameBuffer) - 1);
                g_SheetUI.renameBuffer[sizeof(g_SheetUI.renameBuffer) - 1] = '\0';
                g_SheetUI.renameCursor = (int)strlen(g_SheetUI.renameBuffer);
                g_SheetUI.lastTabClickTick = 0;
                g_SheetUI.lastClickedTab = -1;
                SheetUISetStatus(&g_SheetUI, "Rename Sheet: Enter to commit, Esc to cancel");
                SheetUIRefresh(&g_SheetUI);
                return;
            }

            /* Single click on tab: switch tab */
            g_SheetUI.lastTabClickTick = now;
            g_SheetUI.lastClickedTab = i;
            SheetModelSwitchTab(wb, i);
            SheetUISyncSelection(&g_SheetUI);
            SheetUIRefresh(&g_SheetUI);
            return;
        }
        curX += tabW + 4;
    }

    /* Check [+] click */
    if (wb->tabCount < SHEET_MAX_TABS && localX >= curX && localX < curX + 24) {
        if (g_SheetUI.tabRenaming) {
            SheetModelRenameTab(wb, g_SheetUI.renamingTabIdx, g_SheetUI.renameBuffer);
            g_SheetUI.tabRenaming = false;
        }
        SheetModelAddTab(wb, NULL);
        SheetUISyncSelection(&g_SheetUI);
        SheetUIRefresh(&g_SheetUI);
        return;
    }

    /* Click outside tabs */
    if (g_SheetUI.tabRenaming) {
        SheetModelRenameTab(wb, g_SheetUI.renamingTabIdx, g_SheetUI.renameBuffer);
        g_SheetUI.tabRenaming = false;
        SheetUISyncSelection(&g_SheetUI);
        SheetUIRefresh(&g_SheetUI);
    }
}

/* -------------------------------------------------------------
 * Bottom Status Bar Widget
 * ------------------------------------------------------------- */

static void StatusBarPaint(ChWidget* wid, ChWindow* win) {
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, COLOR_STATUS_BG);

    /* Left message */
    ChFontSetSize(g_SheetUI.font, 12);
    ChFontDrawText(win->canv, g_SheetUI.font, g_SheetUI.statusMsg, wid->x + 10, wid->y + 16, 12, COLOR_STATUS_TEXT);

    /* Right live statistics (SUM, AVG, MIN, MAX, COUNT) */
    char statsBuf[128];
    if (g_SheetUI.activeStats.numCount > 0) {
        char sumStr[20], avgStr[20], minStr[20], maxStr[20];
        SheetFormatNumber(g_SheetUI.activeStats.sum, sumStr, sizeof(sumStr));
        SheetFormatNumber(g_SheetUI.activeStats.avg, avgStr, sizeof(avgStr));
        SheetFormatNumber(g_SheetUI.activeStats.min, minStr, sizeof(minStr));
        SheetFormatNumber(g_SheetUI.activeStats.max, maxStr, sizeof(maxStr));
        snprintf(statsBuf, sizeof(statsBuf), "SUM:%s  AVG:%s  MIN:%s  MAX:%s  CNT:%d",
                 sumStr, avgStr, minStr, maxStr, g_SheetUI.activeStats.count);
    } else if (g_SheetUI.activeStats.count > 0) {
        snprintf(statsBuf, sizeof(statsBuf), "COUNT: %d", g_SheetUI.activeStats.count);
    } else {
        snprintf(statsBuf, sizeof(statsBuf), "Ready");
    }

    int64_t sW = ChFontGetWidth(g_SheetUI.font, statsBuf);
    int sX = wid->x + wid->w - (int)sW - 12;
    if (sX > wid->x + 150) {
        ChFontDrawText(win->canv, g_SheetUI.font, statsBuf, sX, wid->y + 16, 12, COLOR_STATUS_TEXT);
    }
}

/* -------------------------------------------------------------
 * UI Synchronization & Lifecycle
 * ------------------------------------------------------------- */

static void GridSelectionCallback(SheetGridWidget* grid, ChWindow* win) {
    (void)win;
    g_SheetUI.formulaFocused = false;
    g_SheetUI.nameBoxFocused = false;
    if (g_SheetUI.filePromptMode != 0) {
        g_SheetUI.filePromptMode = 0;
        SheetUISetStatus(&g_SheetUI, "Ready");
    }
    if (g_SheetUI.ctxMenuOpen) {
        g_SheetUI.ctxMenuOpen = false;
        g_SheetUI.ctxMenu.visible = false;
    }
    if (g_SheetUI.ribbonMenuMode != 0) {
        CloseRibbonMenu();
        SheetUIRefresh(&g_SheetUI);
    }
    if (g_SheetUI.formulaPopupOpen) {
        g_SheetUI.formulaPopupOpen = false;
        g_SheetUI.formulaPopup.visible = false;
        SheetUIRefresh(&g_SheetUI);
    }
    if (g_SheetUI.fmtPainterActive && grid) {
        g_SheetUI.fmtPainterActive = false;
        SheetModelPushUndo(&g_SheetUI.workbook, &grid->selRange);
        SheetModelSetRangeFormat(&g_SheetUI.workbook, &grid->selRange, 0xFFFF, false);
        SheetModelSetRangeFormat(&g_SheetUI.workbook, &grid->selRange, g_SheetUI.fmtPainterFormat, true);
        SheetModelSetRangeNumFormat(&g_SheetUI.workbook, &grid->selRange, g_SheetUI.fmtPainterNumFmt);
        SheetModelSetRangeBorders(&g_SheetUI.workbook, &grid->selRange, g_SheetUI.fmtPainterBorders, g_SheetUI.fmtPainterBdrCol);
        if (g_SheetUI.fmtPainterFontSize > 0) {
            SheetModelSetRangeFontSize(&g_SheetUI.workbook, &grid->selRange, 0, g_SheetUI.fmtPainterFontSize);
        }
        SheetModelSetRangeColors(&g_SheetUI.workbook, &grid->selRange, g_SheetUI.fmtPainterBg, g_SheetUI.fmtPainterFg, true, true);
        SheetUISetStatus(&g_SheetUI, "Format applied");
        SheetUIRefresh(&g_SheetUI);
        return;
    }
    bool hadRename = g_SheetUI.tabRenaming;
    if (g_SheetUI.tabRenaming) {
        SheetModelRenameTab(&g_SheetUI.workbook, g_SheetUI.renamingTabIdx, g_SheetUI.renameBuffer);
        g_SheetUI.tabRenaming = false;
    }
    SheetUISyncSelection(&g_SheetUI);
    if (g_SheetUI.formulaBar.ChPaintHandler) {
        g_SheetUI.formulaBar.ChPaintHandler(&g_SheetUI.formulaBar, g_SheetUI.window);
        ChWindowUpdate(g_SheetUI.window, g_SheetUI.formulaBar.x, g_SheetUI.formulaBar.y,
                       g_SheetUI.formulaBar.w, g_SheetUI.formulaBar.h, 0, 1);
    }
    if (hadRename && g_SheetUI.tabStrip.ChPaintHandler) {
        g_SheetUI.tabStrip.ChPaintHandler(&g_SheetUI.tabStrip, g_SheetUI.window);
        ChWindowUpdate(g_SheetUI.window, g_SheetUI.tabStrip.x, g_SheetUI.tabStrip.y,
                       g_SheetUI.tabStrip.w, g_SheetUI.tabStrip.h, 0, 1);
    }
    if (g_SheetUI.statusBar.ChPaintHandler) {
        g_SheetUI.statusBar.ChPaintHandler(&g_SheetUI.statusBar, g_SheetUI.window);
        ChWindowUpdate(g_SheetUI.window, g_SheetUI.statusBar.x, g_SheetUI.statusBar.y,
                       g_SheetUI.statusBar.w, g_SheetUI.statusBar.h, 0, 1);
    }

    /* Update B, U, and font size stepper label to reflect active cell's state */
    SyncFontSizeLabel();
    SheetCell* actCell = SheetModelGetActiveCell(&g_SheetUI.workbook, g_SheetUI.grid->activeCol, g_SheetUI.grid->activeRow);
    for (int i = 0; i < g_SheetUI.buttonCount; i++) {
        SheetRibbonBtn* b = g_SheetUI.buttons[i];
        if (!b || !b->label) continue;
        if (b->label == g_SheetUI.fontSizeLabel) {
            if (b->base.ChPaintHandler) {
                b->base.ChPaintHandler((ChWidget*)b, g_SheetUI.window);
                ChWindowUpdate(g_SheetUI.window, b->base.x, b->base.y, b->base.w, b->base.h, 0, 1);
            }
            continue;
        }
        bool want = false;
        if (strcmp(b->label, "B") == 0) want = (actCell && (actCell->format & CELL_FMT_BOLD));
        else if (strcmp(b->label, "I") == 0) want = (actCell && (actCell->format & CELL_FMT_ITALIC));
        else if (strcmp(b->label, "U") == 0) want = (actCell && (actCell->format & CELL_FMT_UNDERLINE));
        else if (strcmp(b->label, "Wrap") == 0) want = (actCell && (actCell->format & CELL_FMT_WRAP));
        else continue;
        if (b->base.clicked != want) {
            b->base.clicked = want;
            if (b->base.ChPaintHandler) {
                b->base.ChPaintHandler((ChWidget*)b, g_SheetUI.window);
                ChWindowUpdate(g_SheetUI.window, b->base.x, b->base.y, b->base.w, b->base.h, 0, 1);
            }
        }
    }
}


void SheetUISyncSelection(SheetUI* ui) {
    if (!ui || !ui->grid) return;
    SheetCell* cell = SheetModelGetActiveCell(&ui->workbook, ui->grid->activeCol, ui->grid->activeRow);
    if (cell) {
        strncpy(ui->formulaText, SheetCellRaw(cell), sizeof(ui->formulaText) - 1);
        ui->formulaText[sizeof(ui->formulaText) - 1] = '\0';
    } else {
        ui->formulaText[0] = '\0';
    }
    ui->formulaCursor = (int)strlen(ui->formulaText);

    /* Compute stats for current range */
    SheetTab* tab = SheetModelGetActiveTab(&ui->workbook);
    if (tab) {
        SheetComputeStats(tab, &ui->grid->selRange, &ui->activeStats);
    }
}

void SheetUISetStatus(SheetUI* ui, const char* msg) {
    if (!ui || !msg) return;
    strncpy(ui->statusMsg, msg, sizeof(ui->statusMsg) - 1);
    ui->statusMsg[sizeof(ui->statusMsg) - 1] = '\0';
}

/* Shared DRY inline text-buffer key editor (used by tab rename, formula bar, and file prompt) */
static int EditLineBufferKey(char* buf, int bufCap, int* cursor, int keycode, char ascii) {
    int len = (int)strlen(buf);
    if (*cursor < 0) *cursor = 0;
    if (*cursor > len) *cursor = len;

    if (keycode == SHEET_KEY_ENTER_STD || ascii == '\n' || ascii == '\r') return 1;
    if (keycode == KEY_ESCAPE || keycode == SHEET_KEY_ESC_STD) return 2;
    if (keycode == SHEET_KEY_LEFT_EXT || keycode == KEY_LEFT) {
        if (*cursor > 0) { (*cursor)--; return 3; }
        return 0;
    }
    if (keycode == SHEET_KEY_RIGHT_EXT || keycode == KEY_RIGHT) {
        if (*cursor < len) { (*cursor)++; return 3; }
        return 0;
    }
    if (keycode == SHEET_KEY_HOME_EXT || keycode == KEY_HOME) {
        if (*cursor != 0) { *cursor = 0; return 3; }
        return 0;
    }
    if (keycode == SHEET_KEY_END_EXT || keycode == KEY_END) {
        if (*cursor != len) { *cursor = len; return 3; }
        return 0;
    }
    if (keycode == SHEET_KEY_DEL_EXT || keycode == KEY_DELETE) {
        if (*cursor < len) {
            memmove(&buf[*cursor], &buf[*cursor + 1], (size_t)(len - *cursor));
            return 3;
        }
        return 0;
    }
    if (keycode == SHEET_KEY_BS_STD || ascii == '\b') {
        if (*cursor > 0) {
            memmove(&buf[*cursor - 1], &buf[*cursor], (size_t)(len - *cursor + 1));
            (*cursor)--;
            return 3;
        }
        return 0;
    }
    if (ascii >= 32 && ascii <= 126 && len < bufCap - 1) {
        memmove(&buf[*cursor + 1], &buf[*cursor], (size_t)(len - *cursor + 1));
        buf[*cursor] = ascii;
        (*cursor)++;
        return 3;
    }
    return 0;
}

bool SheetUIHandleKey(SheetUI* ui, int keycode, char ascii, bool ctrlHeld) {
    if (!ui) return false;

    if (ui->ctxMenuOpen && (keycode == KEY_ESCAPE || keycode == SHEET_KEY_ESC_STD)) {
        ui->ctxMenuOpen = false;
        ui->ctxMenu.visible = false;
        SheetUIRefresh(ui);
        return true;
    }
    if (ui->ribbonMenuMode != 0 && (keycode == KEY_ESCAPE || keycode == SHEET_KEY_ESC_STD)) {
        CloseRibbonMenu();
        SheetUIRefresh(ui);
        return true;
    }

    if (ui->nameBoxFocused) {
        int act = EditLineBufferKey(ui->nameBoxBuf, sizeof(ui->nameBoxBuf), &ui->nameBoxCursor, keycode, ascii);
        if (act == 1) {
            ui->nameBoxFocused = false;
            char* eq = strchr(ui->nameBoxBuf, '=');
            SheetRange rng;
            int sc = -1, sr = -1;
            if (eq && eq > ui->nameBoxBuf) {
                *eq = '\0';
                const char* rhs = eq + 1;
                if (SheetParseRange(rhs, &rng)) {
                    SheetModelDefineName(&ui->workbook, ui->nameBoxBuf, ui->workbook.activeTab, &rng);
                    SheetUISetStatus(ui, "Named range defined");
                } else if (SheetParseCellRef(rhs, &sc, &sr) > 0) {
                    SheetRange srng = {sc, sr, sc, sr};
                    SheetModelDefineName(&ui->workbook, ui->nameBoxBuf, ui->workbook.activeTab, &srng);
                    SheetUISetStatus(ui, "Named cell defined");
                } else {
                    SheetUISetStatus(ui, "Invalid range for name");
                }
            } else if (SheetParseRange(ui->nameBoxBuf, &rng)) {
                ui->grid->activeCol = rng.startCol;
                ui->grid->activeRow = rng.startRow;
                ui->grid->anchorCol = rng.startCol;
                ui->grid->anchorRow = rng.startRow;
                ui->grid->selRange = rng;
                SheetUISyncSelection(ui);
            } else if (SheetParseCellRef(ui->nameBoxBuf, &sc, &sr) > 0) {
                ui->grid->activeCol = sc;
                ui->grid->activeRow = sr;
                ui->grid->anchorCol = sc;
                ui->grid->anchorRow = sr;
                ui->grid->selRange.startCol = sc;
                ui->grid->selRange.endCol = sc;
                ui->grid->selRange.startRow = sr;
                ui->grid->selRange.endRow = sr;
                SheetUISyncSelection(ui);
            } else {
                const SheetNamedRange* nr = SheetModelFindName(&ui->workbook, ui->nameBoxBuf);
                if (nr) {
                    SheetModelSwitchTab(&ui->workbook, nr->tabIdx);
                    ui->grid->activeCol = nr->range.startCol;
                    ui->grid->activeRow = nr->range.startRow;
                    ui->grid->selRange = nr->range;
                    SheetUISyncSelection(ui);
                } else {
                    SheetUISetStatus(ui, "Invalid cell/range reference");
                }
            }
            SheetUIRefresh(ui);
        } else if (act == 2) {
            ui->nameBoxFocused = false;
            SheetUIRefresh(ui);
        } else if (act == 3 && ui->formulaBar.ChPaintHandler) {
            ui->formulaBar.ChPaintHandler(&ui->formulaBar, ui->window);
            ChWindowUpdate(ui->window, ui->formulaBar.x, ui->formulaBar.y, ui->formulaBar.w, ui->formulaBar.h, 0, 1);
        }
        return true;
    }

    if (ui->filePromptMode == 7) {
        if (ascii == 'y' || ascii == 'Y' || keycode == SHEET_KEY_ENTER_STD || ascii == '\n' || ascii == '\r') {
            int pa = ui->pendingDirtyAction;
            ui->filePromptMode = 0;
            ui->pendingDirtyAction = 0;
            ui->workbook.isDirty = false;
            if (pa == 1) ExecuteNewWorkbook();
            else if (pa == 2) ExecuteOpenPrompt();
            else if (pa == 3) {
                SheetModelFreeHistory();
                SheetModelDestroy(&ui->workbook);
                ChWindowCloseWindow(ui->window);
            }
            return true;
        } else if (ascii == 's' || ascii == 'S') {
            ui->filePromptMode = 0;
            ui->pendingDirtyAction = 0;
            ActionSave();
            return true;
        } else if (keycode == KEY_ESCAPE || keycode == SHEET_KEY_ESC_STD || ascii == 'n' || ascii == 'N') {
            ui->filePromptMode = 0;
            ui->pendingDirtyAction = 0;
            SheetUISetStatus(ui, "Cancelled");
            SheetUIRefresh(ui);
            return true;
        }
        return true;
    }

    if (ui->filePromptMode != 0) {
        int act = EditLineBufferKey(ui->filePromptBuf, sizeof(ui->filePromptBuf), &ui->filePromptCursor, keycode, ascii);
        if (act == 1) {
            int mode = ui->filePromptMode;
            ui->filePromptMode = 0;
            if (mode == 1) {
                if (SheetFSLoadWorkbook(&ui->workbook, ui->filePromptBuf)) {
                    char msg[80];
                    snprintf(msg, sizeof(msg), "Loaded %s", ui->workbook.filepath);
                    SheetUISetStatus(ui, msg);
                } else {
                    SheetUISetStatus(ui, "Failed to open file");
                }
            } else if (mode == 2) {
                if (SheetFSSaveWorkbook(&ui->workbook, ui->filePromptBuf)) {
                    char msg[80];
                    snprintf(msg, sizeof(msg), "Saved to %s", ui->workbook.filepath);
                    SheetUISetStatus(ui, msg);
                } else {
                    SheetUISetStatus(ui, "Failed to save file");
                }
            } else if (mode == 3) {
                strncpy(ui->findQuery, ui->filePromptBuf, sizeof(ui->findQuery) - 1);
                ui->findQuery[sizeof(ui->findQuery) - 1] = '\0';
                int fc = -1, fr = -1;
                if (SheetModelFindNext(&ui->workbook, ui->findQuery, ui->grid->activeCol, ui->grid->activeRow, &fc, &fr)) {
                    ui->grid->activeCol = fc;
                    ui->grid->activeRow = fr;
                    ui->grid->selRange.startCol = fc;
                    ui->grid->selRange.endCol = fc;
                    ui->grid->selRange.startRow = fr;
                    ui->grid->selRange.endRow = fr;
                    SheetUISetStatus(ui, "Match found");
                } else {
                    SheetUISetStatus(ui, "No match found");
                }
            } else if (mode == 4) {
                strncpy(ui->findQuery, ui->filePromptBuf, sizeof(ui->findQuery) - 1);
                ui->findQuery[sizeof(ui->findQuery) - 1] = '\0';
                ui->filePromptMode = 5;
                strncpy(ui->filePromptBuf, ui->replaceQuery, sizeof(ui->filePromptBuf) - 1);
                ui->filePromptBuf[sizeof(ui->filePromptBuf) - 1] = '\0';
                ui->filePromptCursor = (int)strlen(ui->filePromptBuf);
                SheetUISetStatus(ui, "Replace Step 2 (Replace with): Enter to replace all");
                SheetUIRefresh(ui);
                return true;
            } else if (mode == 5) {
                strncpy(ui->replaceQuery, ui->filePromptBuf, sizeof(ui->replaceQuery) - 1);
                ui->replaceQuery[sizeof(ui->replaceQuery) - 1] = '\0';
                int cnt = SheetModelReplaceAll(&ui->workbook, ui->findQuery, ui->replaceQuery);
                char msg[64];
                snprintf(msg, sizeof(msg), "Replaced %d occurrence(s)", cnt);
                SheetUISetStatus(ui, msg);
            } else if (mode == 6) {
                SheetModelApplyFilter(&ui->workbook, ui->grid->activeCol, ui->filePromptBuf);
                SheetUISetStatus(ui, ui->filePromptBuf[0] ? "Filter applied" : "Filter cleared");
            } else if (mode == 8) {
                if (ui->filePromptBuf[0]) {
                    SheetModelAddValRule(&ui->workbook, &ui->grid->selRange, ui->filePromptBuf);
                    SheetUISetStatus(ui, "Validation dropdown added");
                } else {
                    SheetModelClearValRules(&ui->workbook, &ui->grid->selRange);
                    SheetUISetStatus(ui, "Validation cleared");
                }
            } else if (mode == 9) {
                ui->goalTargetVal = strtod(ui->filePromptBuf, NULL);
                ui->filePromptMode = 10;
                ui->filePromptBuf[0] = '\0';
                ui->filePromptCursor = 0;
                SheetUISetStatus(ui, "Goal Seek Step 2 (By changing cell, e.g. B2): Enter");
                SheetUIRefresh(ui);
                return true;
            } else if (mode == 10) {
                int ic = -1, ir = -1;
                if (SheetParseCellRef(ui->filePromptBuf, &ic, &ir) > 0) {
                    bool ok = SheetEvalGoalSeek(&ui->workbook, ui->grid->activeCol, ui->grid->activeRow,
                                                ui->goalTargetVal, ic, ir);
                    SheetUISetStatus(ui, ok ? "Goal Seek converged" : "Goal Seek finished (approx)");
                } else {
                    SheetUISetStatus(ui, "Invalid changing cell ref");
                }
            } else if (mode == 11 || mode == 12 || mode == 13) {
                const char* path = ui->filePromptBuf;
                if (!path[0]) {
                    SheetUISetStatus(ui, "Export cancelled (empty path)");
                } else {
                    bool ok = false;
                    const char* kind = "";
                    if (mode == 11) { ok = SheetFSExportHTML(&ui->workbook, path); kind = "HTML"; }
                    else if (mode == 12) { ok = SheetFSExportMarkdown(&ui->workbook, path); kind = "MD"; }
                    else { ok = SheetFSExportPDF(&ui->workbook, path); kind = "PDF"; }
                    char msg[160];
                    if (ok) snprintf(msg, sizeof(msg), "Exported %s", path);
                    else snprintf(msg, sizeof(msg), "%s export failed", kind);
                    SheetUISetStatus(ui, msg);
                }
            }
            SheetUISyncSelection(ui);
            SheetUIRefresh(ui);
        } else if (act == 2) {
            ui->filePromptMode = 0;
            SheetUISetStatus(ui, "Ready");
            SheetUIRefresh(ui);
        } else if (act == 3 && ui->formulaBar.ChPaintHandler) {
            ui->formulaBar.ChPaintHandler(&ui->formulaBar, ui->window);
            ChWindowUpdate(ui->window, ui->formulaBar.x, ui->formulaBar.y, ui->formulaBar.w, ui->formulaBar.h, 0, 1);
        }
        return true;
    }

    if (ctrlHeld && !ui->tabRenaming && !ui->formulaFocused && !(ui->grid && ui->grid->isEditing)) {
        if (ascii == 'c' || ascii == 'C' || keycode == 0x2E) {
            SheetGridCopySelection(ui->grid);
            SheetUISetStatus(ui, "Copied");
            if (ui->statusBar.ChPaintHandler) {
                ui->statusBar.ChPaintHandler(&ui->statusBar, ui->window);
                ChWindowUpdate(ui->window, ui->statusBar.x, ui->statusBar.y, ui->statusBar.w, ui->statusBar.h, 0, 1);
            }
            return true;
        } else if (ascii == 'x' || ascii == 'X' || keycode == 0x2D) {
            SheetGridCutSelection(ui->grid, ui->window);
            SheetUISetStatus(ui, "Cut");
            if (ui->statusBar.ChPaintHandler) {
                ui->statusBar.ChPaintHandler(&ui->statusBar, ui->window);
                ChWindowUpdate(ui->window, ui->statusBar.x, ui->statusBar.y, ui->statusBar.w, ui->statusBar.h, 0, 1);
            }
            return true;
        } else if (ascii == 'v' || ascii == 'V' || keycode == 0x2F) {
            SheetGridPasteSelection(ui->grid, ui->window, false);
            SheetUISetStatus(ui, "Pasted");
            if (ui->statusBar.ChPaintHandler) {
                ui->statusBar.ChPaintHandler(&ui->statusBar, ui->window);
                ChWindowUpdate(ui->window, ui->statusBar.x, ui->statusBar.y, ui->statusBar.w, ui->statusBar.h, 0, 1);
            }
            return true;
        } else if (ascii == 'z' || ascii == 'Z' || keycode == 0x2C) {
            if (SheetModelUndo(&ui->workbook)) {
                SheetUISetStatus(ui, "Undo");
                SheetUISyncSelection(ui);
                SheetUIRefresh(ui);
            }
            return true;
        } else if (ascii == 'y' || ascii == 'Y' || keycode == 0x15) {
            if (SheetModelRedo(&ui->workbook)) {
                SheetUISetStatus(ui, "Redo");
                SheetUISyncSelection(ui);
                SheetUIRefresh(ui);
            }
            return true;
        } else if (ascii == 's' || ascii == 'S' || keycode == 0x1F) {
            ActionSave();
            return true;
        } else if (ascii == 'b' || ascii == 'B' || keycode == 0x30) {
            ActionBold();
            return true;
        } else if (ascii == 'f' || ascii == 'F' || keycode == 0x21) {
            ActionFindPrompt();
            return true;
        } else if (ascii == 'h' || ascii == 'H' || keycode == 0x23) {
            ActionReplacePrompt();
            return true;
        } else if (ascii == 'd' || ascii == 'D') {
            SheetRange sr = ui->grid->selRange;
            if (sr.endRow > sr.startRow) {
                SheetModelPushUndo(&ui->workbook, &sr);
                SheetTab* t = SheetModelGetActiveTab(&ui->workbook);
                for (int c = sr.startCol; c <= sr.endCol; c++) {
                    SheetCell* src = SheetTabGetCell(t, sr.startRow, c);
                    const char* raw = src ? SheetCellRaw(src) : "";
                    for (int r = sr.startRow + 1; r <= sr.endRow; r++) {
                        if (raw[0] == '=') {
                            char sh[SHEET_CELL_TEXT_LEN];
                            SheetRewriteFormulaRefs(raw, sh, sizeof(sh), 0, r - sr.startRow, false, -1, -1);
                            SheetModelSetCellText(&ui->workbook, c, r, sh);
                        } else {
                            SheetModelSetCellText(&ui->workbook, c, r, raw);
                        }
                    }
                }
                SheetUISetStatus(ui, "Filled down");
                SheetUISyncSelection(ui);
                SheetUIRefresh(ui);
            }
            return true;
        } else if (ascii == 'r' || ascii == 'R') {
            SheetRange sr = ui->grid->selRange;
            if (sr.endCol > sr.startCol) {
                SheetModelPushUndo(&ui->workbook, &sr);
                SheetTab* t = SheetModelGetActiveTab(&ui->workbook);
                for (int r = sr.startRow; r <= sr.endRow; r++) {
                    SheetCell* src = SheetTabGetCell(t, r, sr.startCol);
                    const char* raw = src ? SheetCellRaw(src) : "";
                    for (int c = sr.startCol + 1; c <= sr.endCol; c++) {
                        if (raw[0] == '=') {
                            char sh[SHEET_CELL_TEXT_LEN];
                            SheetRewriteFormulaRefs(raw, sh, sizeof(sh), c - sr.startCol, 0, false, -1, -1);
                            SheetModelSetCellText(&ui->workbook, c, r, sh);
                        } else {
                            SheetModelSetCellText(&ui->workbook, c, r, raw);
                        }
                    }
                }
                SheetUISetStatus(ui, "Filled right");
                SheetUISyncSelection(ui);
                SheetUIRefresh(ui);
            }
            return true;
        } else if (ascii == ';') {
            SheetModelSetCellText(&ui->workbook, ui->grid->activeCol, ui->grid->activeRow, "2026-12-11");
            SheetUISetStatus(ui, "Inserted date");
            SheetUISyncSelection(ui);
            SheetUIRefresh(ui);
            return true;
        } else if (ascii == '`' || ascii == '~') {
            ui->grid->showFormulas = !ui->grid->showFormulas;
            SheetUISetStatus(ui, ui->grid->showFormulas ? "Showing formulas" : "Showing values");
            SheetUIRefresh(ui);
            return true;
        } else if (ascii == ' ') {
            SheetTab* t = SheetModelGetActiveTab(&ui->workbook);
            ui->grid->selRange.startCol = ui->grid->activeCol;
            ui->grid->selRange.endCol = ui->grid->activeCol;
            ui->grid->selRange.startRow = 0;
            ui->grid->selRange.endRow = (t && t->maxUsedRow > 0) ? t->maxUsedRow : 99;
            SheetUISyncSelection(ui);
            SheetUIRefresh(ui);
            return true;
        }
    }
    if (!ctrlHeld && ChitralekhaKeyGetShift() && !ui->tabRenaming && !ui->formulaFocused && !(ui->grid && ui->grid->isEditing) && ascii == ' ') {
        SheetTab* t = SheetModelGetActiveTab(&ui->workbook);
        ui->grid->selRange.startRow = ui->grid->activeRow;
        ui->grid->selRange.endRow = ui->grid->activeRow;
        ui->grid->selRange.startCol = 0;
        ui->grid->selRange.endCol = (t && t->maxUsedCol > 0) ? t->maxUsedCol : 25;
        SheetUISyncSelection(ui);
        SheetUIRefresh(ui);
        return true;
    }

    if (ui->tabRenaming) {
        int len = (int)strlen(ui->renameBuffer);
        if (ui->renameCursor < 0) ui->renameCursor = 0;
        if (ui->renameCursor > len) ui->renameCursor = len;

        if (keycode == SHEET_KEY_ENTER_STD || ascii == '\n' || ascii == '\r') {
            SheetModelRenameTab(&ui->workbook, ui->renamingTabIdx, ui->renameBuffer);
            ui->tabRenaming = false;
            SheetUISetStatus(ui, "Ready");
            SheetUISyncSelection(ui);
            SheetUIRefresh(ui);
            return true;
        } else if (keycode == KEY_ESCAPE || keycode == SHEET_KEY_ESC_STD) {
            ui->tabRenaming = false;
            SheetUISetStatus(ui, "Ready");
            SheetUISyncSelection(ui);
            SheetUIRefresh(ui);
            return true;
        } else if (keycode == SHEET_KEY_LEFT_EXT || keycode == KEY_LEFT) {
            if (ui->renameCursor > 0) {
                ui->renameCursor--;
                if (ui->tabStrip.ChPaintHandler) ui->tabStrip.ChPaintHandler(&ui->tabStrip, ui->window);
                ChWindowUpdate(ui->window, ui->tabStrip.x, ui->tabStrip.y, ui->tabStrip.w, ui->tabStrip.h, 0, 1);
            }
            return true;
        } else if (keycode == SHEET_KEY_RIGHT_EXT || keycode == KEY_RIGHT) {
            if (ui->renameCursor < len) {
                ui->renameCursor++;
                if (ui->tabStrip.ChPaintHandler) ui->tabStrip.ChPaintHandler(&ui->tabStrip, ui->window);
                ChWindowUpdate(ui->window, ui->tabStrip.x, ui->tabStrip.y, ui->tabStrip.w, ui->tabStrip.h, 0, 1);
            }
            return true;
        } else if (keycode == SHEET_KEY_HOME_EXT || keycode == KEY_HOME) {
            if (ui->renameCursor != 0) {
                ui->renameCursor = 0;
                if (ui->tabStrip.ChPaintHandler) ui->tabStrip.ChPaintHandler(&ui->tabStrip, ui->window);
                ChWindowUpdate(ui->window, ui->tabStrip.x, ui->tabStrip.y, ui->tabStrip.w, ui->tabStrip.h, 0, 1);
            }
            return true;
        } else if (keycode == SHEET_KEY_END_EXT || keycode == KEY_END) {
            if (ui->renameCursor != len) {
                ui->renameCursor = len;
                if (ui->tabStrip.ChPaintHandler) ui->tabStrip.ChPaintHandler(&ui->tabStrip, ui->window);
                ChWindowUpdate(ui->window, ui->tabStrip.x, ui->tabStrip.y, ui->tabStrip.w, ui->tabStrip.h, 0, 1);
            }
            return true;
        } else if (keycode == SHEET_KEY_DEL_EXT || keycode == KEY_DELETE) {
            if (ui->renameCursor < len) {
                memmove(&ui->renameBuffer[ui->renameCursor],
                        &ui->renameBuffer[ui->renameCursor + 1],
                        len - ui->renameCursor);
                if (ui->tabStrip.ChPaintHandler) ui->tabStrip.ChPaintHandler(&ui->tabStrip, ui->window);
                ChWindowUpdate(ui->window, ui->tabStrip.x, ui->tabStrip.y, ui->tabStrip.w, ui->tabStrip.h, 0, 1);
            }
            return true;
        } else if (keycode == SHEET_KEY_BS_STD || ascii == '\b') {
            if (ui->renameCursor > 0) {
                memmove(&ui->renameBuffer[ui->renameCursor - 1],
                        &ui->renameBuffer[ui->renameCursor],
                        len - ui->renameCursor + 1);
                ui->renameCursor--;
                if (ui->tabStrip.ChPaintHandler) ui->tabStrip.ChPaintHandler(&ui->tabStrip, ui->window);
                ChWindowUpdate(ui->window, ui->tabStrip.x, ui->tabStrip.y, ui->tabStrip.w, ui->tabStrip.h, 0, 1);
            }
            return true;
        } else if (ascii >= 32 && ascii <= 126) {
            if (len < (int)sizeof(ui->renameBuffer) - 1) {
                memmove(&ui->renameBuffer[ui->renameCursor + 1],
                        &ui->renameBuffer[ui->renameCursor],
                        len - ui->renameCursor + 1);
                ui->renameBuffer[ui->renameCursor] = ascii;
                ui->renameCursor++;
                if (ui->tabStrip.ChPaintHandler) ui->tabStrip.ChPaintHandler(&ui->tabStrip, ui->window);
                ChWindowUpdate(ui->window, ui->tabStrip.x, ui->tabStrip.y, ui->tabStrip.w, ui->tabStrip.h, 0, 1);
            }
            return true;
        }
        return true;
    }

    if (keycode == KEY_F4) {
        char* buf = NULL;
        int cap = 0, *curPtr = NULL;
        if (GetActiveFormulaBuffer(ui, &buf, &cap, &curPtr, NULL)) {
            if (SheetToggleAbsRefAtCursor(buf, cap, curPtr)) {
                SheetUIRefresh(ui);
            }
            return true;
        }
    }

    if (ui->formulaPopupOpen && ui->formulaPopupCount > 0) {
        if (keycode == SHEET_KEY_UP_EXT || keycode == KEY_UP) {
            ui->formulaPopupSel = (ui->formulaPopupSel - 1 + ui->formulaPopupCount) % ui->formulaPopupCount;
            FormulaPopupPaint(&ui->formulaPopup, ui->window);
            ChWindowUpdate(ui->window, ui->formulaPopup.x, ui->formulaPopup.y, ui->formulaPopup.w, ui->formulaPopup.h, 0, 1);
            return true;
        } else if (keycode == SHEET_KEY_DOWN_EXT || keycode == KEY_DOWN) {
            ui->formulaPopupSel = (ui->formulaPopupSel + 1) % ui->formulaPopupCount;
            FormulaPopupPaint(&ui->formulaPopup, ui->window);
            ChWindowUpdate(ui->window, ui->formulaPopup.x, ui->formulaPopup.y, ui->formulaPopup.w, ui->formulaPopup.h, 0, 1);
            return true;
        } else if (keycode == SHEET_KEY_TAB_STD || keycode == KEY_TAB || ascii == '\t' ||
                   keycode == SHEET_KEY_ENTER_STD || ascii == '\n' || ascii == '\r') {
            ApplyFormulaPopupSelection(ui, ui->formulaPopupSel);
            return true;
        }
    }

    if (ui->formulaFocused) {
        int act = EditLineBufferKey(ui->formulaText, sizeof(ui->formulaText), &ui->formulaCursor, keycode, ascii);
        if (act == 1) {
            ui->formulaFocused = false;
            ui->formulaPopupOpen = false;
            ui->formulaPopup.visible = false;
            SheetModelSetCellText(&ui->workbook, ui->grid->activeCol, ui->grid->activeRow, ui->formulaText);
            SheetUISyncSelection(ui);
            SheetUIRefresh(ui);
        } else if (act == 2) {
            ui->formulaFocused = false;
            ui->formulaPopupOpen = false;
            ui->formulaPopup.visible = false;
            SheetUISyncSelection(ui);
            SheetUIRefresh(ui);
        } else if (act == 3) {
            bool wasOpen = ui->formulaPopupOpen;
            UpdateFormulaPopup(ui);
            if (wasOpen || ui->formulaPopupOpen) {
                SheetUIRefresh(ui);
            } else if (ui->formulaBar.ChPaintHandler) {
                ui->formulaBar.ChPaintHandler(&ui->formulaBar, ui->window);
                ChWindowUpdate(ui->window, ui->formulaBar.x, ui->formulaBar.y, ui->formulaBar.w, ui->formulaBar.h, 0, 1);
            }
        }
        return true;
    }

    bool wasEditing = (ui->grid && ui->grid->isEditing);
    bool wasPopup = ui->formulaPopupOpen;
    bool handled = SheetGridHandleKey(ui->grid, ui->window, keycode, ascii);
    if (handled) {
        if (ui->grid && ui->grid->isEditing) {
            strncpy(ui->formulaText, ui->grid->editBuffer, sizeof(ui->formulaText) - 1);
            ui->formulaText[sizeof(ui->formulaText) - 1] = '\0';
            ui->formulaCursor = ui->grid->editCursor;
            if (ui->formulaBar.ChPaintHandler) {
                ui->formulaBar.ChPaintHandler(&ui->formulaBar, ui->window);
                ChWindowUpdate(ui->window, ui->formulaBar.x, ui->formulaBar.y, ui->formulaBar.w, ui->formulaBar.h, 0, 1);
            }
        }
        bool nowFormula = (ui->grid && ui->grid->isEditing && ui->grid->editBuffer[0] == '=');
        if (nowFormula || wasPopup || (wasEditing && !ui->grid->isEditing)) {
            SheetUIRefresh(ui);
        }
    }
    return handled;
}

void SheetUITriggerAutoSum(SheetUI* ui) {
    if (!ui || !ui->grid) return;
    SheetGridWidget* g = ui->grid;
    SheetTab* tab = SheetModelGetActiveTab(&ui->workbook);
    if (!tab) return;

    int c = g->activeCol, r = g->activeRow;
    int startR = r - 1;
    while (startR >= 0) {
        SheetCell* cell = SheetTabGetCell(tab, startR, c);
        if (!cell || (cell->type != CELL_TYPE_NUMBER && cell->type != CELL_TYPE_FORMULA)) break;
        startR--;
    }
    startR++;

    char formula[SHEET_CELL_TEXT_LEN];
    if (startR <= r - 1) {
        char a[12], b[12];
        SheetCoordToString(c, startR, a, sizeof(a));
        SheetCoordToString(c, r - 1, b, sizeof(b));
        snprintf(formula, sizeof(formula), "=SUM(%s:%s)", a, b);
    } else {
        int startC = c - 1;
        while (startC >= 0) {
            SheetCell* cell = SheetTabGetCell(tab, r, startC);
            if (!cell || (cell->type != CELL_TYPE_NUMBER && cell->type != CELL_TYPE_FORMULA)) break;
            startC--;
        }
        startC++;
        if (startC <= c - 1) {
            char a[12], b[12];
            SheetCoordToString(startC, r, a, sizeof(a));
            SheetCoordToString(c - 1, r, b, sizeof(b));
            snprintf(formula, sizeof(formula), "=SUM(%s:%s)", a, b);
        } else {
            snprintf(formula, sizeof(formula), "=SUM(");
        }
    }
    SheetGridStartEdit(g, ui->window, formula);
    SheetUISetStatus(ui, "AutoSum");
    SheetUIRefresh(ui);
}

static const char* kCtxMenuItems[] = {
    "Cut",
    "Copy",
    "Paste",
    "Paste Values",
    "Insert Row",
    "Delete Row",
    "Insert Col",
    "Delete Col",
    "Merge / Unmerge",
    "Filter Column",
    "Find / Replace",
    "Data Validation",
    "Clear Validation",
    "Add Column Chart",
    "Add Line Chart",
    "Add Pie Chart",
    "Clear"
};
static const int kCtxMenuCount = 17;
static const int kCtxItemH = 20;
static const int kCtxMenuW = 148;

static void CtxMenuPaint(ChWidget* wid, ChWindow* win) {
    if (!g_SheetUI.ctxMenuOpen || !wid->visible) return;
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, 0xFFFFFFFF);
    ChDrawRectUnfilled(win->canv, wid->x, wid->y, wid->w, wid->h, 0xFFBDC1C6);
    ChFontSetSize(g_SheetUI.font, 12);
    for (int i = 0; i < kCtxMenuCount; i++) {
        int iy = wid->y + 2 + i * kCtxItemH;
        if (i == g_SheetUI.ctxMenuHover) {
            ChDrawRect(win->canv, wid->x + 2, iy, wid->w - 4, kCtxItemH, 0xFFE8F0FE);
        }
        ChFontDrawText(win->canv, g_SheetUI.font, (char*)kCtxMenuItems[i],
                       wid->x + 10, iy + 14, 12, 0xFF202124);
    }
}

static void CtxMenuMouseEvent(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    (void)x;
    if (!g_SheetUI.ctxMenuOpen || !win || !win->info) return;
    int ry = y - win->info->y;
    int idx = (ry - wid->y - 2) / kCtxItemH;
    if (idx >= 0 && idx < kCtxMenuCount && idx != g_SheetUI.ctxMenuHover) {
        g_SheetUI.ctxMenuHover = idx;
        CtxMenuPaint(wid, win);
        ChWindowUpdate(win, wid->x, wid->y, wid->w, wid->h, 0, 1);
    }
    if (button != 1) return;

    g_SheetUI.ctxMenuOpen = false;
    wid->visible = false;
    SheetGridWidget* grid = g_SheetUI.grid;

    if (idx == 0) SheetGridCutSelection(grid, win);
    else if (idx == 1) SheetGridCopySelection(grid);
    else if (idx == 2) SheetGridPasteSelection(grid, win, false);
    else if (idx == 3) SheetGridPasteSelection(grid, win, true);
    else if (idx == 4) SheetModelInsertRow(&g_SheetUI.workbook, grid->activeRow);
    else if (idx == 5) SheetModelDeleteRow(&g_SheetUI.workbook, grid->activeRow);
    else if (idx == 6) SheetModelInsertCol(&g_SheetUI.workbook, grid->activeCol);
    else if (idx == 7) SheetModelDeleteCol(&g_SheetUI.workbook, grid->activeCol);
    else if (idx == 8) ActionMerge();
    else if (idx == 9) { ActionFilterPrompt(); return; }
    else if (idx == 10) { ActionFindPrompt(); return; }
    else if (idx == 11) {
        g_SheetUI.filePromptMode = 8;
        const SheetValRule* curVr = SheetModelGetValRule(SheetModelGetActiveTab(&g_SheetUI.workbook), grid->activeRow, grid->activeCol);
        if (curVr) strncpy(g_SheetUI.filePromptBuf, curVr->options, sizeof(g_SheetUI.filePromptBuf) - 1);
        else strncpy(g_SheetUI.filePromptBuf, "Yes,No,Pending", sizeof(g_SheetUI.filePromptBuf) - 1);
        g_SheetUI.filePromptBuf[sizeof(g_SheetUI.filePromptBuf) - 1] = '\0';
        g_SheetUI.filePromptCursor = (int)strlen(g_SheetUI.filePromptBuf);
        SheetUISetStatus(&g_SheetUI, "Validation list (comma-separated): Enter to set, Esc to cancel");
        SheetUIRefresh(&g_SheetUI);
        return;
    }
    else if (idx == 12) { SheetModelClearValRules(&g_SheetUI.workbook, &grid->selRange); SheetUISetStatus(&g_SheetUI, "Validation cleared"); }
    else if (idx == 13) SheetModelAddChart(&g_SheetUI.workbook, CHART_TYPE_COLUMN, &grid->selRange, 180, 60, 240, 160, "Column Chart");
    else if (idx == 14) SheetModelAddChart(&g_SheetUI.workbook, CHART_TYPE_LINE, &grid->selRange, 180, 60, 240, 160, "Line Chart");
    else if (idx == 15) SheetModelAddChart(&g_SheetUI.workbook, CHART_TYPE_PIE, &grid->selRange, 180, 60, 240, 160, "Pie Chart");
    else if (idx == 16) SheetModelClearRange(&g_SheetUI.workbook, &grid->selRange);

    SheetUISyncSelection(&g_SheetUI);
    SheetUIRefresh(&g_SheetUI);
}

static void GridRightClickCallback(SheetGridWidget* grid, ChWindow* win, int x, int y) {
    (void)grid;
    if (!win || !win->info) return;
    int rx = x - win->info->x;
    int ry = y - win->info->y;
    int mh = kCtxMenuCount * kCtxItemH + 4;
    if (rx + kCtxMenuW > win->info->width - 4) rx = win->info->width - kCtxMenuW - 4;
    if (ry + mh > win->info->height - 4) ry = win->info->height - mh - 4;
    if (rx < 4) rx = 4;
    if (ry < 30) ry = 30;
    g_SheetUI.ctxMenu.x = rx;
    g_SheetUI.ctxMenu.y = ry;
    g_SheetUI.ctxMenu.w = kCtxMenuW;
    g_SheetUI.ctxMenu.h = mh;
    g_SheetUI.ctxMenu.visible = true;
    g_SheetUI.ctxMenuOpen = true;
    g_SheetUI.ctxMenuHover = -1;
    SheetUIRefresh(&g_SheetUI);
}

static void GridHeaderRightClickCallback(SheetGridWidget* grid, ChWindow* win, bool isCol, int index, int x, int y) {
    (void)grid;
    if (!win || !win->info) return;
    g_SheetUI.ctxHeaderIsCol = isCol;
    g_SheetUI.ctxHeaderIdx = index;
    int rx = x - win->info->x;
    int ry = y - win->info->y;
    int mw = 112, mh = 5 * 20 + 4;
    if (rx + mw > win->info->width - 4) rx = win->info->width - mw - 4;
    if (ry + mh > win->info->height - 4) ry = win->info->height - mh - 4;
    g_SheetUI.ribbonMenu.x = rx;
    g_SheetUI.ribbonMenu.y = ry;
    g_SheetUI.ribbonMenu.w = mw;
    g_SheetUI.ribbonMenu.h = mh;
    g_SheetUI.ribbonMenu.visible = true;
    g_SheetUI.ribbonMenuMode = 11;
    g_SheetUI.ribbonMenuHover = -1;
    SheetUIRefresh(&g_SheetUI);
}

static bool GridValidationClickCallback(SheetGridWidget* grid, ChWindow* win, int col, int row) {
    (void)win;
    SheetTab* tab = SheetModelGetActiveTab(&g_SheetUI.workbook);
    const SheetValRule* vr = SheetModelGetValRule(tab, row, col);
    if (!vr) return false;

    strncpy(g_SheetUI.valOptionsBuf, vr->options, sizeof(g_SheetUI.valOptionsBuf) - 1);
    g_SheetUI.valOptionsBuf[sizeof(g_SheetUI.valOptionsBuf) - 1] = '\0';
    g_SheetUI.valItemCount = 0;
    char* p = g_SheetUI.valOptionsBuf;
    while (*p && g_SheetUI.valItemCount < 16) {
        while (*p == ' ') p++;
        if (!*p) break;
        g_SheetUI.valItemPtrs[g_SheetUI.valItemCount++] = p;
        char* comma = strchr(p, ',');
        if (!comma) break;
        *comma = '\0';
        p = comma + 1;
    }
    if (g_SheetUI.valItemCount <= 0) return false;

    int cx = 0, cy = 0, cw = 0, ch = 0;
    SheetGridGetActiveCellRect(grid, &cx, &cy, &cw, &ch);
    g_SheetUI.ribbonMenu.x = cx;
    g_SheetUI.ribbonMenu.y = cy + ch;
    g_SheetUI.ribbonMenu.w = 136;
    g_SheetUI.ribbonMenu.h = g_SheetUI.valItemCount * 20 + 4;
    g_SheetUI.ribbonMenu.visible = true;
    g_SheetUI.ribbonMenuMode = 12;
    g_SheetUI.ribbonMenuHover = -1;
    SheetUISyncSelection(&g_SheetUI);
    SheetUIRefresh(&g_SheetUI);
    return true;
}

static const char* GridGetFormulaExprCallback(SheetGridWidget* grid) {
    (void)grid;
    char* buf = NULL;
    if (GetActiveFormulaBuffer(&g_SheetUI, &buf, NULL, NULL, NULL)) return buf;
    return NULL;
}

static bool GridFormulaPointCallback(SheetGridWidget* grid, ChWindow* win,
                                     int startCol, int startRow, int endCol, int endRow) {
    (void)grid;
    char* buf = NULL;
    int cap = 0;
    int* curPtr = NULL;
    bool inCell = false;
    if (!GetActiveFormulaBuffer(&g_SheetUI, &buf, &cap, &curPtr, &inCell)) return false;

    char ref[32];
    char sBuf[12], eBuf[12];
    SheetCoordToString(startCol, startRow, sBuf, sizeof(sBuf));
    if (startCol == endCol && startRow == endRow) {
        snprintf(ref, sizeof(ref), "%s", sBuf);
    } else {
        SheetCoordToString(endCol, endRow, eBuf, sizeof(eBuf));
        snprintf(ref, sizeof(ref), "%s:%s", sBuf, eBuf);
    }

    int len = (int)strlen(buf);
    int cur = *curPtr;
    if (cur < 0) cur = 0;
    if (cur > len) cur = len;

    /* If dragging/extending an existing ref right before cursor, replace that token */
    int tokStart = cur;
    while (tokStart > 1) {
        char ch = buf[tokStart - 1];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == ':') {
            tokStart--;
        } else {
            break;
        }
    }
    int rlen = (int)strlen(ref);
    bool replaced = false;
    if (tokStart < cur && ((buf[tokStart] >= 'A' && buf[tokStart] <= 'Z') ||
                           (buf[tokStart] >= 'a' && buf[tokStart] <= 'z'))) {
        /* Replace existing ref token only if a digit appeared in it (meaning it's a cell ref, not a func name) */
        bool hasDigit = false;
        for (int i = tokStart; i < cur; i++) {
            if (buf[i] >= '0' && buf[i] <= '9') { hasDigit = true; break; }
        }
        if (hasDigit) {
            int oldLen = cur - tokStart;
            if (len - oldLen + rlen < cap) {
                memmove(&buf[tokStart + rlen], &buf[cur], (size_t)(len - cur + 1));
                memcpy(&buf[tokStart], ref, (size_t)rlen);
                *curPtr = tokStart + rlen;
            }
            replaced = true;
        }
    }

    if (!replaced && len + rlen < cap) {
        memmove(&buf[cur + rlen], &buf[cur], (size_t)(len - cur + 1));
        memcpy(&buf[cur], ref, (size_t)rlen);
        *curPtr = cur + rlen;
    }

    if (inCell) {
        SheetUIRefresh(&g_SheetUI);
    } else {
        if (g_SheetUI.formulaBar.ChPaintHandler) g_SheetUI.formulaBar.ChPaintHandler(&g_SheetUI.formulaBar, win);
        ChWindowUpdate(win, g_SheetUI.formulaBar.x, g_SheetUI.formulaBar.y, g_SheetUI.formulaBar.w, g_SheetUI.formulaBar.h, 0, 1);
    }
    return true;
}

void SheetUIInit(SheetUI* ui, ChWindow* win, ChFont* font) {
    if (!ui || !win || !font) return;
    memset(ui, 0, sizeof(SheetUI));

    ui->window = win;
    ui->font = font;
    SheetModelInit(&ui->workbook);
    strncpy(ui->statusMsg, "Ready", sizeof(ui->statusMsg) - 1);
    strcpy(ui->fontSizeLabel, "13");

    int winW = win->info->width;
    int winH = win->info->height;

    /* Row 1: Action Ribbon Bar: Y = 26, H = 32 */
    int ribbonY = 26;
    int ribbonH = 32;

    ui->ribbonBar.x = 0;
    ui->ribbonBar.y = ribbonY;
    ui->ribbonBar.w = winW;
    ui->ribbonBar.h = ribbonH;
    ui->ribbonBar.visible = true;
    ui->ribbonBar.ChPaintHandler = RibbonBarPaint;
    ChWindowAddWidget(win, &ui->ribbonBar);

    /* Flat modern Ribbon Buttons inside Ribbon Bar at Y = 29, H = 26 */
    int btnY = ribbonY + 3;
    int btnH = 26;
    int curX = 8;

    ui->buttonCount = 0;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 34, btnH, ICON_TEXT_LABEL, "File", "File menu", ActionFileMenu); curX += 37;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_UNDO, "Undo", "Undo (Ctrl+Z)", ActionUndo);         curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_REDO, "Redo", "Redo (Ctrl+Y)", ActionRedo);         curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_PAINT, "Paint", "Format painter", ActionFmtPainter); curX += 27;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 28, btnH, ICON_NUM123, "123", "Number format", ActionNumFmt);    curX += 31;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 22, btnH, ICON_DEC_DEC, ".0", "Decrease decimals", ActionDecDec); curX += 24;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_DEC_INC, ".00", "Increase decimals", ActionDecInc); curX += 27;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 18, btnH, ICON_FONT_DEC, "-", "Decrease font size", ActionFontDec); curX += 19;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_FONT_SIZE, ui->fontSizeLabel, "Font size", ActionFontSizeMenu); curX += 25;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 18, btnH, ICON_FONT_INC, "+", "Increase font size", ActionFontInc); curX += 21;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 22, btnH, ICON_BOLD, "B", "Bold (Ctrl+B)", ActionBold);           curX += 24;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 22, btnH, ICON_ITALIC, "I", "Italic", ActionItalic);              curX += 24;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 22, btnH, ICON_UNDERLINE, "U", "Underline", ActionUnderline);      curX += 25;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_TXT_COLOR, "Txt", "Text color", ActionTextColor);  curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_FILL_COLOR, "Fill", "Fill color", ActionFillColor); curX += 27;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_BORDERS, "Bdr", "Borders", ActionBorders);          curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_MERGE, "Merge", "Merge cells", ActionMerge);        curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_ALIGN, "Align", "Horizontal align", ActionAlign);   curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_WRAP, "Wrap", "Wrap text", ActionWrap);             curX += 27;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_SORT, "Sort", "Sort range", ActionSortMenu);        curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_FILTER, "Filter", "Filter column", ActionFilterPrompt); curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_COND, "Cond", "Conditional formatting", ActionCondMenu); curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_VIEW, "View", "Freeze & Charts", ActionViewMenu);   curX += 26;
    ui->buttons[ui->buttonCount++] = CreateRibbonBtn(win, curX, btnY, 24, btnH, ICON_CLEAR, "Clear", "Clear formatting & text", ActionClear);

    /* Row 2: Formula Bar: Y = 58, H = 28 */
    int formulaY = ribbonY + ribbonH;
    int formulaH = 28;

    ui->formulaBar.x = 0;
    ui->formulaBar.y = formulaY;
    ui->formulaBar.w = winW;
    ui->formulaBar.h = formulaH;
    ui->formulaBar.visible = true;
    ui->formulaBar.ChPaintHandler = FormulaBarPaint;
    ui->formulaBar.ChMouseEvent = FormulaBarMouseEvent;
    ChWindowAddWidget(win, &ui->formulaBar);

    /* Row 4 & 5: Bottom Bars */
    int statusBarH = 24;
    int tabStripH = 26;

    /* Row 3: Grid Area: Y = 86, H = winH - 86 - tabStripH - statusBarH */
    int gridY = formulaY + formulaH;
    int gridH = winH - gridY - tabStripH - statusBarH;

    ui->grid = SheetGridCreate(0, gridY, winW, gridH, &ui->workbook, font);
    ui->grid->OnSelectionChanged = GridSelectionCallback;
    ui->grid->OnRightClick = GridRightClickCallback;
    ui->grid->OnFormulaPoint = GridFormulaPointCallback;
    ui->grid->OnPreMouse = GridPreMouseCallback;
    ui->grid->OnHeaderRightClick = GridHeaderRightClickCallback;
    ui->grid->OnValidationClick = GridValidationClickCallback;
    ui->grid->OnGetFormulaExpr = GridGetFormulaExprCallback;
    ChWindowAddWidget(win, (ChWidget*)ui->grid);

    /* Row 4: Bottom Tab Strip: Y = winH - tabStripH - statusBarH, H = 26 */
    ui->tabStrip.x = 0;
    ui->tabStrip.y = winH - tabStripH - statusBarH;
    ui->tabStrip.w = winW;
    ui->tabStrip.h = tabStripH;
    ui->tabStrip.visible = true;
    ui->tabStrip.ChPaintHandler = TabStripPaint;
    ui->tabStrip.ChMouseEvent = TabStripMouseEvent;
    ChWindowAddWidget(win, &ui->tabStrip);

    /* Row 5: Bottom Status Bar: Y = winH - statusBarH, H = 24 */
    ui->statusBar.x = 0;
    ui->statusBar.y = winH - statusBarH;
    ui->statusBar.w = winW;
    ui->statusBar.h = statusBarH;
    ui->statusBar.visible = true;
    ui->statusBar.ChPaintHandler = StatusBarPaint;
    ChWindowAddWidget(win, &ui->statusBar);

    /* Floating Right-Click Context Menu (added last so it renders & hit-tests on top) */
    ui->ctxMenu.visible = false;
    ui->ctxMenu.ChPaintHandler = CtxMenuPaint;
    ui->ctxMenu.ChMouseEvent = CtxMenuMouseEvent;
    ChWindowAddWidget(win, &ui->ctxMenu);

    /* Floating Formula Autocomplete Popup (added last so it renders & hit-tests on top) */
    ui->formulaPopup.visible = false;
    ui->formulaPopup.ChPaintHandler = FormulaPopupPaint;
    ui->formulaPopup.ChMouseEvent = FormulaPopupMouseEvent;
    ChWindowAddWidget(win, &ui->formulaPopup);

    /* Floating Ribbon Dropdown / Color Picker */
    ui->ribbonMenu.visible = false;
    ui->ribbonMenu.ChPaintHandler = RibbonMenuPaint;
    ui->ribbonMenu.ChMouseEvent = RibbonMenuMouseEvent;
    ChWindowAddWidget(win, &ui->ribbonMenu);

    /* Initialize clean empty workbook state */
    ui->workbook.isDirty = false;
    SheetUISetStatus(ui, "Ready");
    SheetUISyncSelection(ui);
}

void SheetUIRelayout(SheetUI* ui, int winW, int winH) {
    if (!ui || winW < 200 || winH < 160) return;
    int ribbonY = 26;
    int ribbonH = 32;
    int formulaY = ribbonY + ribbonH;
    int formulaH = 28;
    int statusBarH = 24;
    int tabStripH = 26;
    int gridY = formulaY + formulaH;
    int gridH = winH - gridY - tabStripH - statusBarH;
    if (gridH < 40) gridH = 40;

    ui->ribbonBar.w = winW;
    ui->formulaBar.w = winW;
    if (ui->grid) {
        ui->grid->base.w = winW;
        ui->grid->base.h = gridH;
    }
    ui->tabStrip.y = winH - tabStripH - statusBarH;
    ui->tabStrip.w = winW;
    ui->statusBar.y = winH - statusBarH;
    ui->statusBar.w = winW;
}
