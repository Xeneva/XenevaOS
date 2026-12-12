/**
 * @file sheet_eval.h
 * @brief High-performance recursive-descent formula parser and evaluator for XESheets
 */

#ifndef __SHEET_EVAL_H__
#define __SHEET_EVAL_H__

#include "sheet_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Convert column index (0..25) and row index (0..99) to A1 string */
void SheetCoordToString(int col, int row, char* buf, int maxLen);

/* Parse cell reference token (e.g. "A1", "C25") into col and row indices.
 * Returns length of parsed token, or 0 if invalid. */
int SheetParseCellRef(const char* str, int* outCol, int* outRow);

/* Parse range token (e.g. "A1:B10") into start and end coords.
 * Returns length of parsed token, or 0 if invalid. */
int SheetParseRange(const char* str, SheetRange* outRange);

/* Evaluate a single cell's formula or value in the given sheet tab */
void SheetEvaluateCell(SheetTab* tab, int row, int col);

/* Evaluate all cells in the sheet tab with dependency resolution & cycle detection */
void SheetEvaluateAll(SheetTab* tab);

/* Evaluate all tabs in workbook (enables cross-sheet refs like Sheet2!A1) */
void SheetEvaluateWorkbook(SheetWorkbook* wb);

/* Format numeric value into human-readable spreadsheet string */
void SheetFormatNumber(double val, char* buf, int maxLen);
void SheetFormatCellValue(double val, uint8_t numFmt, char* buf, int maxLen);
void SheetFormatCellValueEx(double val, uint8_t numFmt, uint8_t decPlaces, char* buf, int maxLen);

/* Compute range statistics (SUM, AVG, MIN, MAX, COUNT) for selected cells */
void SheetComputeStats(SheetTab* tab, const SheetRange* range, SheetStats* outStats);

/* Shared DRY formula reference rewriter:
 * structural=false: relative shift by (dCol, dRow), respecting '$' locks.
 * structural=true: insert/delete at (atCol/atRow) with delta (+1/-1), updating all refs. */
void SheetRewriteFormulaRefs(const char* src, char* dst, int dstMax,
                             int dCol, int dRow, bool structural, int atCol, int atRow);

/* Query registered formula function names & syntax hints */
int SheetGetFuncCount(void);
const char* SheetGetFuncName(int index);
const char* SheetGetFuncSignature(const char* name);

/* Toggle $A$1 / A$1 / $A1 / A1 on reference token at cursor (F4 shortcut) */
bool SheetToggleAbsRefAtCursor(char* buf, int cap, int* cursor);

/* Extract cell/range references from formula expression for visual highlighting */
int SheetExtractFormulaRefs(const char* expr, SheetRange* outRanges, int maxRanges);

/* Phase C: Goal Seek solver (secant + bisection) */
bool SheetEvalGoalSeek(SheetWorkbook* wb, int targetCol, int targetRow,
                       double targetVal, int inputCol, int inputRow);

#ifdef __cplusplus
}
#endif

#endif /* __SHEET_EVAL_H__ */
