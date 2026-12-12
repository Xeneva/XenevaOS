/**
 * @file sheet_chart.cpp
 * @brief Embedded Column, Line, and Pie chart renderer and interaction for XESheets
 */

#include "sheet_chart.h"
#include "sheet_model.h"
#include <draw.h>
#include <font.h>
#include <stdio.h>
#include <string.h>

static const uint32_t kChartPalette[6] = {
    0xFF1A73E8, 0xFF107C41, 0xFFF29900, 0xFFD93025, 0xFF9334E6, 0xFF00ACC1
};

static int g_DragChartIdx = -1;
static int g_DragOffX = 0;
static int g_DragOffY = 0;

static double ChartSin(double x) {
    /* Normalize to [-PI, PI] */
    const double pi = 3.141592653589793;
    while (x > pi) x -= 2.0 * pi;
    while (x < -pi) x += 2.0 * pi;
    double x2 = x * x;
    return x * (1.0 - x2 / 6.0 * (1.0 - x2 / 20.0 * (1.0 - x2 / 42.0)));
}

static double ChartCos(double x) {
    return ChartSin(x + 1.5707963267948966);
}

static int ExtractSeries(SheetTab* tab, const SheetRange* rng,
                         double* vals, char labels[][12], int maxPts) {
    if (!tab || !rng) return 0;
    int count = 0;
    bool multiCol = (rng->endCol > rng->startCol);
    int valCol = multiCol ? (rng->startCol + 1) : rng->startCol;
    int lblCol = rng->startCol;

    for (int r = rng->startRow; r <= rng->endRow && count < maxPts; r++) {
        SheetCell* vc = SheetTabGetCell(tab, r, valCol);
        if (!vc || (vc->type != CELL_TYPE_NUMBER && !(vc->type == CELL_TYPE_FORMULA && vc->error == CELL_ERR_NONE))) continue;
        vals[count] = vc->computedValue;
        if (multiCol) {
            SheetCell* lc = SheetTabGetCell(tab, r, lblCol);
            const char* txt = lc ? SheetCellDisp(lc) : "";
            if (txt[0]) {
                strncpy(labels[count], txt, 11);
                labels[count][11] = '\0';
            } else {
                snprintf(labels[count], 12, "%d", count + 1);
            }
        } else {
            snprintf(labels[count], 12, "%d", count + 1);
        }
        count++;
    }
    return count;
}

static void PaintSingleChart(ChWindow* win, ChFont* font, SheetTab* tab, SheetChart* ch,
                             int gridX, int gridY, int gridW, int gridH) {
    int cx = gridX + ch->x;
    int cy = gridY + ch->y;
    int cw = ch->w;
    int chH = ch->h;

    if (cx + cw > gridX + gridW) cx = gridX + gridW - cw;
    if (cy + chH > gridY + gridH) cy = gridY + gridH - chH;
    if (cx < gridX) cx = gridX;
    if (cy < gridY) cy = gridY;

    /* Card background, border, and title bar */
    ChDrawRect(win->canv, cx, cy, cw, chH, 0xFFFFFFFF);
    ChDrawRect(win->canv, cx, cy, cw, 22, 0xFFF1F3F4);
    ChDrawHorizontalLine(win->canv, cx, cy + 22, cw, 0xFFDADCE0);
    ChDrawRectUnfilled(win->canv, cx, cy, cw, chH, 0xFFBDC1C6);

    ChFontSetSize(font, 12);
    ChRect tclip = {cx + 6, cy + 2, cw - 28, 18};
    ChFontDrawTextClipped(win->canv, font, ch->title, cx + 6, cy + 15, 0xFF202124, &tclip);

    /* Close button [x] */
    int closeX = cx + cw - 18;
    int closeY = cy + 3;
    ChDrawRect(win->canv, closeX, closeY, 15, 15, 0xFFE8EAED);
    ChDrawRectUnfilled(win->canv, closeX, closeY, 15, 15, 0xFFBDC1C6);
    ChFontDrawText(win->canv, font, (char*)"x", closeX + 4, closeY + 12, 12, 0xFF5F6368);

    double vals[16];
    char labels[16][12];
    int n = ExtractSeries(tab, &ch->range, vals, labels, 16);
    int plotX = cx + 12;
    int plotY = cy + 28;
    int plotW = cw - 24;
    int plotH = chH - 44;

    if (n <= 0 || plotW < 20 || plotH < 20) {
        ChFontDrawText(win->canv, font, (char*)"No numeric data", plotX + 6, plotY + 20, 12, 0xFF70757A);
        return;
    }

    double minV = 0.0, maxV = 0.0, sumPos = 0.0;
    for (int i = 0; i < n; i++) {
        if (vals[i] < minV) minV = vals[i];
        if (vals[i] > maxV) maxV = vals[i];
        if (vals[i] > 0.0) sumPos += vals[i];
    }
    double span = maxV - minV;
    if (span <= 0.0) span = 1.0;

    if (ch->type == CHART_TYPE_COLUMN) {
        int baseLineY = plotY + (int)((maxV / span) * plotH);
        ChDrawHorizontalLine(win->canv, plotX, baseLineY, plotW, 0xFF9AA0A6);
        int slotW = plotW / n;
        int barW = slotW - 4;
        if (barW < 4) barW = 4;
        for (int i = 0; i < n; i++) {
            int bx = plotX + i * slotW + 2;
            int bh = (int)(((vals[i] >= 0 ? vals[i] : -vals[i]) / span) * (plotH - 4));
            if (bh < 2) bh = 2;
            int by = (vals[i] >= 0) ? (baseLineY - bh) : baseLineY;
            ChDrawRect(win->canv, bx, by, barW, bh, kChartPalette[i % 6]);
        }
    } else if (ch->type == CHART_TYPE_LINE) {
        ChDrawHorizontalLine(win->canv, plotX, plotY + plotH, plotW, 0xFFDADCE0);
        ChDrawVerticalLine(win->canv, plotX, plotY, plotH, 0xFFDADCE0);
        int prevX = 0, prevY = 0;
        for (int i = 0; i < n; i++) {
            int px = (n == 1) ? (plotX + plotW / 2) : (plotX + (i * (plotW - 8)) / (n - 1) + 4);
            int py = plotY + plotH - (int)(((vals[i] - minV) / span) * (plotH - 6)) - 3;
            if (i > 0) {
                ChDrawLine(win->canv, prevX, prevY, px, py, 0xFF1A73E8);
            }
            ChDrawFilledCircleAA(win->canv, px, py, 3, 0xFF107C41);
            prevX = px;
            prevY = py;
        }
    } else {
        /* Pie Chart: filled colored sectors + compact legend */
        int radius = (plotH < (plotW / 2) ? plotH : (plotW / 2)) / 2 - 2;
        if (radius < 16) radius = 16;
        int pcx = plotX + radius + 8;
        int pcy = plotY + plotH / 2;
        if (sumPos <= 0.0) sumPos = 1.0;

        double angleStart = 0.0;
        const double twoPi = 6.283185307179586;
        for (int i = 0; i < n; i++) {
            double v = vals[i] > 0.0 ? vals[i] : 0.0;
            double sweep = (v / sumPos) * twoPi;
            uint32_t col = kChartPalette[i % 6];
            int steps = (int)(sweep * radius * 1.5) + 2;
            for (int s = 0; s <= steps; s++) {
                double a = angleStart + (sweep * s) / (double)steps;
                int ex = pcx + (int)(ChartCos(a) * radius);
                int ey = pcy + (int)(ChartSin(a) * radius);
                ChDrawLine(win->canv, pcx, pcy, ex, ey, col);
            }
            angleStart += sweep;
        }
        ChDrawCircleUnfilled(win->canv, pcx, pcy, radius, 0xFFFFFFFF);

        int legX = pcx + radius + 12;
        int maxLeg = (plotH / 16);
        for (int i = 0; i < n && i < maxLeg && legX + 40 < cx + cw; i++) {
            int ly = plotY + i * 16;
            ChDrawRect(win->canv, legX, ly + 3, 8, 8, kChartPalette[i % 6]);
            ChFontDrawText(win->canv, font, labels[i], legX + 12, ly + 11, 11, 0xFF3C4043);
        }
    }
}

void SheetChartPaintAll(ChWindow* win, ChFont* font, SheetTab* tab,
                        int gridX, int gridY, int gridW, int gridH) {
    if (!win || !font || !tab || tab->chartCount <= 0) return;
    for (int i = 0; i < 4; i++) {
        if (tab->charts[i].active) {
            PaintSingleChart(win, font, tab, &tab->charts[i], gridX, gridY, gridW, gridH);
        }
    }
}

bool SheetChartMouseEvent(SheetWorkbook* wb, int relX, int relY, int button,
                          int gridX, int gridY, int gridW, int gridH) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return false;

    if (button == 0) {
        if (g_DragChartIdx >= 0) {
            g_DragChartIdx = -1;
            return true;
        }
        return false;
    }

    if (g_DragChartIdx >= 0 && button == 1) {
        SheetChart* ch = &tab->charts[g_DragChartIdx];
        if (ch->active) {
            int nx = (relX - gridX) - g_DragOffX;
            int ny = (relY - gridY) - g_DragOffY;
            if (nx < 0) nx = 0;
            if (ny < 0) ny = 0;
            if (nx + ch->w > gridW) nx = gridW - ch->w;
            if (ny + ch->h > gridH) ny = gridH - ch->h;
            ch->x = nx;
            ch->y = ny;
            wb->isDirty = true;
            return true;
        }
        g_DragChartIdx = -1;
    }

    if (button == 1) {
        for (int i = 3; i >= 0; i--) {
            SheetChart* ch = &tab->charts[i];
            if (!ch->active) continue;
            int cx = gridX + ch->x;
            int cy = gridY + ch->y;
            if (relX >= cx && relX < cx + ch->w && relY >= cy && relY < cy + ch->h) {
                int closeX = cx + ch->w - 18;
                int closeY = cy + 3;
                if (relX >= closeX && relX < closeX + 15 && relY >= closeY && relY < closeY + 15) {
                    SheetModelDeleteChart(wb, i);
                    return true;
                }
                if (relY < cy + 22) {
                    g_DragChartIdx = i;
                    g_DragOffX = relX - cx;
                    g_DragOffY = relY - cy;
                    return true;
                }
                return true;
            }
        }
    }
    return false;
}
