/**
 * @file sheet_grid.cpp
 * @brief Virtualized interactive spreadsheet grid widget for XESheets
 */

#include "sheet_grid.h"
#include "sheet_model.h"
#include "sheet_eval.h"
#include "sheet_chart.h"
#include <keycode.h>
#include <sys/_keproc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define COLOR_GRID_HEADER_BG     0xFFF0F3F4
#define COLOR_GRID_HEADER_BORDER 0xFFD2D6D9
#define COLOR_GRID_HEADER_TEXT   0xFF444746
#define COLOR_GRID_ACTIVE_ACCENT 0xFF107C41
#define COLOR_GRID_SEL_FILL      0x20107C41
#define COLOR_GRID_LINE          0xFFE0E3E5
#define COLOR_GRID_CELL_BG       0xFFFFFFFF
#define COLOR_GRID_TEXT          0xFF1F1F1F
#define COLOR_GRID_NUM_TEXT      0xFF104E27
#define COLOR_GRID_ERR_TEXT      0xFFD93025
#define COLOR_GRID_FREEZE_LINE   0xFF80868B

/* -------------------------------------------------------------
 * Viewport / Freeze Coordinate Helpers
 * ------------------------------------------------------------- */

static inline bool SheetTabIsColHidden(const SheetTab* tab, int col) {
    if (!tab || col < 0 || col >= SHEET_MAX_COLS) return false;
    return (tab->colHidden[col >> 3] & (1u << (col & 7))) != 0;
}

static int GetColX(SheetGridWidget* grid, SheetTab* tab, int targetCol) {
    int curX = grid->base.x + SHEET_ROW_HEADER_W;
    int fc = tab->freezeCol;
    if (targetCol < fc) {
        for (int c = 0; c < targetCol; c++) {
            if (!SheetTabIsColHidden(tab, c)) curX += tab->colWidths[c];
        }
        return curX;
    }
    for (int c = 0; c < fc && c < SHEET_MAX_COLS; c++) {
        if (!SheetTabIsColHidden(tab, c)) curX += tab->colWidths[c];
    }
    for (int c = grid->scrollCol; c < targetCol && c < SHEET_MAX_COLS; c++) {
        if (!SheetTabIsColHidden(tab, c)) curX += tab->colWidths[c];
    }
    return curX;
}

static int GetRowY(SheetGridWidget* grid, SheetTab* tab, int targetRow) {
    int curY = grid->base.y + SHEET_COL_HEADER_H;
    int fr = tab->freezeRow;
    if (targetRow < fr) {
        for (int r = 0; r < targetRow; r++) {
            if (!SheetTabIsRowHidden(tab, r)) curY += tab->rowHeights[r];
        }
        return curY;
    }
    for (int r = 0; r < fr && r < SHEET_MAX_ROWS; r++) {
        if (!SheetTabIsRowHidden(tab, r)) curY += tab->rowHeights[r];
    }
    for (int r = grid->scrollRow; r < targetRow && r < SHEET_MAX_ROWS; r++) {
        if (!SheetTabIsRowHidden(tab, r)) curY += tab->rowHeights[r];
    }
    return curY;
}

void SheetGridScrollToActive(SheetGridWidget* grid) {
    if (!grid) return;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;

    if (grid->scrollCol < tab->freezeCol) grid->scrollCol = tab->freezeCol;
    if (grid->scrollRow < tab->freezeRow) grid->scrollRow = tab->freezeRow;

    if (grid->activeCol >= tab->freezeCol) {
        if (grid->activeCol < grid->scrollCol) grid->scrollCol = grid->activeCol;
        int gridVisW = grid->base.w - SHEET_ROW_HEADER_W;
        while (grid->scrollCol < grid->activeCol) {
            int x = GetColX(grid, tab, grid->activeCol) - (grid->base.x + SHEET_ROW_HEADER_W);
            if (x + tab->colWidths[grid->activeCol] <= gridVisW) break;
            grid->scrollCol++;
        }
    }

    if (grid->activeRow >= tab->freezeRow) {
        if (grid->activeRow < grid->scrollRow) grid->scrollRow = grid->activeRow;
        int gridVisH = grid->base.h - SHEET_COL_HEADER_H;
        while (grid->scrollRow < grid->activeRow) {
            int y = GetRowY(grid, tab, grid->activeRow) - (grid->base.y + SHEET_COL_HEADER_H);
            if (y + tab->rowHeights[grid->activeRow] <= gridVisH) break;
            grid->scrollRow++;
        }
    }
}

void SheetGridCommitEdit(SheetGridWidget* grid, ChWindow* win) {
    if (!grid || !grid->isEditing) return;

    grid->isEditing = false;
    SheetModelSetCellText(grid->workbook, grid->activeCol, grid->activeRow, grid->editBuffer);
    grid->anchorCol = grid->activeCol;
    grid->anchorRow = grid->activeRow;

    if (grid->OnCellEdited) {
        grid->OnCellEdited(grid, win, grid->activeCol, grid->activeRow, grid->editBuffer);
    }
    if (grid->OnSelectionChanged) {
        grid->OnSelectionChanged(grid, win);
    }
}

void SheetGridCancelEdit(SheetGridWidget* grid, ChWindow* win) {
    if (!grid || !grid->isEditing) return;

    grid->isEditing = false;
    if (grid->OnSelectionChanged) {
        grid->OnSelectionChanged(grid, win);
    }
}

void SheetGridStartEdit(SheetGridWidget* grid, ChWindow* win, const char* initialText) {
    if (!grid) return;
    (void)win;

    grid->isEditing = true;
    grid->anchorCol = grid->activeCol;
    grid->anchorRow = grid->activeRow;
    if (initialText) {
        strncpy(grid->editBuffer, initialText, sizeof(grid->editBuffer) - 1);
        grid->editBuffer[sizeof(grid->editBuffer) - 1] = '\0';
    } else {
        SheetCell* cell = SheetModelGetActiveCell(grid->workbook, grid->activeCol, grid->activeRow);
        if (cell) {
            strncpy(grid->editBuffer, SheetCellRaw(cell), sizeof(grid->editBuffer) - 1);
            grid->editBuffer[sizeof(grid->editBuffer) - 1] = '\0';
        } else {
            grid->editBuffer[0] = '\0';
        }
    }
    grid->editCursor = (int)strlen(grid->editBuffer);
}

void SheetGridGetActiveCellRect(SheetGridWidget* grid, int* outX, int* outY, int* outW, int* outH) {
    if (!grid) return;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;
    if (outX) *outX = GetColX(grid, tab, grid->activeCol);
    if (outY) *outY = GetRowY(grid, tab, grid->activeRow);
    if (outW) *outW = tab->colWidths[grid->activeCol];
    if (outH) *outH = tab->rowHeights[grid->activeRow];
}

/* -------------------------------------------------------------
 * Shared Edit Cursor & Cell Content Renderer (DRY)
 * ------------------------------------------------------------- */

static void DrawEditCursor(ChWindow* win, ChFont* font, const char* buf, int cursorPos,
                           int textX, int cellY, int maxRightX, int cellH) {
    int len = (int)strlen(buf);
    if (cursorPos < 0) cursorPos = 0;
    if (cursorPos > len) cursorPos = len;

    int prefixW = 0;
    if (cursorPos > 0) {
        char sub[SHEET_CELL_TEXT_LEN];
        memcpy(sub, (void*)buf, (size_t)cursorPos);
        sub[cursorPos] = '\0';
        prefixW = (int)ChFontGetWidth(font, sub);
    }

    int curLineX = textX + prefixW;
    if (curLineX < maxRightX && cellH > 6) {
        ChDrawVerticalLine(win->canv, curLineX, cellY + 3, cellH - 6, COLOR_GRID_ACTIVE_ACCENT);
    }
}

static void DrawCellBorders(ChWindow* win, const SheetCell* cell, int x, int y, int w, int h) {
    if (!cell || cell->borders == 0) return;
    uint32_t col = cell->borderColor ? cell->borderColor : 0xFF3C4043;
    if (cell->borders & CELL_BORDER_TOP)    ChDrawHorizontalLine(win->canv, x, y, w, col);
    if (cell->borders & CELL_BORDER_BOTTOM) ChDrawHorizontalLine(win->canv, x, y + h - 1, w, col);
    if (cell->borders & CELL_BORDER_DOUBLE_B) {
        ChDrawHorizontalLine(win->canv, x, y + h - 3, w, col);
        ChDrawHorizontalLine(win->canv, x, y + h - 1, w, col);
    }
    if (cell->borders & CELL_BORDER_LEFT)   ChDrawVerticalLine(win->canv, x, y, h, col);
    if (cell->borders & CELL_BORDER_RIGHT)  ChDrawVerticalLine(win->canv, x + w - 1, y, h, col);
}

static void EvalCellCondFmt(SheetTab* tab, const SheetCell* cell, int r, int c,
                            uint32_t* outBg, uint32_t* outFg, double* outBarFrac, uint32_t* outBarColor) {
    *outBg = 0;
    *outFg = 0;
    *outBarFrac = 0.0;
    *outBarColor = 0;
    if (!tab || !cell || tab->condRuleCount <= 0) return;
    for (int i = 0; i < tab->condRuleCount; i++) {
        uint32_t rBg = 0, rFg = 0;
        double frac = 0.0;
        if (SheetModelEvalCondRule(&tab->condRules[i], cell, r, c, &rBg, &rFg, &frac)) {
            if (tab->condRules[i].op == COND_OP_DATABAR) {
                *outBarFrac = frac;
                *outBarColor = rBg ? rBg : 0xFF93C5FD;
            } else {
                if (rBg) *outBg = rBg;
                if (rFg) *outFg = rFg;
            }
        }
    }
}

static void DrawActiveInCellEditor(SheetGridWidget* grid, ChWindow* win, SheetTab* tab, int maxX, int maxY) {
    if (!grid || !grid->isEditing || !tab) return;
    if ((grid->activeCol >= tab->freezeCol && grid->activeCol < grid->scrollCol) ||
        (grid->activeRow >= tab->freezeRow && grid->activeRow < grid->scrollRow)) return;

    int actX = GetColX(grid, tab, grid->activeCol);
    int actY = GetRowY(grid, tab, grid->activeRow);
    int actW = tab->colWidths[grid->activeCol];
    int actH = tab->rowHeights[grid->activeRow];
    if (actX >= maxX || actY >= maxY) return;

    ChFontSetSize(grid->font, 13);
    int fullW = (int)ChFontGetWidth(grid->font, grid->editBuffer);
    int boxW = (fullW + 16 > actW) ? (fullW + 16) : actW;
    if (actX + boxW > maxX - 2) boxW = maxX - actX - 2;
    int drawH = (actY + actH > maxY) ? (maxY - actY) : actH;
    if (boxW <= 4 || drawH <= 4) return;

    int curPos = grid->editCursor;
    int len = (int)strlen(grid->editBuffer);
    if (curPos < 0) curPos = 0;
    if (curPos > len) curPos = len;
    char prefix[SHEET_CELL_TEXT_LEN];
    if (curPos >= (int)sizeof(prefix)) curPos = (int)sizeof(prefix) - 1;
    memcpy(prefix, grid->editBuffer, (size_t)curPos);
    prefix[curPos] = '\0';
    int curOffsetW = (curPos > 0) ? (int)ChFontGetWidth(grid->font, prefix) : 0;

    int scrollX = 0;
    if (curOffsetW > boxW - 12) {
        scrollX = curOffsetW - (boxW - 12);
    }

    ChDrawRect(win->canv, actX, actY, boxW, drawH, COLOR_GRID_CELL_BG);
    ChDrawRectUnfilled(win->canv, actX, actY, boxW, drawH, COLOR_GRID_ACTIVE_ACCENT);
    ChDrawRectUnfilled(win->canv, actX + 1, actY + 1, boxW - 2, drawH - 2, COLOR_GRID_ACTIVE_ACCENT);

    ChRect clip = {actX + 4, actY + 2, boxW - 8, drawH - 4};
    ChFontDrawTextClipped(win->canv, grid->font, grid->editBuffer, actX + 4 - scrollX, actY + (drawH + 13) / 2 - 2, COLOR_GRID_TEXT, &clip);

    int curLineX = actX + 4 + curOffsetW - scrollX;
    if (curLineX >= actX + 3 && curLineX < actX + boxW - 3) {
        ChDrawVerticalLine(win->canv, curLineX, actY + 3, drawH - 6, COLOR_GRID_ACTIVE_ACCENT);
        ChDrawVerticalLine(win->canv, curLineX + 1, actY + 3, drawH - 6, COLOR_GRID_ACTIVE_ACCENT);
    }
}

static void DrawCellContent(SheetGridWidget* grid, ChWindow* win, SheetTab* tab,
                            int r, int c, int curX, int curY, int drawW, int drawH, int maxGridX) {
    SheetCell* cell = SheetTabGetCell(tab, r, c);
    int colW = drawW;

    if (grid->isEditing && r == grid->activeRow && c == grid->activeCol) {
        return; /* Rendered on top by DrawActiveInCellEditor */
    } else if (cell && cell->type == CELL_TYPE_SPARKLINE && !grid->showFormulas) {
        int sc = 0, sr = 0, ec = 0, er = 0, tid = 0;
        if (sscanf(SheetCellDisp(cell), "%d,%d,%d,%d,%d", &sc, &sr, &ec, &er, &tid) == 5 &&
            tid >= 0 && tid < grid->workbook->tabCount) {
            SheetTab* st = &grid->workbook->tabs[tid];
            double pts[32];
            int n = 0;
            for (int rr = sr; rr <= er && n < 32; rr++) {
                for (int cc = sc; cc <= ec && n < 32; cc++) {
                    SheetCell* pc = SheetTabGetCell(st, rr, cc);
                    if (pc && (pc->type == CELL_TYPE_NUMBER || (pc->type == CELL_TYPE_FORMULA && pc->error == CELL_ERR_NONE))) {
                        pts[n++] = pc->computedValue;
                    }
                }
            }
            int px = curX + 4, py = curY + 3, pw = drawW - 8, ph = drawH - 6;
            if (n > 0 && pw > 8 && ph > 6) {
                double minV = pts[0], maxV = pts[0];
                for (int i = 1; i < n; i++) {
                    if (pts[i] < minV) minV = pts[i];
                    if (pts[i] > maxV) maxV = pts[i];
                }
                int spType = (int)cell->computedValue;
                if (spType == 1) {
                    /* Bar sparkline */
                    double span = (maxV > 0 ? maxV : 0) - (minV < 0 ? minV : 0);
                    if (span <= 0.0) span = 1.0;
                    int bw = pw / n;
                    if (bw < 2) bw = 2;
                    for (int i = 0; i < n; i++) {
                        double av = (pts[i] < 0.0) ? -pts[i] : pts[i];
                        int bh = (int)((av / span) * (double)ph);
                        if (bh < 2) bh = 2;
                        ChDrawRect(win->canv, px + i * bw, py + ph - bh, bw > 2 ? bw - 1 : bw, bh,
                                   pts[i] >= 0 ? 0xFF1A73E8 : 0xFFD93025);
                    }
                } else if (spType == 2) {
                    /* Win/Loss sparkline */
                    int midY = py + ph / 2;
                    int bw = pw / n;
                    if (bw < 2) bw = 2;
                    ChDrawHorizontalLine(win->canv, px, midY, pw, 0xFFBDC1C6);
                    for (int i = 0; i < n; i++) {
                        if (pts[i] > 0) ChDrawRect(win->canv, px + i * bw, py + 1, bw > 2 ? bw - 1 : bw, ph / 2 - 1, 0xFF107C41);
                        else if (pts[i] < 0) ChDrawRect(win->canv, px + i * bw, midY + 1, bw > 2 ? bw - 1 : bw, ph / 2 - 1, 0xFFD93025);
                    }
                } else {
                    /* Line sparkline */
                    double span = maxV - minV;
                    if (span <= 0.0) span = 1.0;
                    int prevX = 0, prevY = 0;
                    for (int i = 0; i < n; i++) {
                        int x = (n == 1) ? (px + pw / 2) : (px + (i * (pw - 2)) / (n - 1));
                        int y = py + ph - (int)(((pts[i] - minV) / span) * (double)(ph - 2)) - 1;
                        if (i > 0) ChDrawLine(win->canv, prevX, prevY, x, y, 0xFF1A73E8);
                        prevX = x; prevY = y;
                    }
                }
            }
        }
    } else if (cell && SheetCellDisp(cell)[0] != '\0') {
        const char* disp = (grid->showFormulas && SheetCellRaw(cell)[0] == '=') ? SheetCellRaw(cell) : SheetCellDisp(cell);
        int fsize = (cell->fontSize >= 9 && cell->fontSize <= 24) ? (int)cell->fontSize : 13;
        ChFontSetSize(grid->font, fsize);
        int textX = curX + 4;
        bool isLeftAlign = !(cell->format & (CELL_FMT_ALIGN_CENTER | CELL_FMT_ALIGN_RIGHT)) &&
                           (cell->type != CELL_TYPE_NUMBER);

        if (!isLeftAlign) {
            if (cell->cachedTextW < 0) {
                cell->cachedTextW = (int16_t)ChFontGetWidth(grid->font, (char*)disp);
            }
            int textW = (int)cell->cachedTextW;
            if (cell->format & CELL_FMT_ALIGN_CENTER) {
                textX = curX + (colW - textW) / 2;
            } else {
                textX = curX + colW - 6 - textW;
                if (textX < curX + 4) textX = curX + 4;
            }
        }

        /* Standard Excel horizontal text overflow into consecutive empty right neighbors */
        int clipW = drawW - 4;
        if (isLeftAlign && cell->mergeId < 0 && !(cell->format & CELL_FMT_WRAP)) {
            for (int nc = c + 1; nc < SHEET_MAX_COLS && curX + clipW < maxGridX; nc++) {
                SheetCell* neighbor = SheetTabGetCell(tab, r, nc);
                if (neighbor && SheetCellRaw(neighbor)[0] != '\0') break;
                clipW += tab->colWidths[nc];
            }
            if (curX + 2 + clipW > maxGridX) clipW = maxGridX - (curX + 2);
        }

        uint32_t textColor = cell->textColor;
        if (cell->error != CELL_ERR_NONE) {
            textColor = COLOR_GRID_ERR_TEXT;
        } else if ((cell->numFmt == NUM_FMT_ACCOUNTING || cell->numFmt == NUM_FMT_CURRENCY_INR ||
                    cell->numFmt == NUM_FMT_CURRENCY_USD) &&
                   (cell->type == CELL_TYPE_NUMBER || cell->type == CELL_TYPE_FORMULA) &&
                   cell->computedValue < -1e-12 && cell->textColor == 0xFF000000) {
            textColor = 0xFFC5221F;
        } else if (cell->type == CELL_TYPE_NUMBER && cell->textColor == 0xFF000000) {
            textColor = COLOR_GRID_NUM_TEXT;
        }
        if (tab->condRuleCount > 0 && cell->error == CELL_ERR_NONE) {
            uint32_t cBg, cFg, bCol;
            double bFrac;
            EvalCellCondFmt(tab, cell, r, c, &cBg, &cFg, &bFrac, &bCol);
            if (cFg != 0) textColor = cFg;
        }

        ChRect clip = {curX + 2, curY + 2, clipW, drawH - 4};
        if ((cell->format & CELL_FMT_WRAP) && drawW > 14) {
            int lineH = fsize + 3;
            int maxLines = (drawH - 4) / lineH;
            if (maxLines < 1) maxLines = 1;
            int len = (int)strlen(disp);
            int pos = 0;
            for (int ln = 0; ln < maxLines && pos < len; ln++) {
                char lineBuf[128];
                int take = len - pos;
                if (take >= (int)sizeof(lineBuf)) take = (int)sizeof(lineBuf) - 1;
                while (take > 1) {
                    memcpy(lineBuf, (void*)(disp + pos), (size_t)take);
                    lineBuf[take] = '\0';
                    if ((int)ChFontGetWidth(grid->font, lineBuf) <= drawW - 8) break;
                    take--;
                }
                memcpy(lineBuf, (void*)(disp + pos), (size_t)take);
                lineBuf[take] = '\0';
                int ly = curY + 2 + fsize + ln * lineH;
                ChFontDrawTextClipped(win->canv, grid->font, lineBuf, curX + 4, ly, textColor, &clip);
                if (cell->format & CELL_FMT_BOLD) {
                    ChFontDrawTextClipped(win->canv, grid->font, lineBuf, curX + 5, ly, textColor, &clip);
                }
                pos += take;
                while (disp[pos] == ' ') pos++;
            }
        } else {
            int baseY = curY + (drawH + fsize) / 2 - 2;
            ChFontDrawTextClipped(win->canv, grid->font, (char*)disp, textX, baseY, textColor, &clip);
            if (cell->format & CELL_FMT_BOLD) {
                ChFontDrawTextClipped(win->canv, grid->font, (char*)disp, textX + 1, baseY, textColor, &clip);
            }
            if (cell->format & CELL_FMT_UNDERLINE) {
                int uw = (cell->cachedTextW > 0) ? cell->cachedTextW : (int)ChFontGetWidth(grid->font, (char*)disp);
                if (uw > clipW) uw = clipW;
                ChDrawHorizontalLine(win->canv, textX, baseY + 2, uw, textColor);
            }
        }
        if (fsize != 13) ChFontSetSize(grid->font, 13);
    }
    if (tab->valRuleCount > 0 && SheetModelGetValRule(tab, r, c) != NULL && drawW > 18) {
        int ax = curX + drawW - 11;
        int ay = curY + drawH / 2 - 2;
        ChDrawHorizontalLine(win->canv, ax, ay, 7, 0xFF5F6368);
        ChDrawHorizontalLine(win->canv, ax + 1, ay + 1, 5, 0xFF5F6368);
        ChDrawHorizontalLine(win->canv, ax + 2, ay + 2, 3, 0xFF5F6368);
        ChDrawHorizontalLine(win->canv, ax + 3, ay + 3, 1, 0xFF5F6368);
    }
}

/* Build visible column/row index lists respecting freeze panes & hidden rows (DRY) */
static int BuildVisibleCols(SheetGridWidget* grid, SheetTab* tab, int maxX, int* outCols, int* outX, int* outW) {
    int count = 0;
    int curX = grid->base.x + SHEET_ROW_HEADER_W;
    for (int c = 0; c < tab->freezeCol && c < SHEET_MAX_COLS && curX < maxX; c++) {
        if (SheetTabIsColHidden(tab, c)) continue;
        outCols[count] = c;
        outX[count] = curX;
        outW[count] = (curX + tab->colWidths[c] > maxX) ? (maxX - curX) : tab->colWidths[c];
        curX += tab->colWidths[c];
        count++;
    }
    int startC = (grid->scrollCol < tab->freezeCol) ? tab->freezeCol : grid->scrollCol;
    for (int c = startC; c < SHEET_MAX_COLS && curX < maxX; c++) {
        if (SheetTabIsColHidden(tab, c)) continue;
        outCols[count] = c;
        outX[count] = curX;
        outW[count] = (curX + tab->colWidths[c] > maxX) ? (maxX - curX) : tab->colWidths[c];
        curX += tab->colWidths[c];
        count++;
    }
    return count;
}

static int BuildVisibleRows(SheetGridWidget* grid, SheetTab* tab, int maxY, int* outRows, int* outY, int* outH) {
    int count = 0;
    int curY = grid->base.y + SHEET_COL_HEADER_H;
    for (int r = 0; r < tab->freezeRow && r < SHEET_MAX_ROWS && curY < maxY; r++) {
        if (SheetTabIsRowHidden(tab, r)) continue;
        outRows[count] = r;
        outY[count] = curY;
        outH[count] = (curY + tab->rowHeights[r] > maxY) ? (maxY - curY) : tab->rowHeights[r];
        curY += tab->rowHeights[r];
        count++;
    }
    int startR = (grid->scrollRow < tab->freezeRow) ? tab->freezeRow : grid->scrollRow;
    for (int r = startR; r < SHEET_MAX_ROWS && curY < maxY; r++) {
        if (SheetTabIsRowHidden(tab, r)) continue;
        outRows[count] = r;
        outY[count] = curY;
        outH[count] = (curY + tab->rowHeights[r] > maxY) ? (maxY - curY) : tab->rowHeights[r];
        curY += tab->rowHeights[r];
        count++;
    }
    return count;
}

/* Paint Handler */
static void SheetGridPaint(ChWidget* wid, ChWindow* win) {
    SheetGridWidget* grid = (SheetGridWidget*)wid;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;

    int maxY = wid->y + wid->h;
    int maxX = wid->x + wid->w;
    int gridLeft = wid->x + SHEET_ROW_HEADER_W;
    int gridTop = wid->y + SHEET_COL_HEADER_H;
    int gridVisW = maxX - gridLeft;
    int gridVisH = maxY - gridTop;

    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, COLOR_GRID_CELL_BG);
    ChDrawRect(win->canv, wid->x, wid->y, SHEET_ROW_HEADER_W, SHEET_COL_HEADER_H, COLOR_GRID_HEADER_BG);
    ChDrawRectUnfilled(win->canv, wid->x, wid->y, SHEET_ROW_HEADER_W, SHEET_COL_HEADER_H, COLOR_GRID_HEADER_BORDER);

    int visCols[64], colX[64], colW[64];
    int visRows[64], rowY[64], rowH[64];
    int nCols = BuildVisibleCols(grid, tab, maxX, visCols, colX, colW);
    int nRows = BuildVisibleRows(grid, tab, maxY, visRows, rowY, rowH);

    /* Column Headers */
    ChFontSetSize(grid->font, 13);
    for (int ci = 0; ci < nCols; ci++) {
        int c = visCols[ci];
        bool isColActive = (c == grid->activeCol || (c >= grid->selRange.startCol && c <= grid->selRange.endCol));
        uint32_t headerBg = isColActive ? 0xFFE2E7E9 : COLOR_GRID_HEADER_BG;
        ChDrawRect(win->canv, colX[ci], wid->y, colW[ci], SHEET_COL_HEADER_H, headerBg);
        ChDrawRectUnfilled(win->canv, colX[ci], wid->y, colW[ci], SHEET_COL_HEADER_H, COLOR_GRID_HEADER_BORDER);
        if (isColActive) {
            ChDrawHorizontalLine(win->canv, colX[ci], wid->y + SHEET_COL_HEADER_H - 2, colW[ci], COLOR_GRID_ACTIVE_ACCENT);
            ChDrawHorizontalLine(win->canv, colX[ci], wid->y + SHEET_COL_HEADER_H - 1, colW[ci], COLOR_GRID_ACTIVE_ACCENT);
        }
        char colLabel[4];
        int charCnt = 1;
        if (c < 26) { colLabel[0] = (char)('A' + c); colLabel[1] = '\0'; }
        else { int c2 = c - 26; colLabel[0] = (char)('A' + c2 / 26); colLabel[1] = (char)('A' + c2 % 26); colLabel[2] = '\0'; charCnt = 2; }
        ChFontDrawText(win->canv, grid->font, colLabel, colX[ci] + (colW[ci] - charCnt * 9) / 2, wid->y + 15, 13,
                       isColActive ? COLOR_GRID_ACTIVE_ACCENT : COLOR_GRID_HEADER_TEXT);
        if (tab->filterActive && tab->filterCol == c && colW[ci] >= 24) {
            int fx = colX[ci] + colW[ci] - 12;
            int fy = wid->y + 7;
            ChDrawHorizontalLine(win->canv, fx, fy, 7, 0xFF107C41);
            ChDrawHorizontalLine(win->canv, fx + 1, fy + 2, 5, 0xFF107C41);
            ChDrawHorizontalLine(win->canv, fx + 2, fy + 4, 3, 0xFF107C41);
            ChDrawVerticalLine(win->canv, fx + 3, fy + 5, 3, 0xFF107C41);
        }
    }

    /* Row Headers */
    ChFontSetSize(grid->font, 12);
    for (int ri = 0; ri < nRows; ri++) {
        int r = visRows[ri];
        bool isRowActive = (r == grid->activeRow || (r >= grid->selRange.startRow && r <= grid->selRange.endRow));
        uint32_t headerBg = isRowActive ? 0xFFE2E7E9 : COLOR_GRID_HEADER_BG;
        ChDrawRect(win->canv, wid->x, rowY[ri], SHEET_ROW_HEADER_W, rowH[ri], headerBg);
        ChDrawRectUnfilled(win->canv, wid->x, rowY[ri], SHEET_ROW_HEADER_W, rowH[ri], COLOR_GRID_HEADER_BORDER);
        if (isRowActive) {
            ChDrawVerticalLine(win->canv, wid->x + SHEET_ROW_HEADER_W - 2, rowY[ri], rowH[ri], COLOR_GRID_ACTIVE_ACCENT);
            ChDrawVerticalLine(win->canv, wid->x + SHEET_ROW_HEADER_W - 1, rowY[ri], rowH[ri], COLOR_GRID_ACTIVE_ACCENT);
        }
        if (rowH[ri] >= 12) {
            char rowLabel[8];
            int digits = snprintf(rowLabel, sizeof(rowLabel), "%d", r + 1);
            ChRect rclip = {wid->x, rowY[ri], SHEET_ROW_HEADER_W, rowH[ri]};
            ChFontDrawTextClipped(win->canv, grid->font, rowLabel, wid->x + (SHEET_ROW_HEADER_W - digits * 7) / 2,
                                  rowY[ri] + 15, isRowActive ? COLOR_GRID_ACTIVE_ACCENT : COLOR_GRID_HEADER_TEXT, &rclip);
        }
    }

    /* Pass 1: Cell backgrounds, conditional formatting & range selection */
    for (int ri = 0; ri < nRows; ri++) {
        int r = visRows[ri];
        for (int ci = 0; ci < nCols; ci++) {
            int c = visCols[ci];
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            bool inRange = (c >= grid->selRange.startCol && c <= grid->selRange.endCol &&
                            r >= grid->selRange.startRow && r <= grid->selRange.endRow);
            uint32_t cBg = 0, cFg = 0, bCol = 0;
            double bFrac = 0.0;
            if (cell && tab->condRuleCount > 0) {
                EvalCellCondFmt(tab, cell, r, c, &cBg, &cFg, &bFrac, &bCol);
            }
            if (inRange && (c != grid->activeCol || r != grid->activeRow)) {
                ChDrawRect(win->canv, colX[ci], rowY[ri], colW[ci], rowH[ri], 0xFFE8F0FE);
            } else if (cBg != 0) {
                ChDrawRect(win->canv, colX[ci], rowY[ri], colW[ci], rowH[ri], cBg);
            } else if (cell && cell->bgColor != 0xFFFFFFFF) {
                ChDrawRect(win->canv, colX[ci], rowY[ri], colW[ci], rowH[ri], cell->bgColor);
            }
            if (bFrac > 0.0 && colW[ci] > 6 && rowH[ri] > 6) {
                int bw = (int)(bFrac * (double)(colW[ci] - 4));
                if (bw > 1) {
                    ChDrawRect(win->canv, colX[ci] + 2, rowY[ri] + 3, bw, rowH[ri] - 6, bCol);
                }
            }
        }
    }

    /* Pass 2: Grid mesh lines */
    if (!tab->hideGridlines) {
        for (int ri = 0; ri < nRows; ri++) {
            ChDrawHorizontalLine(win->canv, gridLeft, rowY[ri], gridVisW, COLOR_GRID_LINE);
        }
        if (nRows > 0 && rowY[nRows - 1] + rowH[nRows - 1] < maxY) {
            ChDrawHorizontalLine(win->canv, gridLeft, rowY[nRows - 1] + rowH[nRows - 1], gridVisW, COLOR_GRID_LINE);
        }
        for (int ci = 0; ci < nCols; ci++) {
            ChDrawVerticalLine(win->canv, colX[ci], gridTop, gridVisH, COLOR_GRID_LINE);
        }
        if (nCols > 0 && colX[nCols - 1] + colW[nCols - 1] < maxX) {
            ChDrawVerticalLine(win->canv, colX[nCols - 1] + colW[nCols - 1], gridTop, gridVisH, COLOR_GRID_LINE);
        }
    }

    /* Pass 3: Merged regions, cell borders, and cell text */
    ChFontSetSize(grid->font, 13);
    for (int ri = 0; ri < nRows; ri++) {
        int r = visRows[ri];
        for (int ci = 0; ci < nCols; ci++) {
            int c = visCols[ci];
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            if (cell && cell->mergeId >= 0 && cell->mergeId < tab->mergeCount && tab->merges[cell->mergeId].active) {
                SheetMerge* m = &tab->merges[cell->mergeId];
                if (r != m->startRow || c != m->startCol) continue;
                int mw = 0, mh = 0;
                for (int mc = m->startCol; mc <= m->endCol; mc++) mw += tab->colWidths[mc];
                for (int mr = m->startRow; mr <= m->endRow; mr++) mh += tab->rowHeights[mr];
                if (colX[ci] + mw > maxX) mw = maxX - colX[ci];
                if (rowY[ri] + mh > maxY) mh = maxY - rowY[ri];
                ChDrawRect(win->canv, colX[ci] + 1, rowY[ri] + 1, mw - 2, mh - 2, cell->bgColor);
                DrawCellBorders(win, cell, colX[ci], rowY[ri], mw, mh);
                DrawCellContent(grid, win, tab, r, c, colX[ci], rowY[ri], mw, mh, maxX);
                continue;
            }
            if (cell) DrawCellBorders(win, cell, colX[ci], rowY[ri], colW[ci], rowH[ri]);
            if (cell && SheetCellDisp(cell)[0] != '\0') {
                DrawCellContent(grid, win, tab, r, c, colX[ci], rowY[ri], colW[ci], rowH[ri], maxX);
            } else if ((grid->isEditing && r == grid->activeRow && c == grid->activeCol) ||
                       (tab->valRuleCount > 0 && SheetModelGetValRule(tab, r, c) != NULL)) {
                DrawCellContent(grid, win, tab, r, c, colX[ci], rowY[ri], colW[ci], rowH[ri], maxX);
            }
        }
    }

    /* Freeze pane dividers */
    if (tab->freezeRow > 0) {
        int fy = GetRowY(grid, tab, tab->freezeRow);
        if (fy > gridTop && fy < maxY) {
            ChDrawHorizontalLine(win->canv, wid->x, fy - 1, wid->w, COLOR_GRID_FREEZE_LINE);
            ChDrawHorizontalLine(win->canv, wid->x, fy, wid->w, COLOR_GRID_FREEZE_LINE);
        }
    }
    if (tab->freezeCol > 0) {
        int fx = GetColX(grid, tab, tab->freezeCol);
        if (fx > gridLeft && fx < maxX) {
            ChDrawVerticalLine(win->canv, fx - 1, wid->y, wid->h, COLOR_GRID_FREEZE_LINE);
            ChDrawVerticalLine(win->canv, fx, wid->y, wid->h, COLOR_GRID_FREEZE_LINE);
        }
    }

    /* Fill-drag preview rectangle */
    if (grid->isFillDragging) {
        int fx = GetColX(grid, tab, grid->selRange.startCol);
        int fy = GetRowY(grid, tab, grid->selRange.startRow);
        int fw = 0, fh = 0;
        for (int c = grid->selRange.startCol; c <= grid->fillEndCol; c++) fw += tab->colWidths[c];
        for (int r = grid->selRange.startRow; r <= grid->fillEndRow; r++) fh += tab->rowHeights[r];
        if (fx < maxX && fy < maxY && fw > 2 && fh > 2) {
            if (fx + fw > maxX) fw = maxX - fx;
            if (fy + fh > maxY) fh = maxY - fy;
            ChDrawRectUnfilled(win->canv, fx, fy, fw, fh, 0xFF1A73E8);
        }
    }

    /* Active Cell Cursor (emerald green 2px outline + fill handle) */
    if ((grid->activeCol < tab->freezeCol || grid->activeCol >= grid->scrollCol) &&
        (grid->activeRow < tab->freezeRow || grid->activeRow >= grid->scrollRow)) {
        int actX = GetColX(grid, tab, grid->activeCol);
        int actY = GetRowY(grid, tab, grid->activeRow);
        int actW = tab->colWidths[grid->activeCol];
        int actH = tab->rowHeights[grid->activeRow];

        if (actX < maxX && actY < maxY) {
            int drawW = (actX + actW > maxX) ? (maxX - actX) : actW;
            int drawH = (actY + actH > maxY) ? (maxY - actY) : actH;
            if (drawW > 2 && drawH > 2) {
                ChDrawRectUnfilled(win->canv, actX, actY, drawW, drawH, COLOR_GRID_ACTIVE_ACCENT);
                ChDrawRectUnfilled(win->canv, actX + 1, actY + 1, drawW - 2, drawH - 2, COLOR_GRID_ACTIVE_ACCENT);
                int handleX = actX + drawW - 4;
                int handleY = actY + drawH - 4;
                if (handleX + 5 <= maxX && handleY + 5 <= maxY) {
                    ChDrawRect(win->canv, handleX, handleY, 5, 5, COLOR_GRID_ACTIVE_ACCENT);
                }
            }
        }
    }

    /* Slim Scrollbars */
    if (gridVisH > 24) {
        int trackH = gridVisH - 8;
        int thumbH = (trackH * 20) / SHEET_MAX_ROWS;
        if (thumbH < 18) thumbH = 18;
        int maxScrollR = SHEET_MAX_ROWS - 10;
        int thumbY = gridTop + 4 + ((trackH - thumbH) * grid->scrollRow) / (maxScrollR > 0 ? maxScrollR : 1);
        ChDrawRect(win->canv, maxX - 5, thumbY, 4, thumbH, 0xFFBDC1C6);
    }
    if (gridVisW > 24) {
        int trackW = gridVisW - 12;
        int thumbW = (trackW * 12) / SHEET_MAX_COLS;
        if (thumbW < 20) thumbW = 20;
        int maxScrollC = SHEET_MAX_COLS - 4;
        int thumbX = gridLeft + 4 + ((trackW - thumbW) * grid->scrollCol) / (maxScrollC > 0 ? maxScrollC : 1);
        ChDrawRect(win->canv, thumbX, maxY - 5, thumbW, 4, 0xFFBDC1C6);
    }

    /* Color-coded formula range highlights when editing a formula */
    if (grid->OnGetFormulaExpr) {
        const char* expr = grid->OnGetFormulaExpr(grid);
        if (expr && expr[0] == '=') {
            static const uint32_t kRefColors[5] = { 0xFFEA4335, 0xFF9334E6, 0xFF00ACC1, 0xFFF29900, 0xFF1A73E8 };
            SheetRange refs[8];
            int rcnt = SheetExtractFormulaRefs(expr, refs, 8);
            for (int ri = 0; ri < rcnt; ri++) {
                int rx = GetColX(grid, tab, refs[ri].startCol);
                int ry = GetRowY(grid, tab, refs[ri].startRow);
                int rw = 0, rh = 0;
                for (int cc = refs[ri].startCol; cc <= refs[ri].endCol; cc++) {
                    if (!SheetTabIsColHidden(tab, cc)) rw += tab->colWidths[cc];
                }
                for (int rr = refs[ri].startRow; rr <= refs[ri].endRow; rr++) {
                    if (!SheetTabIsRowHidden(tab, rr)) rh += tab->rowHeights[rr];
                }
                if (rx < maxX && ry < maxY && rw > 2 && rh > 2) {
                    if (rx + rw > maxX) rw = maxX - rx;
                    if (ry + rh > maxY) rh = maxY - ry;
                    ChDrawRectUnfilled(win->canv, rx, ry, rw, rh, kRefColors[ri % 5]);
                    ChDrawRectUnfilled(win->canv, rx + 1, ry + 1, rw - 2, rh - 2, kRefColors[ri % 5]);
                }
            }
        }
    }

    /* Trace Precedents visual dependency arrows */
    if (grid->tracePrecedents) {
        SheetCell* ac = SheetTabGetCell(tab, grid->activeRow, grid->activeCol);
        if (ac && SheetCellRaw(ac)[0] == '=') {
            SheetRange refs[8];
            int rcnt = SheetExtractFormulaRefs(SheetCellRaw(ac), refs, 8);
            int dstX = GetColX(grid, tab, grid->activeCol) + tab->colWidths[grid->activeCol] / 2;
            int dstY = GetRowY(grid, tab, grid->activeRow) + tab->rowHeights[grid->activeRow] / 2;
            for (int ri = 0; ri < rcnt; ri++) {
                int sx = GetColX(grid, tab, refs[ri].startCol) + 12;
                int sy = GetRowY(grid, tab, refs[ri].startRow) + 10;
                if (sx >= gridLeft && sx < maxX && sy >= gridTop && sy < maxY &&
                    dstX >= gridLeft && dstX < maxX && dstY >= gridTop && dstY < maxY) {
                    ChDrawLine(win->canv, sx, sy, dstX, dstY, 0xFF1A73E8);
                    ChDrawFilledCircleAA(win->canv, sx, sy, 3, 0xFF1A73E8);
                    ChDrawFilledCircleAA(win->canv, dstX, dstY, 3, 0xFF107C41);
                }
            }
        }
    }

    SheetChartPaintAll(win, grid->font, tab, wid->x, wid->y, wid->w, wid->h);
    if (grid->isEditing) {
        DrawActiveInCellEditor(grid, win, tab, maxX, maxY);
    }

    ChDrawHorizontalLine(win->canv, wid->x, maxY - 1, wid->w, COLOR_GRID_HEADER_BORDER);
}

void SheetGridRepaint(SheetGridWidget* grid, ChWindow* win) {
    if (!grid || !win) return;
    if (grid->base.ChPaintHandler) {
        grid->base.ChPaintHandler((ChWidget*)grid, win);
    }
    SheetWindowUpdate(win, grid->base.x, grid->base.y, grid->base.w, grid->base.h, false);
}

void SheetGridRepaintActiveCell(SheetGridWidget* grid, ChWindow* win) {
    if (!grid || !win) return;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;

    if ((grid->activeCol >= tab->freezeCol && grid->activeCol < grid->scrollCol) ||
        (grid->activeRow >= tab->freezeRow && grid->activeRow < grid->scrollRow)) return;

    int actX = GetColX(grid, tab, grid->activeCol);
    int actY = GetRowY(grid, tab, grid->activeRow);
    int actW = tab->colWidths[grid->activeCol];
    int actH = tab->rowHeights[grid->activeRow];

    int maxX = grid->base.x + grid->base.w;
    int maxY = grid->base.y + grid->base.h;
    if (grid->isEditing) {
        ChFontSetSize(grid->font, 13);
        int fullW = (int)ChFontGetWidth(grid->font, grid->editBuffer);
        if (fullW + 20 > actW) {
            SheetGridRepaint(grid, win);
            return;
        }
    }
    if (actX >= maxX || actY >= maxY) return;
    int drawW = (actX + actW > maxX) ? (maxX - actX) : actW;
    int drawH = (actY + actH > maxY) ? (maxY - actY) : actH;
    if (drawW <= 2 || drawH <= 2) return;

    ChDrawRect(win->canv, actX + 1, actY + 1, drawW - 2, drawH - 2, COLOR_GRID_CELL_BG);
    ChFontSetSize(grid->font, 13);
    ChRect clip = {actX + 4, actY + 2, drawW - 8, drawH - 4};
    ChFontDrawTextClipped(win->canv, grid->font, grid->editBuffer, actX + 4, actY + 15, COLOR_GRID_TEXT, &clip);
    DrawEditCursor(win, grid->font, grid->editBuffer, grid->editCursor,
                   actX + 4, actY, actX + drawW - 4, drawH);

    ChDrawRectUnfilled(win->canv, actX, actY, drawW, drawH, COLOR_GRID_ACTIVE_ACCENT);
    ChDrawRectUnfilled(win->canv, actX + 1, actY + 1, drawW - 2, drawH - 2, COLOR_GRID_ACTIVE_ACCENT);
    int handleX = actX + drawW - 4;
    int handleY = actY + drawH - 4;
    if (handleX + 5 <= maxX && handleY + 5 <= maxY) {
        ChDrawRect(win->canv, handleX, handleY, 5, 5, COLOR_GRID_ACTIVE_ACCENT);
    }

    SheetWindowUpdate(win, actX, actY, drawW, drawH, false);
}

void SheetGridRepaintCell(SheetGridWidget* grid, ChWindow* win, int col, int row) {
    if (!grid || !win) return;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;
    if ((col >= tab->freezeCol && col < grid->scrollCol) ||
        (row >= tab->freezeRow && row < grid->scrollRow)) return;

    SheetCell* cell = SheetTabGetCell(tab, row, col);
    if (cell && cell->mergeId >= 0) {
        SheetGridRepaint(grid, win);
        return;
    }

    int cx = GetColX(grid, tab, col);
    int cy = GetRowY(grid, tab, row);
    int cw = tab->colWidths[col];
    int ch = tab->rowHeights[row];

    int maxX = grid->base.x + grid->base.w;
    int maxY = grid->base.y + grid->base.h;
    if (cx >= maxX || cy >= maxY) return;

    int drawW = (cx + cw > maxX) ? (maxX - cx) : cw;
    int drawH = (cy + ch > maxY) ? (maxY - cy) : ch;
    if (drawW <= 2 || drawH <= 2) return;

    ChDrawRect(win->canv, cx, cy, drawW, drawH, cell ? cell->bgColor : COLOR_GRID_CELL_BG);
    ChDrawHorizontalLine(win->canv, cx, cy, drawW, COLOR_GRID_LINE);
    ChDrawVerticalLine(win->canv, cx, cy, drawH, COLOR_GRID_LINE);
    if (cx + cw <= maxX) ChDrawVerticalLine(win->canv, cx + cw, cy, drawH, COLOR_GRID_LINE);
    if (cy + ch <= maxY) ChDrawHorizontalLine(win->canv, cx, cy + ch, drawW, COLOR_GRID_LINE);

    if (cell) DrawCellBorders(win, cell, cx, cy, drawW, drawH);
    ChFontSetSize(grid->font, 13);
    DrawCellContent(grid, win, tab, row, col, cx, cy, drawW, drawH, maxX);

    if (col == grid->activeCol && row == grid->activeRow) {
        ChDrawRectUnfilled(win->canv, cx, cy, drawW, drawH, COLOR_GRID_ACTIVE_ACCENT);
        ChDrawRectUnfilled(win->canv, cx + 1, cy + 1, drawW - 2, drawH - 2, COLOR_GRID_ACTIVE_ACCENT);
        int handleX = cx + drawW - 4;
        int handleY = cy + drawH - 4;
        if (handleX + 5 <= maxX && handleY + 5 <= maxY) {
            ChDrawRect(win->canv, handleX, handleY, 5, 5, COLOR_GRID_ACTIVE_ACCENT);
        }
    }

    SheetWindowUpdate(win, cx, cy, drawW + 1, drawH + 1, false);
}

bool SheetGridScrollBy(SheetGridWidget* grid, ChWindow* win, int dCol, int dRow, bool repaint) {
    if (!grid) return false;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    int minC = tab ? tab->freezeCol : 0;
    int minR = tab ? tab->freezeRow : 0;

    int oldC = grid->scrollCol;
    int oldR = grid->scrollRow;

    grid->scrollCol += dCol;
    if (grid->scrollCol < minC) grid->scrollCol = minC;
    if (grid->scrollCol > SHEET_MAX_COLS - 4) grid->scrollCol = SHEET_MAX_COLS - 4;

    grid->scrollRow += dRow;
    if (grid->scrollRow < minR) grid->scrollRow = minR;
    if (grid->scrollRow > SHEET_MAX_ROWS - 5) grid->scrollRow = SHEET_MAX_ROWS - 5;

    bool changed = (grid->scrollCol != oldC || grid->scrollRow != oldR);
    if (changed && repaint && win) {
        SheetGridRepaint(grid, win);
    }
    return changed;
}

void SheetGridAutoFitCol(SheetGridWidget* grid, int col) {
    if (!grid || col < 0 || col >= SHEET_MAX_COLS) return;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;

    ChFontSetSize(grid->font, 13);
    int maxW = 36;
    int maxR = (tab->maxUsedRow >= 0) ? tab->maxUsedRow : 0;
    for (int r = 0; r <= maxR; r++) {
        SheetCell* cell = SheetTabGetCell(tab, r, col);
        if (cell && SheetCellDisp(cell)[0] != '\0') {
            int w = (int)ChFontGetWidth(grid->font, (char*)SheetCellDisp(cell));
            if (w > maxW) maxW = w;
        }
    }
    int finalW = maxW + 16;
    if (finalW < 40) finalW = 40;
    if (finalW > 280) finalW = 280;
    tab->colWidths[col] = (int16_t)finalW;
}

/* -------------------------------------------------------------
 * Clipboard (Copy / Cut / Relative Paste / Paste Values)
 * ------------------------------------------------------------- */

static SheetCell* g_ClipCells = NULL;
static int g_ClipCols = 0;
static int g_ClipRows = 0;
static int g_ClipSrcCol = 0;
static int g_ClipSrcRow = 0;

void SheetGridCopySelection(SheetGridWidget* grid) {
    if (!grid) return;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;

    int cols = grid->selRange.endCol - grid->selRange.startCol + 1;
    int rows = grid->selRange.endRow - grid->selRange.startRow + 1;
    if (cols <= 0 || rows <= 0) return;

    SheetCell* buf = (SheetCell*)calloc((size_t)(cols * rows), sizeof(SheetCell));
    if (!buf) return;

    int idx = 0;
    for (int r = grid->selRange.startRow; r <= grid->selRange.endRow; r++) {
        for (int c = grid->selRange.startCol; c <= grid->selRange.endCol; c++) {
            buf[idx].bgColor = 0xFFFFFFFF;
            buf[idx].textColor = 0xFF000000;
            buf[idx].cachedTextW = -1;
            buf[idx].mergeId = -1;
            SheetCell* src = SheetTabGetCell(tab, r, c);
            if (src) {
                buf[idx] = *src;
                buf[idx].raw.heap = NULL; buf[idx].raw.cap = 0;
                buf[idx].disp.heap = NULL; buf[idx].disp.cap = 0;
                SheetStrSet(&buf[idx].raw, SheetCellRaw(src));
                SheetStrSet(&buf[idx].disp, SheetCellDisp(src));
            }
            idx++;
        }
    }
    if (g_ClipCells) {
        for (int i = 0; i < g_ClipCols * g_ClipRows; i++) {
            SheetStrFree(&g_ClipCells[i].raw);
            SheetStrFree(&g_ClipCells[i].disp);
        }
        free(g_ClipCells);
    }
    g_ClipCells = buf;
    g_ClipCols = cols;
    g_ClipRows = rows;
    g_ClipSrcCol = grid->selRange.startCol;
    g_ClipSrcRow = grid->selRange.startRow;
}

void SheetGridCutSelection(SheetGridWidget* grid, ChWindow* win) {
    if (!grid) return;
    SheetGridCopySelection(grid);
    SheetModelClearRange(grid->workbook, &grid->selRange);
    if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
    SheetGridRepaint(grid, win);
}

void SheetGridPasteSelection(SheetGridWidget* grid, ChWindow* win, bool valuesOnly) {
    if (!grid || !g_ClipCells || g_ClipCols <= 0 || g_ClipRows <= 0) return;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;

    int endC = grid->activeCol + g_ClipCols - 1;
    int endR = grid->activeRow + g_ClipRows - 1;
    if (endC >= SHEET_MAX_COLS) endC = SHEET_MAX_COLS - 1;
    if (endR >= SHEET_MAX_ROWS) endR = SHEET_MAX_ROWS - 1;

    SheetRange dstRange = {grid->activeCol, grid->activeRow, endC, endR};
    SheetModelPushUndo(grid->workbook, &dstRange);

    int baseDCol = grid->activeCol - g_ClipSrcCol;
    int baseDRow = grid->activeRow - g_ClipSrcRow;

    for (int dr = 0; dr < g_ClipRows && (grid->activeRow + dr) < SHEET_MAX_ROWS; dr++) {
        for (int dc = 0; dc < g_ClipCols && (grid->activeCol + dc) < SHEET_MAX_COLS; dc++) {
            int tr = grid->activeRow + dr;
            int tc = grid->activeCol + dc;
            SheetCell* dst = SheetTabGetOrCreateCell(tab, tr, tc);
            if (!dst) continue;
            SheetCell* src = &g_ClipCells[dr * g_ClipCols + dc];
            SheetStrFree(&dst->raw);
            SheetStrFree(&dst->disp);
            *dst = *src;
            dst->raw.heap = NULL; dst->raw.cap = 0;
            dst->disp.heap = NULL; dst->disp.cap = 0;
            dst->mergeId = -1;
            dst->cachedTextW = -1;

            if (valuesOnly) {
                SheetStrSet(&dst->raw, SheetCellDisp(src));
                SheetStrSet(&dst->disp, SheetCellDisp(src));
            } else {
                const char* srcRaw = SheetCellRaw(src);
                if (srcRaw[0] == '=') {
                    char shifted[SHEET_CELL_TEXT_LEN];
                    SheetRewriteFormulaRefs(srcRaw, shifted, sizeof(shifted), baseDCol, baseDRow, false, -1, -1);
                    SheetStrSet(&dst->raw, shifted);
                } else {
                    SheetStrSet(&dst->raw, srcRaw);
                }
                SheetStrSet(&dst->disp, SheetCellDisp(src));
            }
        }
    }

    SheetModelRecomputeTabMeta(tab);
    grid->selRange = dstRange;
    grid->workbook->isDirty = true;
    SheetEvaluateWorkbook(grid->workbook);
    if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
    SheetGridRepaint(grid, win);
}

/* Apply interactive Fill Handle drag */
static void ApplyFillHandle(SheetGridWidget* grid, ChWindow* win) {
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;

    int sC = grid->selRange.startCol, sR = grid->selRange.startRow;
    int eC = grid->selRange.endCol, eR = grid->selRange.endRow;
    int fC = grid->fillEndCol, fR = grid->fillEndRow;
    if (fC <= eC && fR <= eR) return;

    SheetRange dstRange = {sC, sR, fC > eC ? fC : eC, fR > eR ? fR : eR};
    SheetModelPushUndo(grid->workbook, &dstRange);

    int srcW = eC - sC + 1;
    int srcH = eR - sR + 1;

    for (int r = sR; r <= dstRange.endRow; r++) {
        for (int c = sC; c <= dstRange.endCol; c++) {
            if (r <= eR && c <= eC) continue;
            int sr = sR + ((r - sR) % srcH);
            int sc = sC + ((c - sC) % srcW);
            SheetCell* src = SheetTabGetCell(tab, sr, sc);
            if (!src) continue;
            SheetCell* dst = SheetTabGetOrCreateCell(tab, r, c);
            if (!dst) continue;

            SheetStrFree(&dst->raw);
            SheetStrFree(&dst->disp);
            *dst = *src;
            dst->raw.heap = NULL; dst->raw.cap = 0;
            dst->disp.heap = NULL; dst->disp.cap = 0;
            dst->mergeId = -1;
            dst->cachedTextW = -1;

            const char* raw = SheetCellRaw(src);
            if (raw[0] == '=') {
                char shifted[SHEET_CELL_TEXT_LEN];
                SheetRewriteFormulaRefs(raw, shifted, sizeof(shifted), c - sc, r - sr, false, -1, -1);
                SheetStrSet(&dst->raw, shifted);
            } else if (src->type == CELL_TYPE_NUMBER) {
                double step = 0.0;
                if (srcH >= 2 && r > eR) {
                    SheetCell* c0 = SheetTabGetCell(tab, sR, sc);
                    SheetCell* c1 = SheetTabGetCell(tab, sR + 1, sc);
                    if (c0 && c1 && c0->type == CELL_TYPE_NUMBER && c1->type == CELL_TYPE_NUMBER) {
                        step = c1->computedValue - c0->computedValue;
                    }
                } else if (srcW >= 2 && c > eC) {
                    SheetCell* c0 = SheetTabGetCell(tab, sr, sC);
                    SheetCell* c1 = SheetTabGetCell(tab, sr, sC + 1);
                    if (c0 && c1 && c0->type == CELL_TYPE_NUMBER && c1->type == CELL_TYPE_NUMBER) {
                        step = c1->computedValue - c0->computedValue;
                    }
                }
                if (step != 0.0) {
                    int dist = (r > eR) ? (r - sr) : (c - sc);
                    double newVal = src->computedValue + step * (double)dist;
                    char numBuf[64];
                    SheetFormatNumber(newVal, numBuf, sizeof(numBuf));
                    SheetStrSet(&dst->raw, numBuf);
                } else {
                    SheetStrSet(&dst->raw, raw);
                }
            } else {
                SheetStrSet(&dst->raw, raw);
            }
        }
    }

    SheetModelRecomputeTabMeta(tab);
    grid->selRange = dstRange;
    grid->workbook->isDirty = true;
    SheetEvaluateWorkbook(grid->workbook);
    if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
    SheetGridRepaint(grid, win);
}

/* -------------------------------------------------------------
 * Mouse Hit Testing & Event Handler
 * ------------------------------------------------------------- */

static void LocateCellAt(SheetGridWidget* grid, SheetTab* tab, int localX, int localY, int* outCol, int* outRow) {
    int col = -1;
    int curX = SHEET_ROW_HEADER_W;
    for (int c = 0; c < tab->freezeCol && c < SHEET_MAX_COLS; c++) {
        int w = tab->colWidths[c];
        if (localX >= curX && localX < curX + w) { col = c; break; }
        curX += w;
    }
    if (col < 0) {
        int startC = (grid->scrollCol < tab->freezeCol) ? tab->freezeCol : grid->scrollCol;
        for (int c = startC; c < SHEET_MAX_COLS; c++) {
            int w = tab->colWidths[c];
            if (localX >= curX && localX < curX + w) { col = c; break; }
            curX += w;
        }
    }

    int row = -1;
    int curY = SHEET_COL_HEADER_H;
    for (int r = 0; r < tab->freezeRow && r < SHEET_MAX_ROWS; r++) {
        if (SheetTabIsRowHidden(tab, r)) continue;
        int h = tab->rowHeights[r];
        if (localY >= curY && localY < curY + h) { row = r; break; }
        curY += h;
    }
    if (row < 0) {
        int startR = (grid->scrollRow < tab->freezeRow) ? tab->freezeRow : grid->scrollRow;
        for (int r = startR; r < SHEET_MAX_ROWS; r++) {
            if (SheetTabIsRowHidden(tab, r)) continue;
            int h = tab->rowHeights[r];
            if (localY >= curY && localY < curY + h) { row = r; break; }
            curY += h;
        }
    }

    if (outCol) *outCol = col;
    if (outRow) *outRow = row;
}

static void SheetGridMouseEvent(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    SheetGridWidget* grid = (SheetGridWidget*)wid;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return;
    if (grid->OnPreMouse && grid->OnPreMouse(grid, win, x, y)) return;

    bool shift = ChitralekhaKeyGetShift();

    if (button == DEODHAI_MOUSE_MSG_SCROLL_UP) {
        if (shift) SheetGridScrollBy(grid, win, -2, 0, true);
        else SheetGridScrollBy(grid, win, 0, -2, true);
        return;
    } else if (button == DEODHAI_MOUSE_MSG_SCROLL_DOWN) {
        if (shift) SheetGridScrollBy(grid, win, 2, 0, true);
        else SheetGridScrollBy(grid, win, 0, 2, true);
        return;
    }

    if (button == 2) {
        if (win && win->info && grid->OnHeaderRightClick) {
            int lx = x - win->info->x - wid->x;
            int ly = y - win->info->y - wid->y;
            if (ly >= 0 && ly < SHEET_COL_HEADER_H && lx >= SHEET_ROW_HEADER_W) {
                int hc = -1;
                LocateCellAt(grid, tab, lx, SHEET_COL_HEADER_H + 2, &hc, NULL);
                if (hc >= 0) { grid->OnHeaderRightClick(grid, win, true, hc, x, y); return; }
            } else if (lx >= 0 && lx < SHEET_ROW_HEADER_W && ly >= SHEET_COL_HEADER_H) {
                int hr = -1;
                LocateCellAt(grid, tab, SHEET_ROW_HEADER_W + 2, ly, NULL, &hr);
                if (hr >= 0) { grid->OnHeaderRightClick(grid, win, false, hr, x, y); return; }
            }
        }
        if (grid->OnRightClick) {
            grid->OnRightClick(grid, win, x, y);
        }
        return;
    }

    if (button == 0) {
        if (tab->chartCount > 0 && win && win->info) {
            int rx = x - win->info->x;
            int ry = y - win->info->y;
            if (SheetChartMouseEvent(grid->workbook, rx, ry, 0, wid->x, wid->y, wid->w, wid->h)) {
                SheetGridRepaint(grid, win);
                return;
            }
        }
        if (grid->isFillDragging) {
            grid->isFillDragging = false;
            ApplyFillHandle(grid, win);
        }
        grid->isRangeSelecting = false;
        grid->isResizingCol = false;
        grid->isResizingRow = false;
        return;
    }

    if (button != 1) return;
    if (!win || !win->info) return;

    int localX = x - win->info->x - wid->x;
    int localY = y - win->info->y - wid->y;

    if (tab->chartCount > 0) {
        int rx = x - win->info->x;
        int ry = y - win->info->y;
        if (SheetChartMouseEvent(grid->workbook, rx, ry, button, wid->x, wid->y, wid->w, wid->h)) {
            SheetGridRepaint(grid, win);
            return;
        }
    }

    if (grid->isResizingCol) {
        int newW = grid->resizeStartW + (x - grid->resizeStartX);
        if (newW < 32) newW = 32;
        if (newW > 320) newW = 320;
        if (tab->colWidths[grid->resizingColIdx] != (int16_t)newW) {
            tab->colWidths[grid->resizingColIdx] = (int16_t)newW;
            SheetGridRepaint(grid, win);
        }
        return;
    }
    if (grid->isResizingRow) {
        int newH = grid->resizeStartH + (y - grid->resizeStartY);
        if (newH < 16) newH = 16;
        if (newH > 120) newH = 120;
        if (tab->rowHeights[grid->resizingRowIdx] != (int16_t)newH) {
            tab->rowHeights[grid->resizingRowIdx] = (int16_t)newH;
            SheetGridRepaint(grid, win);
        }
        return;
    }

    if (grid->isFillDragging) {
        int dCol = -1, dRow = -1;
        LocateCellAt(grid, tab, localX, localY, &dCol, &dRow);
        if (dCol >= 0 && dRow >= 0) {
            int newFC = (dCol >= grid->selRange.endCol) ? dCol : grid->selRange.endCol;
            int newFR = (dRow >= grid->selRange.endRow) ? dRow : grid->selRange.endRow;
            if (newFC != grid->fillEndCol || newFR != grid->fillEndRow) {
                grid->fillEndCol = newFC;
                grid->fillEndRow = newFR;
                SheetGridRepaint(grid, win);
            }
        }
        return;
    }

    if (grid->isRangeSelecting) {
        int dragCol = -1, dragRow = -1;
        LocateCellAt(grid, tab, localX, localY, &dragCol, &dragRow);
        if (dragCol >= 0 && dragRow >= 0) {
            int sC = (grid->anchorCol <= dragCol) ? grid->anchorCol : dragCol;
            int eC = (grid->anchorCol <= dragCol) ? dragCol : grid->anchorCol;
            int sR = (grid->anchorRow <= dragRow) ? grid->anchorRow : dragRow;
            int eR = (grid->anchorRow <= dragRow) ? dragRow : grid->anchorRow;
            if (sC != grid->selRange.startCol || eC != grid->selRange.endCol ||
                sR != grid->selRange.startRow || eR != grid->selRange.endRow) {
                grid->selRange.startCol = sC;
                grid->selRange.endCol = eC;
                grid->selRange.startRow = sR;
                grid->selRange.endRow = eR;
                if (grid->OnFormulaPoint && grid->OnFormulaPoint(grid, win, sC, sR, eC, eR)) {
                    SheetGridRepaint(grid, win);
                    return;
                }
                if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
                SheetGridRepaint(grid, win);
            }
        }
        return;
    }

    /* Column header click or divider resize / double-click auto-fit */
    if (localY >= 0 && localY < SHEET_COL_HEADER_H && localX >= SHEET_ROW_HEADER_W) {
        int visCols[64], colX[64], colW[64];
        int nCols = BuildVisibleCols(grid, tab, wid->x + wid->w, visCols, colX, colW);
        for (int ci = 0; ci < nCols; ci++) {
            int c = visCols[ci];
            int cx = colX[ci] - wid->x;
            int rightEdge = cx + tab->colWidths[c];
            if (localX >= rightEdge - 4 && localX <= rightEdge + 4) {
                size_t now = _KeGetSystemTimerTick();
                if (grid->lastDivCol == c && (now - grid->lastDivClickTick < 500)) {
                    SheetGridAutoFitCol(grid, c);
                    grid->lastDivCol = -1;
                    SheetGridRepaint(grid, win);
                    return;
                }
                grid->lastDivCol = c;
                grid->lastDivClickTick = now;
                grid->isResizingCol = true;
                grid->resizingColIdx = c;
                grid->resizeStartX = x;
                grid->resizeStartW = tab->colWidths[c];
                return;
            }
            if (localX >= cx && localX < rightEdge) {
                if (grid->isEditing) SheetGridCommitEdit(grid, win);
                grid->activeCol = c;
                grid->activeRow = grid->scrollRow;
                grid->anchorCol = c;
                grid->anchorRow = 0;
                grid->selRange.startCol = c;
                grid->selRange.endCol = c;
                grid->selRange.startRow = 0;
                grid->selRange.endRow = (tab->maxUsedRow > 0) ? tab->maxUsedRow : 99;
                if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
                SheetGridRepaint(grid, win);
                return;
            }
        }
        return;
    }

    /* Row header click or divider resize */
    if (localX >= 0 && localX < SHEET_ROW_HEADER_W && localY >= SHEET_COL_HEADER_H) {
        int visRows[64], rowY[64], rowH[64];
        int nRows = BuildVisibleRows(grid, tab, wid->y + wid->h, visRows, rowY, rowH);
        for (int ri = 0; ri < nRows; ri++) {
            int r = visRows[ri];
            int ry = rowY[ri] - wid->y;
            int bottomEdge = ry + tab->rowHeights[r];
            if (localY >= bottomEdge - 4 && localY <= bottomEdge + 4) {
                grid->isResizingRow = true;
                grid->resizingRowIdx = r;
                grid->resizeStartY = y;
                grid->resizeStartH = tab->rowHeights[r];
                return;
            }
            if (localY >= ry && localY < bottomEdge) {
                if (grid->isEditing) SheetGridCommitEdit(grid, win);
                grid->activeCol = grid->scrollCol;
                grid->activeRow = r;
                grid->anchorCol = 0;
                grid->anchorRow = r;
                grid->selRange.startCol = 0;
                grid->selRange.endCol = (tab->maxUsedCol > 0) ? tab->maxUsedCol : 25;
                grid->selRange.startRow = r;
                grid->selRange.endRow = r;
                if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
                SheetGridRepaint(grid, win);
                return;
            }
        }
        return;
    }

    if (localX < SHEET_ROW_HEADER_W || localY < SHEET_COL_HEADER_H) return;

    /* Check fill handle hit on active cell */
    int actLocalX = GetColX(grid, tab, grid->activeCol) - wid->x;
    int actLocalY = GetRowY(grid, tab, grid->activeRow) - wid->y;
    int handleLocalX = actLocalX + tab->colWidths[grid->activeCol];
    int handleLocalY = actLocalY + tab->rowHeights[grid->activeRow];
    if (!grid->isEditing &&
        localX >= handleLocalX - 6 && localX <= handleLocalX + 5 &&
        localY >= handleLocalY - 6 && localY <= handleLocalY + 5) {
        grid->isFillDragging = true;
        grid->fillEndCol = grid->selRange.endCol;
        grid->fillEndRow = grid->selRange.endRow;
        return;
    }

    int clickedCol = -1, clickedRow = -1;
    LocateCellAt(grid, tab, localX, localY, &clickedCol, &clickedRow);

    if (clickedCol >= 0 && clickedRow >= 0) {
        /* Route merged interior click to anchor cell */
        SheetCell* mc = SheetTabGetCell(tab, clickedRow, clickedCol);
        if (mc && mc->mergeId >= 0 && mc->mergeId < tab->mergeCount && tab->merges[mc->mergeId].active) {
            clickedCol = tab->merges[mc->mergeId].startCol;
            clickedRow = tab->merges[mc->mergeId].startRow;
        }

        /* Formula Pointing: if editing a formula, insert ref and keep active cell */
        if (grid->OnFormulaPoint && grid->OnFormulaPoint(grid, win, clickedCol, clickedRow, clickedCol, clickedRow)) {
            grid->anchorCol = clickedCol;
            grid->anchorRow = clickedRow;
            grid->selRange.startCol = clickedCol;
            grid->selRange.endCol = clickedCol;
            grid->selRange.startRow = clickedRow;
            grid->selRange.endRow = clickedRow;
            grid->isRangeSelecting = true;
            SheetGridRepaint(grid, win);
            return;
        }

        /* Data validation dropdown arrow click on right edge */
        if (tab->valRuleCount > 0 && SheetModelGetValRule(tab, clickedRow, clickedCol) != NULL) {
            int cx = GetColX(grid, tab, clickedCol) - wid->x;
            if (localX >= cx + tab->colWidths[clickedCol] - 16 && grid->OnValidationClick) {
                grid->activeCol = clickedCol;
                grid->activeRow = clickedRow;
                grid->anchorCol = clickedCol;
                grid->anchorRow = clickedRow;
                grid->selRange.startCol = clickedCol;
                grid->selRange.endCol = clickedCol;
                grid->selRange.startRow = clickedRow;
                grid->selRange.endRow = clickedRow;
                if (grid->OnValidationClick(grid, win, clickedCol, clickedRow)) return;
            }
        }

        if (shift) {
            if (grid->isEditing) SheetGridCommitEdit(grid, win);
            grid->selRange.startCol = (grid->anchorCol <= clickedCol) ? grid->anchorCol : clickedCol;
            grid->selRange.endCol   = (grid->anchorCol <= clickedCol) ? clickedCol : grid->anchorCol;
            grid->selRange.startRow = (grid->anchorRow <= clickedRow) ? grid->anchorRow : clickedRow;
            grid->selRange.endRow   = (grid->anchorRow <= clickedRow) ? clickedRow : grid->anchorRow;
            grid->activeCol = clickedCol;
            grid->activeRow = clickedRow;
            if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
            SheetGridRepaint(grid, win);
        } else if (clickedCol == grid->activeCol && clickedRow == grid->activeRow) {
            if (!grid->isEditing) {
                SheetGridStartEdit(grid, win, NULL);
                SheetGridRepaintActiveCell(grid, win);
            }
        } else {
            int prevCol = grid->activeCol;
            int prevRow = grid->activeRow;
            bool wasRange = (grid->selRange.startCol != grid->selRange.endCol ||
                             grid->selRange.startRow != grid->selRange.endRow);

            if (grid->isEditing) SheetGridCommitEdit(grid, win);
            grid->activeCol = clickedCol;
            grid->activeRow = clickedRow;
            grid->anchorCol = clickedCol;
            grid->anchorRow = clickedRow;
            grid->selRange.startCol = clickedCol;
            grid->selRange.endCol = clickedCol;
            grid->selRange.startRow = clickedRow;
            grid->selRange.endRow = clickedRow;
            grid->isRangeSelecting = true;

            if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
            if (!wasRange) {
                SheetGridRepaintCell(grid, win, prevCol, prevRow);
                SheetGridRepaintCell(grid, win, clickedCol, clickedRow);
            } else {
                SheetGridRepaint(grid, win);
            }
        }
    }
}

/* Key Event Handler */
bool SheetGridHandleKey(SheetGridWidget* grid, ChWindow* win, int keycode, char ascii) {
    if (!grid) return false;
    SheetTab* tab = SheetModelGetActiveTab(grid->workbook);
    if (!tab) return false;

    bool shift = ChitralekhaKeyGetShift();

    if (grid->isEditing) {
        if (keycode == SHEET_KEY_ENTER_STD || ascii == '\n' || ascii == '\r') {
            SheetGridCommitEdit(grid, win);
            if (!shift && grid->activeRow < SHEET_MAX_ROWS - 1) grid->activeRow++;
            else if (shift && grid->activeRow > 0) grid->activeRow--;
            grid->selRange.startCol = grid->activeCol;
            grid->selRange.endCol = grid->activeCol;
            grid->selRange.startRow = grid->activeRow;
            grid->selRange.endRow = grid->activeRow;
            SheetGridScrollToActive(grid);
            if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
            SheetGridRepaint(grid, win);
            return true;
        } else if (keycode == SHEET_KEY_TAB_STD || keycode == KEY_TAB || ascii == '\t') {
            SheetGridCommitEdit(grid, win);
            if (!shift && grid->activeCol < SHEET_MAX_COLS - 1) grid->activeCol++;
            else if (shift && grid->activeCol > 0) grid->activeCol--;
            grid->selRange.startCol = grid->activeCol;
            grid->selRange.endCol = grid->activeCol;
            grid->selRange.startRow = grid->activeRow;
            grid->selRange.endRow = grid->activeRow;
            SheetGridScrollToActive(grid);
            if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
            SheetGridRepaint(grid, win);
            return true;
        } else if (keycode == SHEET_KEY_ESC_STD || keycode == KEY_ESCAPE) {
            SheetGridCancelEdit(grid, win);
            SheetGridRepaint(grid, win);
            return true;
        } else if (keycode == SHEET_KEY_BS_STD || ascii == '\b') {
            int len = (int)strlen(grid->editBuffer);
            if (grid->editCursor > 0 && grid->editCursor <= len) {
                memmove(&grid->editBuffer[grid->editCursor - 1],
                        &grid->editBuffer[grid->editCursor],
                        (size_t)(len - grid->editCursor + 1));
                grid->editCursor--;
                SheetGridRepaintActiveCell(grid, win);
            }
            return true;
        } else if (keycode == SHEET_KEY_DEL_EXT || keycode == KEY_DELETE) {
            int len = (int)strlen(grid->editBuffer);
            if (grid->editCursor < len) {
                memmove(&grid->editBuffer[grid->editCursor],
                        &grid->editBuffer[grid->editCursor + 1],
                        (size_t)(len - grid->editCursor));
                SheetGridRepaintActiveCell(grid, win);
            }
            return true;
        } else if (keycode == SHEET_KEY_HOME_EXT || keycode == KEY_HOME) {
            if (grid->editCursor != 0) {
                grid->editCursor = 0;
                SheetGridRepaintActiveCell(grid, win);
            }
            return true;
        } else if (keycode == SHEET_KEY_END_EXT || keycode == KEY_END) {
            int len = (int)strlen(grid->editBuffer);
            if (grid->editCursor != len) {
                grid->editCursor = len;
                SheetGridRepaintActiveCell(grid, win);
            }
            return true;
        } else if (keycode == SHEET_KEY_LEFT_EXT || keycode == KEY_LEFT) {
            if (grid->editCursor > 0) {
                grid->editCursor--;
                SheetGridRepaintActiveCell(grid, win);
            }
            return true;
        } else if (keycode == SHEET_KEY_RIGHT_EXT || keycode == KEY_RIGHT) {
            if (grid->editCursor < (int)strlen(grid->editBuffer)) {
                grid->editCursor++;
                SheetGridRepaintActiveCell(grid, win);
            }
            return true;
        } else if (ascii >= 32 && ascii <= 126) {
            int len = (int)strlen(grid->editBuffer);
            if (len < (int)sizeof(grid->editBuffer) - 1) {
                memmove(&grid->editBuffer[grid->editCursor + 1],
                        &grid->editBuffer[grid->editCursor],
                        (size_t)(len - grid->editCursor + 1));
                grid->editBuffer[grid->editCursor] = ascii;
                grid->editCursor++;
                SheetGridRepaintActiveCell(grid, win);
            }
            return true;
        }
    } else {
        bool keyHandled = false;
        int prevCol = grid->activeCol;
        int prevRow = grid->activeRow;
        int prevScrollCol = grid->scrollCol;
        int prevScrollRow = grid->scrollRow;
        bool wasRange = (grid->selRange.startCol != grid->selRange.endCol ||
                         grid->selRange.startRow != grid->selRange.endRow);

        if (keycode == SHEET_KEY_UP_EXT || keycode == KEY_UP) {
            if (grid->activeRow > 0) { grid->activeRow--; keyHandled = true; }
        } else if (keycode == SHEET_KEY_DOWN_EXT || keycode == KEY_DOWN) {
            if (grid->activeRow < SHEET_MAX_ROWS - 1) { grid->activeRow++; keyHandled = true; }
        } else if (keycode == SHEET_KEY_LEFT_EXT || keycode == KEY_LEFT) {
            if (grid->activeCol > 0) { grid->activeCol--; keyHandled = true; }
        } else if (keycode == SHEET_KEY_RIGHT_EXT || keycode == KEY_RIGHT) {
            if (grid->activeCol < SHEET_MAX_COLS - 1) { grid->activeCol++; keyHandled = true; }
        } else if (keycode == SHEET_KEY_HOME_EXT || keycode == KEY_HOME) {
            grid->activeCol = 0; keyHandled = true;
        } else if (keycode == SHEET_KEY_END_EXT || keycode == KEY_END) {
            grid->activeCol = (tab->maxUsedCol > 0) ? tab->maxUsedCol : (SHEET_MAX_COLS - 1);
            keyHandled = true;
        } else if (keycode == SHEET_KEY_PGUP_EXT || keycode == KEY_PAGEUP) {
            grid->activeRow = (grid->activeRow > 10) ? grid->activeRow - 10 : 0;
            keyHandled = true;
        } else if (keycode == SHEET_KEY_PGDN_EXT || keycode == KEY_PAGEDOWN) {
            grid->activeRow = (grid->activeRow + 10 < SHEET_MAX_ROWS) ? grid->activeRow + 10 : SHEET_MAX_ROWS - 1;
            keyHandled = true;
        } else if (keycode == SHEET_KEY_ENTER_STD || ascii == '\n' || ascii == '\r') {
            if (!shift && grid->activeRow < SHEET_MAX_ROWS - 1) grid->activeRow++;
            else if (shift && grid->activeRow > 0) grid->activeRow--;
            keyHandled = true;
        } else if (keycode == SHEET_KEY_TAB_STD || keycode == KEY_TAB || ascii == '\t') {
            if (!shift && grid->activeCol < SHEET_MAX_COLS - 1) grid->activeCol++;
            else if (shift && grid->activeCol > 0) grid->activeCol--;
            keyHandled = true;
        } else if (keycode == SHEET_KEY_BS_STD || ascii == '\b' ||
                   keycode == SHEET_KEY_DEL_EXT || keycode == KEY_DELETE) {
            SheetModelClearRange(grid->workbook, &grid->selRange);
            if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);
            SheetGridRepaint(grid, win);
            return true;
        } else if (keycode == 0x3C || keycode == KEY_F2) {
            SheetGridStartEdit(grid, win, NULL);
            SheetGridRepaintActiveCell(grid, win);
            return true;
        } else if (ascii >= 32 && ascii <= 126) {
            char initStr[2] = {ascii, '\0'};
            SheetGridStartEdit(grid, win, initStr);
            SheetGridRepaintActiveCell(grid, win);
            return true;
        }

        if (keyHandled) {
            if (shift) {
                grid->selRange.startCol = (grid->anchorCol <= grid->activeCol) ? grid->anchorCol : grid->activeCol;
                grid->selRange.endCol   = (grid->anchorCol <= grid->activeCol) ? grid->activeCol : grid->anchorCol;
                grid->selRange.startRow = (grid->anchorRow <= grid->activeRow) ? grid->anchorRow : grid->activeRow;
                grid->selRange.endRow   = (grid->anchorRow <= grid->activeRow) ? grid->activeRow : grid->anchorRow;
            } else {
                grid->anchorCol = grid->activeCol;
                grid->anchorRow = grid->activeRow;
                grid->selRange.startCol = grid->activeCol;
                grid->selRange.endCol = grid->activeCol;
                grid->selRange.startRow = grid->activeRow;
                grid->selRange.endRow = grid->activeRow;
            }
            SheetGridScrollToActive(grid);
            if (grid->OnSelectionChanged) grid->OnSelectionChanged(grid, win);

            bool scrolled = (grid->scrollCol != prevScrollCol || grid->scrollRow != prevScrollRow);
            if (!scrolled && !shift && !wasRange) {
                SheetGridRepaintCell(grid, win, prevCol, prevRow);
                SheetGridRepaintCell(grid, win, grid->activeCol, grid->activeRow);
            } else {
                SheetGridRepaint(grid, win);
            }
            return true;
        }
    }

    return false;
}

SheetGridWidget* SheetGridCreate(int x, int y, int w, int h, SheetWorkbook* wb, ChFont* font) {
    SheetGridWidget* grid = (SheetGridWidget*)malloc(sizeof(SheetGridWidget));
    if (!grid) return NULL;
    memset(grid, 0, sizeof(SheetGridWidget));

    grid->base.x = x;
    grid->base.y = y;
    grid->base.w = w;
    grid->base.h = h;
    grid->base.visible = true;
    grid->base.ChPaintHandler = SheetGridPaint;
    grid->base.ChMouseEvent = SheetGridMouseEvent;

    grid->workbook = wb;
    grid->font = font;
    grid->lastDivCol = -1;
    return grid;
}
