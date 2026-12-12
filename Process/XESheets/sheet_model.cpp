/**
 * @file sheet_model.cpp
 * @brief Sparse tile data model, SSO string storage, multi-sheet workbook, and undo/redo for XESheets
 */

#include "sheet_model.h"
#include "sheet_eval.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define TILE_HASH_EMPTY 0xFFFFFFFFu

/* -------------------------------------------------------------
 * Small-String-Optimized String Helpers
 * ------------------------------------------------------------- */

void SheetStrFree(SheetStr* s) {
    if (!s) return;
    if (s->heap) {
        free(s->heap);
        s->heap = NULL;
    }
    s->inlineBuf[0] = '\0';
    s->len = 0;
    s->cap = 0;
}

void SheetStrSet(SheetStr* s, const char* text) {
    if (!s) return;
    if (!text || text[0] == '\0') {
        SheetStrFree(s);
        return;
    }
    size_t len = strlen(text);
    if (len < SHEET_SSO_LEN) {
        if (s->heap) {
            free(s->heap);
            s->heap = NULL;
            s->cap = 0;
        }
        memcpy(s->inlineBuf, (void*)text, len + 1);
        s->len = (uint16_t)len;
        return;
    }

    if (s->heap && s->cap > len) {
        memcpy(s->heap, (void*)text, len + 1);
        s->len = (uint16_t)len;
        return;
    }

    size_t newCap = len + 32;
    char* newBuf = (char*)malloc(newCap);
    if (!newBuf) return;
    memcpy(newBuf, (void*)text, len + 1);
    if (s->heap) free(s->heap);
    s->heap = newBuf;
    s->len = (uint16_t)len;
    s->cap = (uint16_t)newCap;
    s->inlineBuf[0] = '\0';
}

/* -------------------------------------------------------------
 * Cell Initialization & Deep Copy Helpers (DRY)
 * ------------------------------------------------------------- */

static void InitCellDefaults(SheetCell* c) {
    memset(c, 0, sizeof(SheetCell));
    c->bgColor = 0xFFFFFFFF;
    c->textColor = 0xFF000000;
    c->borderColor = 0xFF5F6368;
    c->format = CELL_FMT_ALIGN_LEFT;
    c->cachedTextW = -1;
    c->mergeId = -1;
}

static void CopyCellDeep(SheetCell* dst, const SheetCell* src) {
    if (!dst || !src) return;
    SheetStrFree(&dst->raw);
    SheetStrFree(&dst->disp);
    *dst = *src;
    dst->raw.heap = NULL;
    dst->raw.cap = 0;
    dst->disp.heap = NULL;
    dst->disp.cap = 0;
    SheetStrSet(&dst->raw, SheetCellRaw(src));
    SheetStrSet(&dst->disp, SheetCellDisp(src));
}

static void ResetCellDeep(SheetCell* c) {
    if (!c) return;
    SheetStrFree(&c->raw);
    SheetStrFree(&c->disp);
    InitCellDefaults(c);
}

/* -------------------------------------------------------------
 * Sparse 16x16 Tile Hash Table
 * ------------------------------------------------------------- */

static inline uint32_t MakeTileKey(int row, int col) {
    return ((uint32_t)(row >> SHEET_TILE_SHIFT) << 16) | (uint32_t)(col >> SHEET_TILE_SHIFT);
}

static inline uint32_t HashTileKey(uint32_t key) {
    key ^= key >> 16;
    key *= 0x85ebca6bu;
    key ^= key >> 13;
    return key;
}

static void RehashTiles(SheetTab* tab, int newCap) {
    SheetTile** newBuckets = (SheetTile**)calloc((size_t)newCap, sizeof(SheetTile*));
    if (!newBuckets) return;

    int mask = newCap - 1;
    for (int i = 0; i < tab->tileCap; i++) {
        SheetTile* t = tab->tiles[i];
        if (!t) continue;
        uint32_t slot = HashTileKey(t->key) & (uint32_t)mask;
        while (newBuckets[slot]) {
            slot = (slot + 1) & (uint32_t)mask;
        }
        newBuckets[slot] = t;
    }
    if (tab->tiles) free(tab->tiles);
    tab->tiles = newBuckets;
    tab->tileCap = newCap;
}

static SheetTile* FindTile(const SheetTab* tab, uint32_t key) {
    if (!tab || !tab->tiles || tab->tileCap <= 0) return NULL;
    int mask = tab->tileCap - 1;
    uint32_t slot = HashTileKey(key) & (uint32_t)mask;
    while (tab->tiles[slot]) {
        if (tab->tiles[slot]->key == key) return tab->tiles[slot];
        slot = (slot + 1) & (uint32_t)mask;
    }
    return NULL;
}

static SheetTile* GetOrCreateTile(SheetTab* tab, uint32_t key) {
    SheetTile* existing = FindTile(tab, key);
    if (existing) return existing;

    if (tab->tileCap == 0) {
        RehashTiles(tab, 16);
    } else if ((tab->tileCount + 1) * 10 >= tab->tileCap * 7) {
        RehashTiles(tab, tab->tileCap * 2);
    }
    if (!tab->tiles) return NULL;

    SheetTile* tile = (SheetTile*)malloc(sizeof(SheetTile));
    if (!tile) return NULL;
    tile->key = key;
    for (int r = 0; r < SHEET_TILE_DIM; r++) {
        for (int c = 0; c < SHEET_TILE_DIM; c++) {
            InitCellDefaults(&tile->cells[r][c]);
        }
    }

    int mask = tab->tileCap - 1;
    uint32_t slot = HashTileKey(key) & (uint32_t)mask;
    while (tab->tiles[slot]) {
        slot = (slot + 1) & (uint32_t)mask;
    }
    tab->tiles[slot] = tile;
    tab->tileCount++;
    return tile;
}

SheetCell* SheetTabGetCell(const SheetTab* tab, int row, int col) {
    if (!tab || row < 0 || row >= SHEET_MAX_ROWS || col < 0 || col >= SHEET_MAX_COLS) {
        return NULL;
    }
    SheetTile* tile = FindTile(tab, MakeTileKey(row, col));
    if (!tile) return NULL;
    return &tile->cells[row & SHEET_TILE_MASK][col & SHEET_TILE_MASK];
}

SheetCell* SheetTabGetOrCreateCell(SheetTab* tab, int row, int col) {
    if (!tab || row < 0 || row >= SHEET_MAX_ROWS || col < 0 || col >= SHEET_MAX_COLS) {
        return NULL;
    }
    SheetTile* tile = GetOrCreateTile(tab, MakeTileKey(row, col));
    if (!tile) return NULL;
    return &tile->cells[row & SHEET_TILE_MASK][col & SHEET_TILE_MASK];
}

void SheetTabDestroy(SheetTab* tab) {
    if (!tab) return;
    if (tab->tiles) {
        for (int i = 0; i < tab->tileCap; i++) {
            SheetTile* t = tab->tiles[i];
            if (!t) continue;
            for (int r = 0; r < SHEET_TILE_DIM; r++) {
                for (int c = 0; c < SHEET_TILE_DIM; c++) {
                    SheetStrFree(&t->cells[r][c].raw);
                    SheetStrFree(&t->cells[r][c].disp);
                }
            }
            free(t);
        }
        free(tab->tiles);
        tab->tiles = NULL;
    }
    tab->tileCap = 0;
    tab->tileCount = 0;
}

/* -------------------------------------------------------------
 * Tab & Workbook Lifecycle
 * ------------------------------------------------------------- */

void SheetModelRecomputeTabMeta(SheetTab* tab) {
    if (!tab) return;
    int maxR = -1;
    int maxC = -1;
    int fCount = 0;

    if (tab->tiles) {
        for (int i = 0; i < tab->tileCap; i++) {
            SheetTile* t = tab->tiles[i];
            if (!t) continue;
            int baseR = (int)(t->key >> 16) << SHEET_TILE_SHIFT;
            int baseC = (int)(t->key & 0xFFFFu) << SHEET_TILE_SHIFT;
            for (int lr = 0; lr < SHEET_TILE_DIM; lr++) {
                int r = baseR + lr;
                if (r >= SHEET_MAX_ROWS) break;
                for (int lc = 0; lc < SHEET_TILE_DIM; lc++) {
                    int c = baseC + lc;
                    if (c >= SHEET_MAX_COLS) break;
                    const char* raw = SheetCellRaw(&t->cells[lr][lc]);
                    if (raw[0] != '\0') {
                        if (r > maxR) maxR = r;
                        if (c > maxC) maxC = c;
                        if (raw[0] == '=') fCount++;
                    }
                }
            }
        }
    }

    tab->maxUsedRow = maxR;
    tab->maxUsedCol = maxC;
    tab->formulaCount = fCount;
}

static void InitSingleTab(SheetTab* tab, const char* name) {
    if (!tab) return;
    memset(tab, 0, sizeof(SheetTab));
    if (name && name[0]) {
        strncpy(tab->name, name, sizeof(tab->name) - 1);
    } else {
        snprintf(tab->name, sizeof(tab->name), "Sheet1");
    }

    tab->maxUsedRow = -1;
    tab->maxUsedCol = -1;
    tab->formulaCount = 0;
    tab->freezeRow = 0;
    tab->freezeCol = 0;

    for (int c = 0; c < SHEET_MAX_COLS; c++) {
        tab->colWidths[c] = SHEET_DEFAULT_COL_W;
    }
    for (int r = 0; r < SHEET_MAX_ROWS; r++) {
        tab->rowHeights[r] = SHEET_DEFAULT_ROW_H;
    }
}

void SheetModelDestroy(SheetWorkbook* wb) {
    if (!wb) return;
    for (int i = 0; i < wb->tabCount; i++) {
        SheetTabDestroy(&wb->tabs[i]);
    }
}

void SheetModelInit(SheetWorkbook* wb) {
    if (!wb) return;
    SheetModelFreeHistory();
    SheetModelDestroy(wb);
    memset(wb, 0, sizeof(SheetWorkbook));
    wb->tabCount = 1;
    wb->activeTab = 0;
    wb->isDirty = false;
    wb->filepath[0] = '\0';

    InitSingleTab(&wb->tabs[0], "Sheet1");
}

SheetTab* SheetModelGetActiveTab(SheetWorkbook* wb) {
    if (!wb || wb->tabCount <= 0 || wb->activeTab < 0 || wb->activeTab >= wb->tabCount) {
        return NULL;
    }
    return &wb->tabs[wb->activeTab];
}

int SheetModelAddTab(SheetWorkbook* wb, const char* name) {
    if (!wb || wb->tabCount >= SHEET_MAX_TABS) return -1;

    char defaultName[SHEET_TAB_NAME_LEN];
    if (!name || name[0] == '\0') {
        snprintf(defaultName, sizeof(defaultName), "Sheet%d", wb->tabCount + 1);
        name = defaultName;
    }

    int newIdx = wb->tabCount;
    InitSingleTab(&wb->tabs[newIdx], name);
    wb->tabCount++;
    wb->activeTab = newIdx;
    wb->isDirty = true;
    return newIdx;
}

bool SheetModelSwitchTab(SheetWorkbook* wb, int index) {
    if (!wb || index < 0 || index >= wb->tabCount) return false;
    wb->activeTab = index;
    return true;
}

bool SheetModelRenameTab(SheetWorkbook* wb, int index, const char* newName) {
    if (!wb || index < 0 || index >= wb->tabCount || !newName || !newName[0]) return false;
    strncpy(wb->tabs[index].name, newName, SHEET_TAB_NAME_LEN - 1);
    wb->tabs[index].name[SHEET_TAB_NAME_LEN - 1] = '\0';
    wb->isDirty = true;
    return true;
}

bool SheetModelDeleteTab(SheetWorkbook* wb, int index) {
    if (!wb || wb->tabCount <= 1 || index < 0 || index >= wb->tabCount) return false;

    SheetTabDestroy(&wb->tabs[index]);
    for (int i = index; i < wb->tabCount - 1; i++) {
        wb->tabs[i] = wb->tabs[i + 1];
    }
    memset(&wb->tabs[wb->tabCount - 1], 0, sizeof(SheetTab));
    wb->tabCount--;

    if (wb->activeTab >= wb->tabCount) {
        wb->activeTab = wb->tabCount - 1;
    }
    wb->isDirty = true;
    return true;
}

SheetCell* SheetModelGetActiveCell(SheetWorkbook* wb, int col, int row) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    return SheetTabGetCell(tab, row, col);
}

/* -------------------------------------------------------------
 * Cell Mutation & Formatting
 * ------------------------------------------------------------- */

void SheetModelSetCellText(SheetWorkbook* wb, int col, int row, const char* text) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || col < 0 || col >= SHEET_MAX_COLS || row < 0 || row >= SHEET_MAX_ROWS) return;

    SheetRange single = {col, row, col, row};
    SheetModelPushUndo(wb, &single);

    SheetCell* cell = SheetTabGetOrCreateCell(tab, row, col);
    if (!cell) return;

    bool wasFormula = (SheetCellRaw(cell)[0] == '=');
    SheetStrSet(&cell->raw, text);

    bool isFormula = (SheetCellRaw(cell)[0] == '=');
    if (wasFormula && !isFormula && tab->formulaCount > 0) tab->formulaCount--;
    else if (!wasFormula && isFormula) tab->formulaCount++;

    if (SheetCellRaw(cell)[0] != '\0') {
        if (row > tab->maxUsedRow) tab->maxUsedRow = row;
        if (col > tab->maxUsedCol) tab->maxUsedCol = col;
    }

    wb->isDirty = true;
    if (tab->formulaCount == 0 && !wasFormula) {
        SheetEvaluateCell(tab, row, col);
    } else {
        SheetEvaluateWorkbook(wb);
    }
}

void SheetModelToggleFormat(SheetWorkbook* wb, int col, int row, uint16_t fmtFlag) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || col < 0 || col >= SHEET_MAX_COLS || row < 0 || row >= SHEET_MAX_ROWS) return;

    SheetCell* cell = SheetTabGetOrCreateCell(tab, row, col);
    if (!cell) return;
    cell->format ^= fmtFlag;
    cell->cachedTextW = -1;
    wb->isDirty = true;
}

void SheetModelSetRangeFormat(SheetWorkbook* wb, const SheetRange* range, uint16_t fmtFlag, bool enable) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;

    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetOrCreateCell(tab, r, c);
            if (!cell) continue;
            if (enable) cell->format |= fmtFlag;
            else cell->format &= ~fmtFlag;
            cell->cachedTextW = -1;
        }
    }
    wb->isDirty = true;
}

void SheetModelSetRangeColors(SheetWorkbook* wb, const SheetRange* range, uint32_t bgColor, uint32_t textColor, bool setBg, bool setText) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;

    SheetModelPushUndo(wb, range);
    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetOrCreateCell(tab, r, c);
            if (!cell) continue;
            if (setBg) cell->bgColor = bgColor;
            if (setText) cell->textColor = textColor;
        }
    }
    wb->isDirty = true;
}

void SheetModelSetRangeBorders(SheetWorkbook* wb, const SheetRange* range, uint8_t borders, uint32_t borderColor) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;

    SheetModelPushUndo(wb, range);
    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetOrCreateCell(tab, r, c);
            if (!cell) continue;
            cell->borders = borders;
            cell->borderColor = borderColor;
        }
    }
    wb->isDirty = true;
}

void SheetModelSetRangeNumFormat(SheetWorkbook* wb, const SheetRange* range, uint8_t numFmt) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;

    SheetModelPushUndo(wb, range);
    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetOrCreateCell(tab, r, c);
            if (!cell) continue;
            cell->numFmt = numFmt;
            cell->cachedTextW = -1;
            SheetEvaluateCell(tab, r, c);
        }
    }
    wb->isDirty = true;
}

void SheetModelAdjustRangeDecimals(SheetWorkbook* wb, const SheetRange* range, int delta) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;

    SheetModelPushUndo(wb, range);
    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetOrCreateCell(tab, r, c);
            if (!cell) continue;
            int curDp = (cell->decPlaces > 0) ? (int)(cell->decPlaces - 1) : 2;
            int nextDp = curDp + delta;
            if (nextDp < 0) nextDp = 0;
            if (nextDp > 6) nextDp = 6;
            cell->decPlaces = (uint8_t)(nextDp + 1);
            cell->cachedTextW = -1;
            SheetEvaluateCell(tab, r, c);
        }
    }
    wb->isDirty = true;
}

void SheetModelSetRangeFontSize(SheetWorkbook* wb, const SheetRange* range, int delta, uint8_t absoluteSize) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;

    SheetModelPushUndo(wb, range);
    for (int r = range->startRow; r <= range->endRow; r++) {
        int maxRowFs = 13;
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetOrCreateCell(tab, r, c);
            if (!cell) continue;
            int cur = (cell->fontSize >= 9 && cell->fontSize <= 24) ? (int)cell->fontSize : 13;
            int next = (absoluteSize > 0) ? (int)absoluteSize : (cur + delta);
            if (next < 9) next = 9;
            if (next > 24) next = 24;
            cell->fontSize = (uint8_t)next;
            cell->cachedTextW = -1;
            if (next > maxRowFs) maxRowFs = next;
        }
        int neededH = maxRowFs + 9;
        if (neededH > tab->rowHeights[r]) {
            tab->rowHeights[r] = (int16_t)neededH;
        }
    }
    wb->isDirty = true;
}

void SheetModelClearRange(SheetWorkbook* wb, const SheetRange* range) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;

    bool hasContent = false;
    for (int r = range->startRow; r <= range->endRow && !hasContent; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            if (cell && (SheetCellRaw(cell)[0] != '\0' || cell->bgColor != 0xFFFFFFFF ||
                         cell->format != CELL_FMT_ALIGN_LEFT || cell->borders != 0 ||
                         cell->numFmt != 0 || cell->fontSize != 0 || cell->decPlaces != 0)) {
                hasContent = true;
                break;
            }
        }
    }
    if (!hasContent) return;

    SheetModelPushUndo(wb, range);

    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            if (!cell) continue;
            if (SheetCellRaw(cell)[0] == '=' && tab->formulaCount > 0) {
                tab->formulaCount--;
            }
            ResetCellDeep(cell);
        }
    }
    SheetModelRecomputeTabMeta(tab);
    wb->isDirty = true;
    if (tab->formulaCount > 0) {
        SheetEvaluateWorkbook(wb);
    }
}

/* -------------------------------------------------------------
 * Structural Row / Col Shift + Merge / Freeze (DRY)
 * ------------------------------------------------------------- */

static void ShiftTabDimension(SheetWorkbook* wb, bool isRow, int atIdx, int delta) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return;
    int limit = isRow ? SHEET_MAX_ROWS : SHEET_MAX_COLS;
    if (atIdx < 0 || atIdx >= limit) return;

    SheetRange fullUsed = {
        0, 0,
        (tab->maxUsedCol >= 0) ? ((tab->maxUsedCol + 1 < SHEET_MAX_COLS) ? tab->maxUsedCol + 1 : SHEET_MAX_COLS - 1) : 0,
        (tab->maxUsedRow >= 0) ? ((tab->maxUsedRow + 1 < SHEET_MAX_ROWS) ? tab->maxUsedRow + 1 : SHEET_MAX_ROWS - 1) : 0
    };
    SheetModelPushUndo(wb, &fullUsed);

    int maxR = (tab->maxUsedRow >= 0) ? tab->maxUsedRow : 0;
    int maxC = (tab->maxUsedCol >= 0) ? tab->maxUsedCol : 0;

    if (isRow) {
        if (delta > 0) {
            for (int r = maxR; r >= atIdx; r--) {
                if (r + 1 < SHEET_MAX_ROWS) tab->rowHeights[r + 1] = tab->rowHeights[r];
                for (int c = 0; c <= maxC; c++) {
                    SheetCell* src = SheetTabGetCell(tab, r, c);
                    if (src && r + 1 < SHEET_MAX_ROWS) {
                        SheetCell* dst = SheetTabGetOrCreateCell(tab, r + 1, c);
                        if (dst) CopyCellDeep(dst, src);
                    }
                    if (src) ResetCellDeep(src);
                }
            }
            tab->rowHeights[atIdx] = SHEET_DEFAULT_ROW_H;
        } else {
            for (int r = atIdx; r < maxR; r++) {
                tab->rowHeights[r] = tab->rowHeights[r + 1];
                for (int c = 0; c <= maxC; c++) {
                    SheetCell* src = SheetTabGetCell(tab, r + 1, c);
                    SheetCell* dst = SheetTabGetCell(tab, r, c);
                    if (src) {
                        if (!dst) dst = SheetTabGetOrCreateCell(tab, r, c);
                        if (dst) CopyCellDeep(dst, src);
                        ResetCellDeep(src);
                    } else if (dst) {
                        ResetCellDeep(dst);
                    }
                }
            }
            if (maxR < SHEET_MAX_ROWS) tab->rowHeights[maxR] = SHEET_DEFAULT_ROW_H;
        }
    } else {
        if (delta > 0) {
            for (int c = maxC; c >= atIdx; c--) {
                if (c + 1 < SHEET_MAX_COLS) tab->colWidths[c + 1] = tab->colWidths[c];
                for (int r = 0; r <= maxR; r++) {
                    SheetCell* src = SheetTabGetCell(tab, r, c);
                    if (src && c + 1 < SHEET_MAX_COLS) {
                        SheetCell* dst = SheetTabGetOrCreateCell(tab, r, c + 1);
                        if (dst) CopyCellDeep(dst, src);
                    }
                    if (src) ResetCellDeep(src);
                }
            }
            tab->colWidths[atIdx] = SHEET_DEFAULT_COL_W;
        } else {
            for (int c = atIdx; c < maxC; c++) {
                tab->colWidths[c] = tab->colWidths[c + 1];
                for (int r = 0; r <= maxR; r++) {
                    SheetCell* src = SheetTabGetCell(tab, r, c + 1);
                    SheetCell* dst = SheetTabGetCell(tab, r, c);
                    if (src) {
                        if (!dst) dst = SheetTabGetOrCreateCell(tab, r, c);
                        if (dst) CopyCellDeep(dst, src);
                        ResetCellDeep(src);
                    } else if (dst) {
                        ResetCellDeep(dst);
                    }
                }
            }
            if (maxC < SHEET_MAX_COLS) tab->colWidths[maxC] = SHEET_DEFAULT_COL_W;
        }
    }

    /* Rewrite formula references across active tab */
    SheetModelRecomputeTabMeta(tab);
    if (tab->formulaCount > 0 && tab->tiles) {
        char rewritten[SHEET_CELL_TEXT_LEN];
        for (int bi = 0; bi < tab->tileCap; bi++) {
            SheetTile* t = tab->tiles[bi];
            if (!t) continue;
            for (int lr = 0; lr < SHEET_TILE_DIM; lr++) {
                for (int lc = 0; lc < SHEET_TILE_DIM; lc++) {
                    const char* raw = SheetCellRaw(&t->cells[lr][lc]);
                    if (raw[0] == '=') {
                        SheetRewriteFormulaRefs(raw, rewritten, sizeof(rewritten),
                                                isRow ? 0 : delta, isRow ? delta : 0,
                                                true, isRow ? -1 : atIdx, isRow ? atIdx : -1);
                        SheetStrSet(&t->cells[lr][lc].raw, rewritten);
                    }
                }
            }
        }
    }

    wb->isDirty = true;
    SheetEvaluateWorkbook(wb);
}

void SheetModelInsertRow(SheetWorkbook* wb, int atRow) { ShiftTabDimension(wb, true, atRow, 1); }
void SheetModelDeleteRow(SheetWorkbook* wb, int atRow) { ShiftTabDimension(wb, true, atRow, -1); }
void SheetModelInsertCol(SheetWorkbook* wb, int atCol) { ShiftTabDimension(wb, false, atCol, 1); }
void SheetModelDeleteCol(SheetWorkbook* wb, int atCol) { ShiftTabDimension(wb, false, atCol, -1); }

bool SheetModelMergeRange(SheetWorkbook* wb, const SheetRange* range) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return false;
    if (range->startCol == range->endCol && range->startRow == range->endRow) return false;
    if (tab->mergeCount >= 32) return false;

    int mid = -1;
    for (int i = 0; i < tab->mergeCount; i++) {
        if (!tab->merges[i].active) { mid = i; break; }
    }
    if (mid < 0) mid = tab->mergeCount++;

    tab->merges[mid].startCol = range->startCol;
    tab->merges[mid].startRow = range->startRow;
    tab->merges[mid].endCol = range->endCol;
    tab->merges[mid].endRow = range->endRow;
    tab->merges[mid].active = true;

    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetOrCreateCell(tab, r, c);
            if (cell) cell->mergeId = (int16_t)mid;
        }
    }
    wb->isDirty = true;
    return true;
}

void SheetModelUnmergeRange(SheetWorkbook* wb, const SheetRange* range) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;
    for (int i = 0; i < tab->mergeCount; i++) {
        if (!tab->merges[i].active) continue;
        SheetMerge* m = &tab->merges[i];
        bool overlaps = !(m->endCol < range->startCol || m->startCol > range->endCol ||
                          m->endRow < range->startRow || m->startRow > range->endRow);
        if (overlaps) {
            for (int r = m->startRow; r <= m->endRow; r++) {
                for (int c = m->startCol; c <= m->endCol; c++) {
                    SheetCell* cell = SheetTabGetCell(tab, r, c);
                    if (cell) cell->mergeId = -1;
                }
            }
            m->active = false;
        }
    }
    wb->isDirty = true;
}

void SheetModelSetFreeze(SheetWorkbook* wb, int freezeRow, int freezeCol) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return;
    tab->freezeRow = (freezeRow >= 0 && freezeRow < 20) ? freezeRow : 0;
    tab->freezeCol = (freezeCol >= 0 && freezeCol < 10) ? freezeCol : 0;
    wb->isDirty = true;
}

/* -------------------------------------------------------------
 * Stable Insertion Sort
 * ------------------------------------------------------------- */

void SheetModelSortRange(SheetWorkbook* wb, const SheetRange* range, int keyCol, bool ascending) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return;

    int rStart = range->startRow;
    int rEnd = range->endRow;
    int cStart = range->startCol;
    int cEnd = range->endCol;

    if (rStart >= rEnd) {
        if (tab->maxUsedRow < 1) return;
        cStart = 0;
        cEnd = (tab->maxUsedCol >= 0) ? tab->maxUsedCol : 0;
        rStart = 1;
        rEnd = tab->maxUsedRow;

        SheetCell* lastFirst = SheetTabGetCell(tab, rEnd, 0);
        if (lastFirst) {
            char firstCellText[64];
            strncpy(firstCellText, SheetCellDisp(lastFirst), sizeof(firstCellText) - 1);
            firstCellText[sizeof(firstCellText) - 1] = '\0';
            for (int k = 0; firstCellText[k]; k++) {
                if (firstCellText[k] >= 'A' && firstCellText[k] <= 'Z') {
                    firstCellText[k] = (char)(firstCellText[k] + 32);
                }
            }
            if (strstr(firstCellText, "total") != NULL && rEnd > rStart) {
                rEnd--;
            }
        }
    } else if (cStart == cEnd) {
        cStart = 0;
        cEnd = (tab->maxUsedCol >= 0) ? tab->maxUsedCol : cEnd;
    }

    if (rStart >= rEnd) return;
    if (keyCol < cStart) keyCol = cStart;
    if (keyCol > cEnd) keyCol = cEnd;

    SheetRange sortSpan = {cStart, rStart, cEnd, rEnd};
    SheetModelPushUndo(wb, &sortSpan);

    int spanCols = cEnd - cStart + 1;
    SheetCell* tempRow = (SheetCell*)calloc((size_t)spanCols, sizeof(SheetCell));
    if (!tempRow) return;

    for (int i = rStart + 1; i <= rEnd; i++) {
        for (int c = cStart; c <= cEnd; c++) {
            InitCellDefaults(&tempRow[c - cStart]);
            SheetCell* src = SheetTabGetCell(tab, i, c);
            if (src) CopyCellDeep(&tempRow[c - cStart], src);
        }

        SheetCell* cellB = &tempRow[keyCol - cStart];
        bool bIsNum = (cellB->type == CELL_TYPE_NUMBER || (cellB->type == CELL_TYPE_FORMULA && cellB->error == CELL_ERR_NONE));

        int j = i - 1;
        while (j >= rStart) {
            SheetCell* cellA = SheetTabGetCell(tab, j, keyCol);
            bool aIsNum = cellA && (cellA->type == CELL_TYPE_NUMBER || (cellA->type == CELL_TYPE_FORMULA && cellA->error == CELL_ERR_NONE));

            int cmp = 0;
            if (aIsNum && bIsNum) {
                if (cellA->computedValue < cellB->computedValue) cmp = -1;
                else if (cellA->computedValue > cellB->computedValue) cmp = 1;
            } else {
                cmp = strcmp(cellA ? SheetCellDisp(cellA) : "", SheetCellDisp(cellB));
            }

            bool swap = ascending ? (cmp > 0) : (cmp < 0);
            if (!swap) break;

            for (int c = cStart; c <= cEnd; c++) {
                SheetCell* src = SheetTabGetCell(tab, j, c);
                SheetCell* dst = SheetTabGetOrCreateCell(tab, j + 1, c);
                if (dst) {
                    if (src) CopyCellDeep(dst, src);
                    else ResetCellDeep(dst);
                }
            }
            j--;
        }

        for (int c = cStart; c <= cEnd; c++) {
            SheetCell* dst = SheetTabGetOrCreateCell(tab, j + 1, c);
            if (dst) CopyCellDeep(dst, &tempRow[c - cStart]);
            ResetCellDeep(&tempRow[c - cStart]);
        }
    }

    free(tempRow);
    SheetModelRecomputeTabMeta(tab);
    wb->isDirty = true;
    if (tab->formulaCount > 0) {
        SheetEvaluateWorkbook(wb);
    }
}

/* -------------------------------------------------------------
 * Bounded Undo / Redo Stack
 * ------------------------------------------------------------- */

#define SHEET_UNDO_MAX 32

typedef struct {
    int tabIdx;
    SheetRange range;
    SheetCell* cells;
    int cellCount;
} SheetUndoEntry;

static SheetUndoEntry g_UndoStack[SHEET_UNDO_MAX];
static int g_UndoCount = 0;
static SheetUndoEntry g_RedoStack[SHEET_UNDO_MAX];
static int g_RedoCount = 0;

static void FreeUndoEntry(SheetUndoEntry* e) {
    if (!e || !e->cells) return;
    for (int i = 0; i < e->cellCount; i++) {
        SheetStrFree(&e->cells[i].raw);
        SheetStrFree(&e->cells[i].disp);
    }
    free(e->cells);
    e->cells = NULL;
    e->cellCount = 0;
}

static void ClearStack(SheetUndoEntry* stack, int* count) {
    for (int i = 0; i < *count; i++) {
        FreeUndoEntry(&stack[i]);
    }
    *count = 0;
}

void SheetModelFreeHistory(void) {
    ClearStack(g_UndoStack, &g_UndoCount);
    ClearStack(g_RedoStack, &g_RedoCount);
}

static bool CaptureSnapshot(SheetWorkbook* wb, int tabIdx, const SheetRange* range, SheetUndoEntry* outEntry) {
    if (!wb || !range || tabIdx < 0 || tabIdx >= wb->tabCount) return false;
    SheetTab* tab = &wb->tabs[tabIdx];
    int cols = range->endCol - range->startCol + 1;
    int rows = range->endRow - range->startRow + 1;
    if (cols <= 0 || rows <= 0) return false;

    int total = cols * rows;
    SheetCell* buf = (SheetCell*)calloc((size_t)total, sizeof(SheetCell));
    if (!buf) return false;

    int idx = 0;
    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            InitCellDefaults(&buf[idx]);
            SheetCell* src = SheetTabGetCell(tab, r, c);
            if (src) CopyCellDeep(&buf[idx], src);
            idx++;
        }
    }
    outEntry->tabIdx = tabIdx;
    outEntry->range = *range;
    outEntry->cells = buf;
    outEntry->cellCount = total;
    return true;
}

static void PushEntryToStack(SheetUndoEntry* stack, int* count, SheetUndoEntry* entry) {
    if (*count >= SHEET_UNDO_MAX) {
        FreeUndoEntry(&stack[0]);
        for (int i = 0; i < SHEET_UNDO_MAX - 1; i++) {
            stack[i] = stack[i + 1];
        }
        *count = SHEET_UNDO_MAX - 1;
    }
    stack[(*count)++] = *entry;
}

static bool ApplySnapshot(SheetWorkbook* wb, SheetUndoEntry* entry) {
    if (!wb || !entry || !entry->cells) return false;
    if (entry->tabIdx < 0 || entry->tabIdx >= wb->tabCount) return false;
    wb->activeTab = entry->tabIdx;
    SheetTab* tab = &wb->tabs[entry->tabIdx];

    int idx = 0;
    for (int r = entry->range.startRow; r <= entry->range.endRow; r++) {
        for (int c = entry->range.startCol; c <= entry->range.endCol; c++) {
            SheetCell* dst = SheetTabGetOrCreateCell(tab, r, c);
            if (dst) CopyCellDeep(dst, &entry->cells[idx]);
            idx++;
        }
    }
    SheetModelRecomputeTabMeta(tab);
    wb->isDirty = true;
    if (tab->formulaCount > 0) {
        SheetEvaluateAll(tab);
    }
    return true;
}

void SheetModelPushUndo(SheetWorkbook* wb, const SheetRange* range) {
    if (!wb || !range) return;
    SheetUndoEntry entry;
    if (!CaptureSnapshot(wb, wb->activeTab, range, &entry)) return;
    PushEntryToStack(g_UndoStack, &g_UndoCount, &entry);
    ClearStack(g_RedoStack, &g_RedoCount);
}

bool SheetModelUndo(SheetWorkbook* wb) {
    if (!wb || g_UndoCount <= 0) return false;
    SheetUndoEntry top = g_UndoStack[--g_UndoCount];
    SheetUndoEntry redoEntry;
    if (CaptureSnapshot(wb, top.tabIdx, &top.range, &redoEntry)) {
        PushEntryToStack(g_RedoStack, &g_RedoCount, &redoEntry);
    }
    bool ok = ApplySnapshot(wb, &top);
    FreeUndoEntry(&top);
    return ok;
}

bool SheetModelRedo(SheetWorkbook* wb) {
    if (!wb || g_RedoCount <= 0) return false;
    SheetUndoEntry top = g_RedoStack[--g_RedoCount];
    SheetUndoEntry undoEntry;
    if (CaptureSnapshot(wb, top.tabIdx, &top.range, &undoEntry)) {
        PushEntryToStack(g_UndoStack, &g_UndoCount, &undoEntry);
    }
    bool ok = ApplySnapshot(wb, &top);
    FreeUndoEntry(&top);
    return ok;
}

/* ========================================================================= */
/* Phase 4: Conditional Formatting, Auto-Filter, Find/Replace & Charts       */
/* ========================================================================= */

static bool ContainsCaseInsensitive(const char* hay, const char* needle) {
    if (!needle || !needle[0]) return true;
    if (!hay || !hay[0]) return false;
    int nlen = (int)strlen(needle);
    for (int i = 0; hay[i]; i++) {
        int j = 0;
        while (j < nlen && hay[i + j]) {
            char a = hay[i + j];
            char b = needle[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
            j++;
        }
        if (j == nlen) return true;
    }
    return false;
}

static inline bool CellHasNumeric(const SheetCell* c, double* outVal) {
    if (!c) return false;
    if (c->type == CELL_TYPE_NUMBER || (c->type == CELL_TYPE_FORMULA && c->error == CELL_ERR_NONE)) {
        if (outVal) *outVal = c->computedValue;
        return true;
    }
    return false;
}

bool SheetModelAddCondRule(SheetWorkbook* wb, const SheetCondRule* rule) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !rule) return false;
    if (tab->condRuleCount >= 16) return false;
    SheetCondRule r = *rule;
    r.active = true;
    if (r.op == COND_OP_DATABAR && r.maxVal <= 0.0) {
        double mx = 0.0;
        for (int row = r.range.startRow; row <= r.range.endRow; row++) {
            for (int col = r.range.startCol; col <= r.range.endCol; col++) {
                SheetCell* c = SheetTabGetCell(tab, row, col);
                double v = 0.0;
                if (CellHasNumeric(c, &v)) {
                    if (v < 0.0) v = -v;
                    if (v > mx) mx = v;
                }
            }
        }
        r.maxVal = (mx > 0.0) ? mx : 1.0;
    }
    tab->condRules[tab->condRuleCount++] = r;
    wb->isDirty = true;
    return true;
}

void SheetModelClearCondRules(SheetWorkbook* wb, const SheetRange* range) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return;
    if (!range) {
        tab->condRuleCount = 0;
        wb->isDirty = true;
        return;
    }
    int write = 0;
    for (int i = 0; i < tab->condRuleCount; i++) {
        SheetCondRule* r = &tab->condRules[i];
        bool overlaps = !(r->range.endCol < range->startCol || r->range.startCol > range->endCol ||
                          r->range.endRow < range->startRow || r->range.startRow > range->endRow);
        if (!overlaps) {
            tab->condRules[write++] = *r;
        }
    }
    tab->condRuleCount = write;
    wb->isDirty = true;
}

bool SheetModelEvalCondRule(const SheetCondRule* rule, const SheetCell* cell, int row, int col,
                            uint32_t* outBg, uint32_t* outFg, double* outBarFrac) {
    if (!rule || !rule->active || !cell) return false;
    if (col < rule->range.startCol || col > rule->range.endCol ||
        row < rule->range.startRow || row > rule->range.endRow) {
        return false;
    }
    if (outBarFrac) *outBarFrac = 0.0;

    double numV = 0.0;
    bool hasNum = CellHasNumeric(cell, &numV);

    if (rule->op == COND_OP_DATABAR) {
        if (!hasNum || rule->maxVal <= 0.0) return false;
        double frac = numV / rule->maxVal;
        if (frac < 0.0) frac = 0.0;
        if (frac > 1.0) frac = 1.0;
        if (outBarFrac) *outBarFrac = frac;
        if (outBg) *outBg = rule->bgColor;
        return frac > 0.0;
    }

    bool match = false;
    if (rule->op == COND_OP_GT) match = hasNum && (numV > rule->val);
    else if (rule->op == COND_OP_LT) match = hasNum && (numV < rule->val);
    else if (rule->op == COND_OP_EQ) match = hasNum && (numV == rule->val);
    else if (rule->op == COND_OP_CONTAINS) {
        const char* disp = SheetCellDisp(cell);
        match = ContainsCaseInsensitive(disp, rule->text);
    }

    if (match) {
        if (outBg && rule->bgColor != 0) *outBg = rule->bgColor;
        if (outFg && rule->textColor != 0) *outFg = rule->textColor;
    }
    return match;
}

void SheetModelApplyFilter(SheetWorkbook* wb, int col, const char* query) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || col < 0 || col >= SHEET_MAX_COLS) return;
    memset(tab->rowHidden, 0, sizeof(tab->rowHidden));
    if (!query || !query[0]) {
        tab->filterActive = false;
        tab->filterCol = -1;
        return;
    }
    tab->filterActive = true;
    tab->filterCol = col;
    int maxR = tab->maxUsedRow;
    for (int r = 1; r <= maxR; r++) {
        SheetCell* c = SheetTabGetCell(tab, r, col);
        const char* txt = c ? SheetCellDisp(c) : "";
        bool keep = false;
        double numV = 0.0;
        bool hasNum = CellHasNumeric(c, &numV);
        if (strcmp(query, "=blank") == 0) {
            keep = (txt[0] == '\0');
        } else if (strcmp(query, "=nonblank") == 0) {
            keep = (txt[0] != '\0');
        } else if (query[0] == '>' || query[0] == '<' || query[0] == '=') {
            char* ep = NULL;
            double thresh = strtod(query + 1, &ep);
            if (ep != query + 1 && *ep == '\0' && hasNum) {
                if (query[0] == '>') keep = (numV > thresh);
                else if (query[0] == '<') keep = (numV < thresh);
                else keep = (numV == thresh);
            } else {
                keep = ContainsCaseInsensitive(txt, query);
            }
        } else {
            keep = ContainsCaseInsensitive(txt, query);
        }
        if (!keep) {
            tab->rowHidden[r >> 3] |= (uint8_t)(1u << (r & 7));
        }
    }
}

void SheetModelClearFilter(SheetWorkbook* wb) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return;
    memset(tab->rowHidden, 0, sizeof(tab->rowHidden));
    tab->filterActive = false;
    tab->filterCol = -1;
}

bool SheetModelFindNext(SheetWorkbook* wb, const char* query, int startCol, int startRow,
                        int* outCol, int* outRow) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !query || !query[0] || !outCol || !outRow) return false;
    int maxR = tab->maxUsedRow;
    int maxC = tab->maxUsedCol;
    if (maxR < 0 || maxC < 0) return false;

    int curR = startRow;
    int curC = startCol + 1;
    for (int pass = 0; pass < 2; pass++) {
        int rFrom = (pass == 0) ? curR : 0;
        int rTo = (pass == 0) ? maxR : curR;
        for (int r = rFrom; r <= rTo; r++) {
            int cFrom = (pass == 0 && r == curR) ? curC : 0;
            for (int c = cFrom; c <= maxC; c++) {
                SheetCell* cell = SheetTabGetCell(tab, r, c);
                if (!cell) continue;
                if (ContainsCaseInsensitive(SheetCellDisp(cell), query) ||
                    ContainsCaseInsensitive(SheetCellRaw(cell), query)) {
                    *outCol = c;
                    *outRow = r;
                    return true;
                }
            }
        }
    }
    return false;
}

int SheetModelReplaceAll(SheetWorkbook* wb, const char* findQuery, const char* replaceText) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !findQuery || !findQuery[0]) return 0;
    if (!replaceText) replaceText = "";

    int fLen = (int)strlen(findQuery);
    int rLen = (int)strlen(replaceText);
    int replaced = 0;

    SheetRange full = { 0, 0, tab->maxUsedCol, tab->maxUsedRow };
    if (full.endCol >= 0 && full.endRow >= 0) {
        SheetModelPushUndo(wb, &full);
    }

    for (int r = 0; r <= tab->maxUsedRow; r++) {
        for (int c = 0; c <= tab->maxUsedCol; c++) {
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            if (!cell) continue;
            const char* raw = SheetCellRaw(cell);
            if (!raw[0] || !ContainsCaseInsensitive(raw, findQuery)) continue;

            char out[SHEET_CELL_TEXT_LEN];
            int oi = 0;
            int i = 0;
            while (raw[i] && oi < SHEET_CELL_TEXT_LEN - 1) {
                bool match = true;
                for (int j = 0; j < fLen; j++) {
                    char a = raw[i + j];
                    char b = findQuery[j];
                    if (!a) { match = false; break; }
                    if (a >= 'A' && a <= 'Z') a += 32;
                    if (b >= 'A' && b <= 'Z') b += 32;
                    if (a != b) { match = false; break; }
                }
                if (match) {
                    for (int k = 0; k < rLen && oi < SHEET_CELL_TEXT_LEN - 1; k++) {
                        out[oi++] = replaceText[k];
                    }
                    i += fLen;
                } else {
                    out[oi++] = raw[i++];
                }
            }
            out[oi] = '\0';
            SheetStrSet(&cell->raw, out);
            char* endp = NULL;
            double v = strtod(out, &endp);
            if (out[0] == '=') {
                cell->type = CELL_TYPE_FORMULA;
            } else if (out[0] != '\0' && endp && *endp == '\0') {
                cell->type = CELL_TYPE_NUMBER;
                cell->computedValue = v;
                SheetStrSet(&cell->disp, out);
            } else {
                cell->type = out[0] ? CELL_TYPE_TEXT : CELL_TYPE_EMPTY;
                cell->computedValue = 0.0;
                SheetStrSet(&cell->disp, out);
            }
            cell->cachedTextW = -1;
            replaced++;
        }
    }

    if (replaced > 0) {
        SheetModelRecomputeTabMeta(tab);
        wb->isDirty = true;
        SheetEvaluateWorkbook(wb);
    }
    return replaced;
}

int SheetModelAddChart(SheetWorkbook* wb, uint8_t type, const SheetRange* range,
                       int x, int y, int w, int h, const char* title) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return -1;
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        if (!tab->charts[i].active) { slot = i; break; }
    }
    if (slot < 0) return -1;
    SheetChart* ch = &tab->charts[slot];
    memset(ch, 0, sizeof(SheetChart));
    ch->active = true;
    ch->type = type;
    ch->range = *range;
    ch->x = x;
    ch->y = y;
    ch->w = w > 120 ? w : 240;
    ch->h = h > 90 ? h : 160;
    if (title && title[0]) {
        strncpy(ch->title, title, sizeof(ch->title) - 1);
    } else {
        strcpy(ch->title, "Chart");
    }
    if (slot >= tab->chartCount) tab->chartCount = slot + 1;
    wb->isDirty = true;
    return slot;
}

void SheetModelDeleteChart(SheetWorkbook* wb, int chartIdx) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || chartIdx < 0 || chartIdx >= 4) return;
    tab->charts[chartIdx].active = false;
    while (tab->chartCount > 0 && !tab->charts[tab->chartCount - 1].active) {
        tab->chartCount--;
    }
    wb->isDirty = true;
}

bool SheetModelAddValRule(SheetWorkbook* wb, const SheetRange* range, const char* options) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range || !options || !options[0]) return false;
    if (tab->valRuleCount >= 16) return false;
    SheetValRule* vr = &tab->valRules[tab->valRuleCount++];
    vr->range = *range;
    strncpy(vr->options, options, sizeof(vr->options) - 1);
    vr->options[sizeof(vr->options) - 1] = '\0';
    vr->active = true;
    wb->isDirty = true;
    return true;
}

void SheetModelClearValRules(SheetWorkbook* wb, const SheetRange* range) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return;
    if (!range) { tab->valRuleCount = 0; wb->isDirty = true; return; }
    int w = 0;
    for (int i = 0; i < tab->valRuleCount; i++) {
        SheetValRule* vr = &tab->valRules[i];
        bool ov = !(vr->range.endCol < range->startCol || vr->range.startCol > range->endCol ||
                    vr->range.endRow < range->startRow || vr->range.startRow > range->endRow);
        if (!ov) tab->valRules[w++] = *vr;
    }
    tab->valRuleCount = w;
    wb->isDirty = true;
}

const SheetValRule* SheetModelGetValRule(const SheetTab* tab, int row, int col) {
    if (!tab) return NULL;
    for (int i = tab->valRuleCount - 1; i >= 0; i--) {
        const SheetValRule* vr = &tab->valRules[i];
        if (!vr->active) continue;
        if (col >= vr->range.startCol && col <= vr->range.endCol &&
            row >= vr->range.startRow && row <= vr->range.endRow) {
            return vr;
        }
    }
    return NULL;
}

void SheetModelSetColHidden(SheetWorkbook* wb, int col, bool hidden) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || col < 0 || col >= SHEET_MAX_COLS) return;
    if (hidden) tab->colHidden[col >> 3] |= (uint8_t)(1u << (col & 7));
    else tab->colHidden[col >> 3] &= (uint8_t)~(1u << (col & 7));
}

void SheetModelSetRowHidden(SheetWorkbook* wb, int row, bool hidden) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || row < 0 || row >= SHEET_MAX_ROWS) return;
    if (hidden) tab->rowHidden[row >> 3] |= (uint8_t)(1u << (row & 7));
    else tab->rowHidden[row >> 3] &= (uint8_t)~(1u << (row & 7));
}

void SheetModelUnhideAll(SheetWorkbook* wb) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return;
    memset(tab->colHidden, 0, sizeof(tab->colHidden));
    if (!tab->filterActive) {
        memset(tab->rowHidden, 0, sizeof(tab->rowHidden));
    }
}

/* ========================================================================= */
/* Phase A: Pivot Table, Remove Duplicates & Split Text to Columns           */
/* ========================================================================= */

bool SheetModelBuildPivot(SheetWorkbook* wb, const SheetRange* srcRange,
                          int groupColOffset, int valColOffset, uint8_t aggOp) {
    SheetTab* srcTab = SheetModelGetActiveTab(wb);
    if (!srcTab || !srcRange) return false;
    int gCol = srcRange->startCol + groupColOffset;
    int vCol = srcRange->startCol + valColOffset;
    if (gCol > srcRange->endCol || vCol > srcRange->endCol) return false;
    if (srcRange->endRow <= srcRange->startRow) return false;

    typedef struct { char key[48]; double sum; double minV; double maxV; int cnt; } PivotGrp;
    PivotGrp groups[64];
    int grpCnt = 0;

    for (int r = srcRange->startRow + 1; r <= srcRange->endRow; r++) {
        SheetCell* gc = SheetTabGetCell(srcTab, r, gCol);
        const char* k = (gc && SheetCellDisp(gc)[0]) ? SheetCellDisp(gc) : "(Blank)";
        SheetCell* vc = SheetTabGetCell(srcTab, r, vCol);
        double v = 0.0;
        bool hasNum = CellHasNumeric(vc, &v);

        int found = -1;
        for (int i = 0; i < grpCnt; i++) {
            if (strcmp(groups[i].key, k) == 0) { found = i; break; }
        }
        if (found < 0) {
            if (grpCnt >= 64) continue;
            found = grpCnt++;
            strncpy(groups[found].key, k, 47);
            groups[found].key[47] = '\0';
            groups[found].sum = 0.0;
            groups[found].minV = hasNum ? v : 0.0;
            groups[found].maxV = hasNum ? v : 0.0;
            groups[found].cnt = 0;
        }
        if (hasNum || aggOp == 1) {
            if (hasNum) {
                if (groups[found].cnt == 0 || v < groups[found].minV) groups[found].minV = v;
                if (groups[found].cnt == 0 || v > groups[found].maxV) groups[found].maxV = v;
                groups[found].sum += v;
            }
            groups[found].cnt++;
        }
    }

    int pTab = SheetModelAddTab(wb, "Pivot");
    if (pTab < 0) return false;

    SheetCell* h0 = SheetTabGetCell(srcTab, srcRange->startRow, gCol);
    SheetCell* h1 = SheetTabGetCell(srcTab, srcRange->startRow, vCol);
    const char* gHdr = (h0 && SheetCellDisp(h0)[0]) ? SheetCellDisp(h0) : "Group";
    const char* vHdr = (h1 && SheetCellDisp(h1)[0]) ? SheetCellDisp(h1) : "Value";
    static const char* kOpNames[5] = { "SUM", "COUNT", "AVG", "MIN", "MAX" };
    char valTitle[64];
    snprintf(valTitle, sizeof(valTitle), "%s of %s", kOpNames[aggOp < 5 ? aggOp : 0], vHdr);

    SheetModelSetCellText(wb, 0, 0, gHdr);
    SheetModelSetCellText(wb, 1, 0, valTitle);
    SheetRange hdrRng = {0, 0, 1, 0};
    SheetModelSetRangeFormat(wb, &hdrRng, CELL_FMT_BOLD, true);
    SheetModelSetRangeColors(wb, &hdrRng, 0xFFE6F4EA, 0xFF107C41, true, true);

    for (int i = 0; i < grpCnt; i++) {
        double outV = groups[i].sum;
        if (aggOp == 1) outV = (double)groups[i].cnt;
        else if (aggOp == 2) outV = groups[i].cnt > 0 ? (groups[i].sum / groups[i].cnt) : 0.0;
        else if (aggOp == 3) outV = groups[i].minV;
        else if (aggOp == 4) outV = groups[i].maxV;

        char numBuf[32];
        SheetFormatNumber(outV, numBuf, sizeof(numBuf));
        SheetModelSetCellText(wb, 0, i + 1, groups[i].key);
        SheetModelSetCellText(wb, 1, i + 1, numBuf);
    }

    int totRow = grpCnt + 1;
    SheetModelSetCellText(wb, 0, totRow, "Grand Total");
    if (grpCnt > 0) {
        char fbuf[48];
        snprintf(fbuf, sizeof(fbuf), "=SUM(B2:B%d)", grpCnt + 1);
        SheetModelSetCellText(wb, 1, totRow, fbuf);
    }
    SheetRange totRng = {0, totRow, 1, totRow};
    SheetModelSetRangeFormat(wb, &totRng, CELL_FMT_BOLD, true);
    SheetModelSetRangeBorders(wb, &totRng, CELL_BORDER_TOP | CELL_BORDER_DOUBLE_B, 0xFF3C4043);
    wb->tabs[pTab].colWidths[0] = 130;
    wb->tabs[pTab].colWidths[1] = 110;
    wb->isDirty = true;
    return true;
}

int SheetModelRemoveDuplicates(SheetWorkbook* wb, const SheetRange* range) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range || range->endRow <= range->startRow) return 0;
    SheetModelPushUndo(wb, range);

    int cols = range->endCol - range->startCol + 1;
    int rows = range->endRow - range->startRow + 1;
    int keepRows[256];
    int keepCnt = 0;
    int removed = 0;

    for (int r = range->startRow; r <= range->endRow; r++) {
        bool dup = false;
        for (int ki = 0; ki < keepCnt; ki++) {
            int kr = keepRows[ki];
            bool same = true;
            for (int c = range->startCol; c <= range->endCol; c++) {
                SheetCell* ca = SheetTabGetCell(tab, r, c);
                SheetCell* cb = SheetTabGetCell(tab, kr, c);
                const char* sa = ca ? SheetCellDisp(ca) : "";
                const char* sb = cb ? SheetCellDisp(cb) : "";
                if (strcmp(sa, sb) != 0) { same = false; break; }
            }
            if (same) { dup = true; break; }
        }
        if (dup) removed++;
        else if (keepCnt < 256) keepRows[keepCnt++] = r;
    }

    if (removed > 0) {
        SheetCell* tmp = (SheetCell*)malloc((size_t)(keepCnt * cols) * sizeof(SheetCell));
        if (tmp) {
            memset(tmp, 0, (size_t)(keepCnt * cols) * sizeof(SheetCell));
            for (int i = 0; i < keepCnt; i++) {
                for (int dc = 0; dc < cols; dc++) {
                    SheetCell* s = SheetTabGetCell(tab, keepRows[i], range->startCol + dc);
                    if (s) CopyCellDeep(&tmp[i * cols + dc], s);
                    else { tmp[i * cols + dc].bgColor = 0xFFFFFFFF; tmp[i * cols + dc].textColor = 0xFF000000; tmp[i * cols + dc].mergeId = -1; }
                }
            }
            for (int i = 0; i < rows; i++) {
                int tr = range->startRow + i;
                for (int dc = 0; dc < cols; dc++) {
                    int tc = range->startCol + dc;
                    SheetCell* dst = SheetTabGetOrCreateCell(tab, tr, tc);
                    if (!dst) continue;
                    if (i < keepCnt) CopyCellDeep(dst, &tmp[i * cols + dc]);
                    else ResetCellDeep(dst);
                }
            }
            for (int i = 0; i < keepCnt * cols; i++) {
                SheetStrFree(&tmp[i].raw);
                SheetStrFree(&tmp[i].disp);
            }
            free(tmp);
        }
        SheetModelRecomputeTabMeta(tab);
        wb->isDirty = true;
        SheetEvaluateWorkbook(wb);
    }
    return removed;
}

int SheetModelSplitTextToColumns(SheetWorkbook* wb, const SheetRange* range, char delim) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab || !range) return 0;
    SheetRange undoRng = { range->startCol, range->startRow,
                           (range->startCol + 15 < SHEET_MAX_COLS) ? range->startCol + 15 : SHEET_MAX_COLS - 1,
                           range->endRow };
    SheetModelPushUndo(wb, &undoRng);

    int splitCount = 0;
    for (int r = range->startRow; r <= range->endRow; r++) {
        SheetCell* src = SheetTabGetCell(tab, r, range->startCol);
        if (!src) continue;
        char copy[SHEET_CELL_TEXT_LEN];
        strncpy(copy, SheetCellDisp(src), sizeof(copy) - 1);
        copy[sizeof(copy) - 1] = '\0';
        if (!copy[0]) continue;

        char* p = copy;
        int colOff = 0;
        bool hadDelim = false;
        while (*p && range->startCol + colOff < SHEET_MAX_COLS) {
            while (*p == ' ' && delim != ' ') p++;
            char* next = strchr(p, delim);
            if (next) { *next = '\0'; hadDelim = true; }
            SheetModelSetCellText(wb, range->startCol + colOff, r, p);
            colOff++;
            if (!next) break;
            p = next + 1;
        }
        if (hadDelim) splitCount++;
    }
    return splitCount;
}

/* ========================================================================= */
/* Phase B: Named Ranges                                                     */
/* ========================================================================= */

bool SheetModelDefineName(SheetWorkbook* wb, const char* name, int tabIdx, const SheetRange* range) {
    if (!wb || !name || !name[0] || !range) return false;
    for (int i = 0; i < wb->nameCount; i++) {
        if (wb->names[i].active && strcmp(wb->names[i].name, name) == 0) {
            wb->names[i].tabIdx = tabIdx;
            wb->names[i].range = *range;
            wb->isDirty = true;
            return true;
        }
    }
    if (wb->nameCount >= SHEET_MAX_NAMES) return false;
    SheetNamedRange* nr = &wb->names[wb->nameCount++];
    strncpy(nr->name, name, sizeof(nr->name) - 1);
    nr->name[sizeof(nr->name) - 1] = '\0';
    nr->tabIdx = tabIdx;
    nr->range = *range;
    nr->active = true;
    wb->isDirty = true;
    return true;
}

const SheetNamedRange* SheetModelFindName(const SheetWorkbook* wb, const char* name) {
    if (!wb || !name || !name[0]) return NULL;
    for (int i = 0; i < wb->nameCount; i++) {
        if (wb->names[i].active && strcmp(wb->names[i].name, name) == 0) {
            return &wb->names[i];
        }
    }
    return NULL;
}

void SheetModelDeleteName(SheetWorkbook* wb, const char* name) {
    if (!wb || !name) return;
    for (int i = 0; i < wb->nameCount; i++) {
        if (wb->names[i].active && strcmp(wb->names[i].name, name) == 0) {
            wb->names[i].active = false;
            wb->isDirty = true;
        }
    }
}

/* ========================================================================= */
/* Phase C: Accounting & Financial Templates (Data-Driven)                   */
/* ========================================================================= */

typedef struct { int c; int r; const char* txt; bool bold; uint8_t numFmt; uint32_t bg; } TplCell;

static void ApplyTemplateCells(SheetWorkbook* wb, const TplCell* cells, int count) {
    for (int i = 0; i < count; i++) {
        SheetModelSetCellText(wb, cells[i].c, cells[i].r, cells[i].txt);
        SheetRange rg = { cells[i].c, cells[i].r, cells[i].c, cells[i].r };
        if (cells[i].bold) SheetModelSetRangeFormat(wb, &rg, CELL_FMT_BOLD, true);
        if (cells[i].numFmt != 0) SheetModelSetRangeNumFormat(wb, &rg, cells[i].numFmt);
        if (cells[i].bg != 0) SheetModelSetRangeColors(wb, &rg, cells[i].bg, 0, true, false);
    }
}

void SheetModelLoadTemplate(SheetWorkbook* wb, int templateId) {
    if (!wb) return;
    SheetModelInit(wb);
    SheetTab* tab = SheetModelGetActiveTab(wb);

    if (templateId == 0) {
        static const TplCell kInv[] = {
            {0,0,"INVOICE",true,0,0xFFE6F4EA}, {1,0,"",false,0,0xFFE6F4EA}, {2,0,"",false,0,0xFFE6F4EA}, {3,0,"#INV-001",true,0,0xFFE6F4EA},
            {0,2,"Item",true,0,0xFFF1F3F4}, {1,2,"Qty",true,0,0xFFF1F3F4}, {2,2,"Rate",true,0,0xFFF1F3F4}, {3,2,"Amount",true,0,0xFFF1F3F4},
            {0,3,"Consulting",false,0,0}, {1,3,"10",false,0,0}, {2,3,"1500",false,NUM_FMT_CURRENCY_INR,0}, {3,3,"=B4*C4",false,NUM_FMT_CURRENCY_INR,0},
            {0,4,"License",false,0,0}, {1,4,"2",false,0,0}, {2,4,"4500",false,NUM_FMT_CURRENCY_INR,0}, {3,4,"=B5*C5",false,NUM_FMT_CURRENCY_INR,0},
            {2,6,"Subtotal",true,0,0}, {3,6,"=SUM(D4:D5)",true,NUM_FMT_CURRENCY_INR,0},
            {2,7,"GST (18%)",false,0,0}, {3,7,"=D7*0.18",false,NUM_FMT_CURRENCY_INR,0},
            {2,8,"Grand Total",true,0,0xFFE6F4EA}, {3,8,"=D7+D8",true,NUM_FMT_CURRENCY_INR,0xFFE6F4EA}
        };
        SheetModelRenameTab(wb, 0, "Invoice");
        ApplyTemplateCells(wb, kInv, (int)(sizeof(kInv) / sizeof(kInv[0])));
        if (tab) { tab->colWidths[0] = 120; tab->colWidths[2] = 95; tab->colWidths[3] = 110; }
    } else if (templateId == 1) {
        static const TplCell kBud[] = {
            {0,0,"Monthly Budget",true,0,0xFFE6F4EA}, {1,0,"Planned",true,0,0xFFE6F4EA}, {2,0,"Actual",true,0,0xFFE6F4EA}, {3,0,"Variance",true,0,0xFFE6F4EA},
            {0,1,"Salary Income",false,0,0}, {1,1,"85000",false,NUM_FMT_ACCOUNTING,0}, {2,1,"85000",false,NUM_FMT_ACCOUNTING,0}, {3,1,"=C2-B2",false,NUM_FMT_ACCOUNTING,0},
            {0,2,"Rent",false,0,0}, {1,2,"22000",false,NUM_FMT_ACCOUNTING,0}, {2,2,"22000",false,NUM_FMT_ACCOUNTING,0}, {3,2,"=B3-C3",false,NUM_FMT_ACCOUNTING,0},
            {0,3,"Utilities",false,0,0}, {1,3,"4500",false,NUM_FMT_ACCOUNTING,0}, {2,3,"5100",false,NUM_FMT_ACCOUNTING,0}, {3,3,"=B4-C4",false,NUM_FMT_ACCOUNTING,0},
            {0,4,"Groceries",false,0,0}, {1,4,"12000",false,NUM_FMT_ACCOUNTING,0}, {2,4,"10800",false,NUM_FMT_ACCOUNTING,0}, {3,4,"=B5-C5",false,NUM_FMT_ACCOUNTING,0},
            {0,5,"Net Savings",true,0,0xFFE8F0FE}, {1,5,"=B2-SUM(B3:B5)",true,NUM_FMT_ACCOUNTING,0xFFE8F0FE}, {2,5,"=C2-SUM(C3:C5)",true,NUM_FMT_ACCOUNTING,0xFFE8F0FE}, {3,5,"=C6-B6",true,NUM_FMT_ACCOUNTING,0xFFE8F0FE}
        };
        SheetModelRenameTab(wb, 0, "Budget");
        ApplyTemplateCells(wb, kBud, (int)(sizeof(kBud) / sizeof(kBud[0])));
        if (tab) { tab->colWidths[0] = 120; tab->colWidths[1] = 95; tab->colWidths[2] = 95; tab->colWidths[3] = 95; }
    } else if (templateId == 2) {
        static const TplCell kGst[] = {
            {0,0,"Date",true,0,0xFFF1F3F4}, {1,0,"Vendor",true,0,0xFFF1F3F4}, {2,0,"Taxable",true,0,0xFFF1F3F4}, {3,0,"CGST 9%",true,0,0xFFF1F3F4}, {4,0,"SGST 9%",true,0,0xFFF1F3F4}, {5,0,"Total",true,0,0xFFF1F3F4},
            {0,1,"2026-12-01",false,0,0}, {1,1,"Cloud Host",false,0,0}, {2,1,"10000",false,NUM_FMT_ACCOUNTING,0}, {3,1,"=C2*0.09",false,NUM_FMT_ACCOUNTING,0}, {4,1,"=C2*0.09",false,NUM_FMT_ACCOUNTING,0}, {5,1,"=C2+D2+E2",false,NUM_FMT_ACCOUNTING,0},
            {0,2,"2026-12-05",false,0,0}, {1,2,"Office Supply",false,0,0}, {2,2,"4500",false,NUM_FMT_ACCOUNTING,0}, {3,2,"=C3*0.09",false,NUM_FMT_ACCOUNTING,0}, {4,2,"=C3*0.09",false,NUM_FMT_ACCOUNTING,0}, {5,2,"=C3+D3+E3",false,NUM_FMT_ACCOUNTING,0},
            {1,4,"Totals",true,0,0xFFE6F4EA}, {2,4,"=SUM(C2:C3)",true,NUM_FMT_ACCOUNTING,0xFFE6F4EA}, {3,4,"=SUM(D2:D3)",true,NUM_FMT_ACCOUNTING,0xFFE6F4EA}, {4,4,"=SUM(E2:E3)",true,NUM_FMT_ACCOUNTING,0xFFE6F4EA}, {5,4,"=SUM(F2:F3)",true,NUM_FMT_ACCOUNTING,0xFFE6F4EA}
        };
        SheetModelRenameTab(wb, 0, "GST Ledger");
        ApplyTemplateCells(wb, kGst, (int)(sizeof(kGst) / sizeof(kGst[0])));
        if (tab) { tab->colWidths[0] = 90; tab->colWidths[1] = 105; }
    } else {
        static const TplCell kLoan[] = {
            {0,0,"Loan Calculator",true,0,0xFFE6F4EA}, {1,0,"",false,0,0xFFE6F4EA},
            {0,1,"Principal",false,0,0}, {1,1,"500000",false,NUM_FMT_CURRENCY_INR,0},
            {0,2,"Annual Rate",false,0,0}, {1,2,"0.09",false,NUM_FMT_PERCENT,0},
            {0,3,"Months",false,0,0}, {1,3,"60",false,0,0},
            {0,4,"Monthly EMI",true,0,0xFFE8F0FE}, {1,4,"=-PMT(B3/12,B4,B2)",true,NUM_FMT_CURRENCY_INR,0xFFE8F0FE},
            {0,5,"Total Payment",true,0,0}, {1,5,"=B5*B4",true,NUM_FMT_CURRENCY_INR,0},
            {0,6,"Total Interest",true,0,0}, {1,6,"=B6-B2",true,NUM_FMT_CURRENCY_INR,0}
        };
        SheetModelRenameTab(wb, 0, "Loan EMI");
        ApplyTemplateCells(wb, kLoan, (int)(sizeof(kLoan) / sizeof(kLoan[0])));
        if (tab) { tab->colWidths[0] = 120; tab->colWidths[1] = 120; }
    }
    wb->isDirty = false;
}

/* ========================================================================= */
/* Phase D: Tab Management                                                   */
/* ========================================================================= */

int SheetModelDuplicateTab(SheetWorkbook* wb, int tabIdx) {
    if (!wb || tabIdx < 0 || tabIdx >= wb->tabCount || wb->tabCount >= SHEET_MAX_TABS) return -1;
    char newName[SHEET_TAB_NAME_LEN];
    snprintf(newName, sizeof(newName), "%s Copy", wb->tabs[tabIdx].name);
    int dstIdx = SheetModelAddTab(wb, newName);
    if (dstIdx < 0) return -1;

    SheetTab* src = &wb->tabs[tabIdx];
    SheetTab* dst = &wb->tabs[dstIdx];
    memcpy(dst->colWidths, src->colWidths, sizeof(dst->colWidths));
    memcpy(dst->rowHeights, src->rowHeights, sizeof(dst->rowHeights));
    dst->freezeRow = src->freezeRow;
    dst->freezeCol = src->freezeCol;
    dst->tabColor = src->tabColor;
    dst->hideGridlines = src->hideGridlines;
    for (int r = 0; r <= src->maxUsedRow; r++) {
        for (int c = 0; c <= src->maxUsedCol; c++) {
            SheetCell* sc = SheetTabGetCell(src, r, c);
            if (!sc) continue;
            SheetCell* dc = SheetTabGetOrCreateCell(dst, r, c);
            if (dc) CopyCellDeep(dc, sc);
        }
    }
    SheetModelRecomputeTabMeta(dst);
    SheetEvaluateAll(dst);
    wb->isDirty = true;
    return dstIdx;
}

void SheetModelMoveTab(SheetWorkbook* wb, int tabIdx, int dir) {
    if (!wb || tabIdx < 0 || tabIdx >= wb->tabCount) return;
    int target = tabIdx + dir;
    if (target < 0 || target >= wb->tabCount) return;
    SheetTab tmp = wb->tabs[tabIdx];
    wb->tabs[tabIdx] = wb->tabs[target];
    wb->tabs[target] = tmp;
    if (wb->activeTab == tabIdx) wb->activeTab = target;
    else if (wb->activeTab == target) wb->activeTab = tabIdx;
    wb->isDirty = true;
}
