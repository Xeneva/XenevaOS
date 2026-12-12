/**
 * @file sheet_model.h
 * @brief Data model, multi-sheet workbook management, and cell operations for XESheets
 */

#ifndef __SHEET_MODEL_H__
#define __SHEET_MODEL_H__

#include "sheet_types.h"
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* SSO String helpers */
void SheetStrSet(SheetStr* s, const char* text);
void SheetStrFree(SheetStr* s);
static inline const char* SheetStrGet(const SheetStr* s) {
    if (!s) return "";
    return s->heap ? s->heap : s->inlineBuf;
}

static inline const char* SheetCellRaw(const SheetCell* c) {
    return c ? SheetStrGet(&c->raw) : "";
}

static inline const char* SheetCellDisp(const SheetCell* c) {
    return c ? SheetStrGet(&c->disp) : "";
}

/* Sparse tile cell accessors */
SheetCell* SheetTabGetCell(const SheetTab* tab, int row, int col);
SheetCell* SheetTabGetOrCreateCell(SheetTab* tab, int row, int col);
void SheetTabDestroy(SheetTab* tab);

/* Row visibility helpers (AutoFilter) */
static inline bool SheetTabIsRowHidden(const SheetTab* tab, int row) {
    if (!tab || row < 0 || row >= SHEET_MAX_ROWS) return false;
    return (tab->rowHidden[row >> 3] & (1 << (row & 7))) != 0;
}

static inline void SheetTabSetRowHidden(SheetTab* tab, int row, bool hidden) {
    if (!tab || row < 0 || row >= SHEET_MAX_ROWS) return;
    if (hidden) tab->rowHidden[row >> 3] |= (uint8_t)(1 << (row & 7));
    else tab->rowHidden[row >> 3] &= (uint8_t)~(1 << (row & 7));
}

/* Initialize / destroy workbook */
void SheetModelInit(SheetWorkbook* wb);
void SheetModelDestroy(SheetWorkbook* wb);

/* Retrieve currently active tab */
SheetTab* SheetModelGetActiveTab(SheetWorkbook* wb);

/* Add a new sheet tab to the workbook. Returns tab index, or -1 if at max capacity */
int SheetModelAddTab(SheetWorkbook* wb, const char* name);

/* Switch active tab to target index. Returns true on success */
bool SheetModelSwitchTab(SheetWorkbook* wb, int index);

/* Rename sheet tab. Returns true on success */
bool SheetModelRenameTab(SheetWorkbook* wb, int index, const char* newName);

/* Delete sheet tab. Always keeps at least 1 tab. Returns true on success */
bool SheetModelDeleteTab(SheetWorkbook* wb, int index);

/* Get cell pointer for active sheet (NULL if unallocated) */
SheetCell* SheetModelGetActiveCell(SheetWorkbook* wb, int col, int row);

/* Set raw cell text for active sheet, triggering formula evaluation */
void SheetModelSetCellText(SheetWorkbook* wb, int col, int row, const char* text);

/* Apply or toggle format flag on a specific cell or range */
void SheetModelToggleFormat(SheetWorkbook* wb, int col, int row, uint16_t fmtFlag);
void SheetModelSetRangeFormat(SheetWorkbook* wb, const SheetRange* range, uint16_t fmtFlag, bool enable);
void SheetModelSetRangeColors(SheetWorkbook* wb, const SheetRange* range, uint32_t bgColor, uint32_t textColor, bool setBg, bool setText);
void SheetModelSetRangeBorders(SheetWorkbook* wb, const SheetRange* range, uint8_t borders, uint32_t borderColor);
void SheetModelSetRangeNumFormat(SheetWorkbook* wb, const SheetRange* range, uint8_t numFmt);
void SheetModelAdjustRangeDecimals(SheetWorkbook* wb, const SheetRange* range, int delta);
void SheetModelSetRangeFontSize(SheetWorkbook* wb, const SheetRange* range, int delta, uint8_t absoluteSize);

/* Clear content and formatting in range */
void SheetModelClearRange(SheetWorkbook* wb, const SheetRange* range);

/* Sort rows in range according to specified column */
void SheetModelSortRange(SheetWorkbook* wb, const SheetRange* range, int keyCol, bool ascending);

/* Structural Row/Column Insert & Delete (with automatic formula ref rewriting) */
void SheetModelInsertRow(SheetWorkbook* wb, int atRow);
void SheetModelDeleteRow(SheetWorkbook* wb, int atRow);
void SheetModelInsertCol(SheetWorkbook* wb, int atCol);
void SheetModelDeleteCol(SheetWorkbook* wb, int atCol);

/* Merge / Unmerge range & Freeze Panes */
bool SheetModelMergeRange(SheetWorkbook* wb, const SheetRange* range);
void SheetModelUnmergeRange(SheetWorkbook* wb, const SheetRange* range);
void SheetModelSetFreeze(SheetWorkbook* wb, int freezeRow, int freezeCol);

/* Recompute tab bounding box & formula count */
void SheetModelRecomputeTabMeta(SheetTab* tab);

/* Undo / Redo support */
void SheetModelPushUndo(SheetWorkbook* wb, const SheetRange* range);
bool SheetModelUndo(SheetWorkbook* wb);
bool SheetModelRedo(SheetWorkbook* wb);
void SheetModelFreeHistory(void);

/* Phase 4: Conditional Formatting, Auto-Filter, Find/Replace & Charts */
bool SheetModelAddCondRule(SheetWorkbook* wb, const SheetCondRule* rule);
void SheetModelClearCondRules(SheetWorkbook* wb, const SheetRange* range);
bool SheetModelEvalCondRule(const SheetCondRule* rule, const SheetCell* cell, int row, int col,
                            uint32_t* outBg, uint32_t* outFg, double* outBarFrac);

void SheetModelApplyFilter(SheetWorkbook* wb, int col, const char* query);
void SheetModelClearFilter(SheetWorkbook* wb);

bool SheetModelFindNext(SheetWorkbook* wb, const char* query, int startCol, int startRow,
                        int* outCol, int* outRow);
int SheetModelReplaceAll(SheetWorkbook* wb, const char* findQuery, const char* replaceText);

int SheetModelAddChart(SheetWorkbook* wb, uint8_t type, const SheetRange* range,
                       int x, int y, int w, int h, const char* title);
void SheetModelDeleteChart(SheetWorkbook* wb, int chartIdx);

/* Data Validation (In-Cell Dropdowns) & Hide/Unhide Rows/Cols */
bool SheetModelAddValRule(SheetWorkbook* wb, const SheetRange* range, const char* options);
void SheetModelClearValRules(SheetWorkbook* wb, const SheetRange* range);
const SheetValRule* SheetModelGetValRule(const SheetTab* tab, int row, int col);
void SheetModelSetColHidden(SheetWorkbook* wb, int col, bool hidden);
void SheetModelSetRowHidden(SheetWorkbook* wb, int row, bool hidden);
void SheetModelUnhideAll(SheetWorkbook* wb);

/* Phase A: Pivot Table & Data Cleaning */
bool SheetModelBuildPivot(SheetWorkbook* wb, const SheetRange* srcRange,
                          int groupColOffset, int valColOffset, uint8_t aggOp);
int SheetModelRemoveDuplicates(SheetWorkbook* wb, const SheetRange* range);
int SheetModelSplitTextToColumns(SheetWorkbook* wb, const SheetRange* range, char delim);

/* Phase B: Named Ranges */
bool SheetModelDefineName(SheetWorkbook* wb, const char* name, int tabIdx, const SheetRange* range);
const SheetNamedRange* SheetModelFindName(const SheetWorkbook* wb, const char* name);
void SheetModelDeleteName(SheetWorkbook* wb, const char* name);

/* Phase C: Accounting & Financial Templates (0=Invoice, 1=Budget, 2=GST Ledger, 3=Loan) */
void SheetModelLoadTemplate(SheetWorkbook* wb, int templateId);

/* Phase D: Tab Management */
int SheetModelDuplicateTab(SheetWorkbook* wb, int tabIdx);
void SheetModelMoveTab(SheetWorkbook* wb, int tabIdx, int dir);

#ifdef __cplusplus
}
#endif

#endif /* __SHEET_MODEL_H__ */
