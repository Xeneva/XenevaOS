/**
 * @file sheet_chart.h
 * @brief Embedded Column, Line, and Pie chart renderer and interaction for XESheets
 */

#ifndef __SHEET_CHART_H__
#define __SHEET_CHART_H__

#include <chitralekha.h>
#include <widgets/window.h>
#include "sheet_types.h"

#ifdef __cplusplus
extern "C" {
#endif

void SheetChartPaintAll(ChWindow* win, ChFont* font, SheetTab* tab,
                        int gridX, int gridY, int gridW, int gridH);

/* Returns true if mouse event was consumed by a chart (close button or drag) */
bool SheetChartMouseEvent(SheetWorkbook* wb, int relX, int relY, int button,
                          int gridX, int gridY, int gridW, int gridH);

#ifdef __cplusplus
}
#endif

#endif /* __SHEET_CHART_H__ */
