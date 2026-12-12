/**
 * @file sheet_fs.cpp
 * @brief RFC 4180 CSV file persistence for XESheets
 */

#include "sheet_fs.h"
#include "sheet_model.h"
#include "sheet_eval.h"
#include <sys/_kefile.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

static inline int IsAlnum(int c) {
    return isalpha(c) || isdigit(c);
}

static void EnsureSheetDir(void) {
    static bool created = false;
    if (!created) {
        _KeCreateDir((char*)"/sheet");
        created = true;
    }
}

static void MakeSafeCSVPath(const char* name, char* outPath, size_t outSize) {
    if (!name || name[0] == '\0') {
        snprintf(outPath, outSize, "/sheet/SHEET1.CSV");
        return;
    }

    if (name[0] == '/') {
        strncpy(outPath, name, outSize - 1);
        outPath[outSize - 1] = '\0';
        return;
    }

    char base[9];
    size_t j = 0;
    for (size_t i = 0; name[i] != '\0' && name[i] != '.' && j < 8; i++) {
        char c = name[i];
        if (IsAlnum((unsigned char)c)) {
            base[j++] = (char)toupper((unsigned char)c);
        }
    }
    if (j == 0) {
        strcpy(base, "SHEET1");
        j = 6;
    }
    base[j] = '\0';
    snprintf(outPath, outSize, "/sheet/%s.CSV", base);
}

static inline void CsvAppendChar(char* buf, size_t* pos, size_t cap, char c) {
    if (*pos < cap - 1) {
        buf[(*pos)++] = c;
    }
}

static inline void CsvAppendStr(char* buf, size_t* pos, size_t cap, const char* str, size_t len) {
    if (*pos + len < cap - 1) {
        memcpy(buf + *pos, (void*)str, len);
        *pos += len;
    }
}

static bool WriteBufferToFile(const char* safePath, const char* buf, size_t totalLen) {
    _KeRemoveFile((char*)safePath);
    int fd = _KeOpenFile((char*)safePath, FILE_OPEN_WRITE | FILE_OPEN_CREAT);
    if (fd < 0) {
        _KePrint("XESheets: Failed to open %s for write\n", safePath);
        return false;
    }
    if (totalLen > 0) {
        _KeWriteFile(fd, (void*)buf, totalLen);
    }
    _KeCloseFile(fd);
    return true;
}

static void AppendFmt(char* buf, size_t* pos, size_t cap, const char* fmt, ...) {
    if (*pos >= cap - 1) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t adv = (size_t)n;
        if (*pos + adv >= cap) *pos = cap - 1;
        else *pos += adv;
    }
}

bool SheetFSExportCSV(SheetWorkbook* wb, const char* filepath) {
    if (!wb) return false;
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return false;

    EnsureSheetDir();
    char safePath[SHEET_PATH_MAX];
    MakeSafeCSVPath(filepath ? filepath : wb->filepath, safePath, sizeof(safePath));

    int maxR = tab->maxUsedRow;
    int maxC = tab->maxUsedCol;
    if (maxR < 0) maxR = 0;
    if (maxC < 0) maxC = 0;

    /* Allocate contiguous CSV buffer (256 KB) */
    size_t cap = 262144;
    char* csvBuf = (char*)malloc(cap);
    if (!csvBuf) return false;
    size_t totalLen = 0;

    /* Write CSV lines into contiguous memory buffer */
    for (int r = 0; r <= maxR; r++) {
        for (int c = 0; c <= maxC; c++) {
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            const char* val = cell ? SheetCellRaw(cell) : "";

            bool needsQuotes = false;
            for (int k = 0; val[k] != '\0'; k++) {
                if (val[k] == ',' || val[k] == '"' || val[k] == '\n' || val[k] == '\r') {
                    needsQuotes = true;
                    break;
                }
            }

            if (needsQuotes) {
                CsvAppendChar(csvBuf, &totalLen, cap, '"');
                for (int k = 0; val[k] != '\0'; k++) {
                    if (val[k] == '"') {
                        CsvAppendChar(csvBuf, &totalLen, cap, '"');
                    }
                    CsvAppendChar(csvBuf, &totalLen, cap, val[k]);
                }
                CsvAppendChar(csvBuf, &totalLen, cap, '"');
            } else {
                CsvAppendStr(csvBuf, &totalLen, cap, val, strlen(val));
            }

            if (c < maxC) {
                CsvAppendChar(csvBuf, &totalLen, cap, ',');
            }
        }

        CsvAppendChar(csvBuf, &totalLen, cap, '\r');
        CsvAppendChar(csvBuf, &totalLen, cap, '\n');
    }

    bool ok = WriteBufferToFile(safePath, csvBuf, totalLen);
    free(csvBuf);
    if (!ok) return false;

    strncpy(wb->filepath, safePath, sizeof(wb->filepath) - 1);
    wb->filepath[sizeof(wb->filepath) - 1] = '\0';
    wb->isDirty = false;
    return true;
}

static inline void SetImportedCellText(SheetTab* tab, int row, int col, const char* text) {
    if (!tab || row >= SHEET_MAX_ROWS || col >= SHEET_MAX_COLS || !text || text[0] == '\0') return;
    SheetCell* cell = SheetTabGetOrCreateCell(tab, row, col);
    if (cell) SheetStrSet(&cell->raw, text);
}

bool SheetFSImportCSV(SheetWorkbook* wb, const char* filepath) {
    if (!wb || !filepath) return false;
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return false;

    char safePath[SHEET_PATH_MAX];
    MakeSafeCSVPath(filepath, safePath, sizeof(safePath));

    int fd = _KeOpenFile(safePath, FILE_OPEN_READ_ONLY);
    if (fd < 0) {
        _KePrint("XESheets: Failed to open %s for read\n", safePath);
        return false;
    }

    char* buffer = (char*)malloc(262144);
    if (!buffer) {
        _KeCloseFile(fd);
        return false;
    }

    int bytesRead = _KeReadFile(fd, buffer, 262143);
    _KeCloseFile(fd);

    if (bytesRead < 0) {
        free(buffer);
        return false;
    }
    buffer[bytesRead] = '\0';

    /* Clear current active sheet */
    SheetRange allRange = {0, 0, SHEET_MAX_COLS - 1, SHEET_MAX_ROWS - 1};
    SheetModelClearRange(wb, &allRange);

    if (bytesRead == 0) {
        free(buffer);
        wb->isDirty = false;
        return true;
    }

    /* RFC 4180 state-machine parser */
    int row = 0;
    int col = 0;
    int i = 0;
    char fieldBuf[SHEET_CELL_TEXT_LEN];
    int fLen = 0;

    enum {
        STATE_START_FIELD,
        STATE_IN_UNQUOTED,
        STATE_IN_QUOTED,
        STATE_QUOTE_IN_QUOTED
    } state = STATE_START_FIELD;

    while (i < bytesRead && row < SHEET_MAX_ROWS) {
        char ch = buffer[i++];
        if (ch == '\0') {
            break; /* Reached end of valid text */
        }

        switch (state) {
        case STATE_START_FIELD:
            if (ch == '"') {
                state = STATE_IN_QUOTED;
            } else if (ch == ',') {
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                col++;
                fLen = 0;
            } else if (ch == '\r') {
                if (i < bytesRead && buffer[i] == '\n') i++;
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                row++;
                col = 0;
                fLen = 0;
            } else if (ch == '\n') {
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                row++;
                col = 0;
                fLen = 0;
            } else {
                if (fLen < SHEET_CELL_TEXT_LEN - 1) fieldBuf[fLen++] = ch;
                state = STATE_IN_UNQUOTED;
            }
            break;

        case STATE_IN_UNQUOTED:
            if (ch == ',') {
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                col++;
                fLen = 0;
                state = STATE_START_FIELD;
            } else if (ch == '\r') {
                if (i < bytesRead && buffer[i] == '\n') i++;
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                row++;
                col = 0;
                fLen = 0;
                state = STATE_START_FIELD;
            } else if (ch == '\n') {
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                row++;
                col = 0;
                fLen = 0;
                state = STATE_START_FIELD;
            } else {
                if (fLen < SHEET_CELL_TEXT_LEN - 1) fieldBuf[fLen++] = ch;
            }
            break;

        case STATE_IN_QUOTED:
            if (ch == '"') {
                state = STATE_QUOTE_IN_QUOTED;
            } else {
                if (fLen < SHEET_CELL_TEXT_LEN - 1) fieldBuf[fLen++] = ch;
            }
            break;

        case STATE_QUOTE_IN_QUOTED:
            if (ch == '"') {
                /* Escaped double quote */
                if (fLen < SHEET_CELL_TEXT_LEN - 1) fieldBuf[fLen++] = '"';
                state = STATE_IN_QUOTED;
            } else if (ch == ',') {
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                col++;
                fLen = 0;
                state = STATE_START_FIELD;
            } else if (ch == '\r') {
                if (i < bytesRead && buffer[i] == '\n') i++;
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                row++;
                col = 0;
                fLen = 0;
                state = STATE_START_FIELD;
            } else if (ch == '\n') {
                if (col < SHEET_MAX_COLS) {
                    fieldBuf[fLen] = '\0';
                    SetImportedCellText(tab, row, col, fieldBuf);
                }
                row++;
                col = 0;
                fLen = 0;
                state = STATE_START_FIELD;
            } else {
                if (fLen < SHEET_CELL_TEXT_LEN - 1) fieldBuf[fLen++] = ch;
                state = STATE_IN_UNQUOTED;
            }
            break;
        }
    }

    /* Save trailing field if any */
    if (fLen > 0 && row < SHEET_MAX_ROWS && col < SHEET_MAX_COLS) {
        fieldBuf[fLen] = '\0';
        SetImportedCellText(tab, row, col, fieldBuf);
    }

    SheetModelRecomputeTabMeta(tab);

    free(buffer);
    strncpy(wb->filepath, safePath, sizeof(wb->filepath) - 1);
    wb->filepath[sizeof(wb->filepath) - 1] = '\0';
    wb->isDirty = false;

    SheetEvaluateAll(tab);
    return true;
}

/* -------------------------------------------------------------
 * Native Multi-Tab .xes Workbook Persistence
 * ------------------------------------------------------------- */

static bool EndsWithCI(const char* str, const char* suffix) {
    if (!str || !suffix) return false;
    size_t sl = strlen(str);
    size_t xl = strlen(suffix);
    if (sl < xl) return false;
    const char* p = str + (sl - xl);
    for (size_t i = 0; i < xl; i++) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)suffix[i])) return false;
    }
    return true;
}

static void AppendEscaped(char* buf, size_t* pos, size_t cap, const char* s) {
    for (size_t i = 0; s[i] != '\0'; i++) {
        if (s[i] == '\\' || s[i] == '\n' || s[i] == '\r') {
            CsvAppendChar(buf, pos, cap, '\\');
            if (s[i] == '\n') CsvAppendChar(buf, pos, cap, 'n');
            else if (s[i] == '\r') CsvAppendChar(buf, pos, cap, 'r');
            else CsvAppendChar(buf, pos, cap, '\\');
        } else {
            CsvAppendChar(buf, pos, cap, s[i]);
        }
    }
}

static void UnescapeField(const char* src, char* dst, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < cap; i++) {
        if (src[i] == '\\' && src[i + 1] != '\0') {
            i++;
            if (src[i] == 'n') dst[j++] = '\n';
            else if (src[i] == 'r') dst[j++] = '\r';
            else dst[j++] = src[i];
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

bool SheetFSExportXES(SheetWorkbook* wb, const char* filepath) {
    if (!wb) return false;
    EnsureSheetDir();
    const char* path = (filepath && filepath[0]) ? filepath : "/sheet/WORKBOOK.XES";

    size_t cap = 524288;
    char* buf = (char*)malloc(cap);
    if (!buf) return false;
    size_t pos = 0;

    AppendFmt(buf, &pos, cap, "XESHEETS 1 %d %d\n", wb->tabCount, wb->activeTab);

    for (int ni = 0; ni < wb->nameCount; ni++) {
        if (wb->names[ni].active) {
            AppendFmt(buf, &pos, cap, "NAME %d %d %d %d %d %s\n",
                      wb->names[ni].tabIdx,
                      wb->names[ni].range.startCol, wb->names[ni].range.startRow,
                      wb->names[ni].range.endCol, wb->names[ni].range.endRow,
                      wb->names[ni].name);
        }
    }

    for (int t = 0; t < wb->tabCount; t++) {
        SheetTab* tab = &wb->tabs[t];
        AppendFmt(buf, &pos, cap, "TAB %d %d %d %s\n", t, tab->freezeRow, tab->freezeCol, tab->name);
        if (tab->tabColor != 0) AppendFmt(buf, &pos, cap, "TABCOLOR %X\n", (unsigned)tab->tabColor);
        if (tab->hideGridlines) AppendFmt(buf, &pos, cap, "NOGRID 1\n");

        for (int c = 0; c < SHEET_MAX_COLS; c++) {
            if (tab->colWidths[c] != SHEET_DEFAULT_COL_W) {
                AppendFmt(buf, &pos, cap, "COLW %d %d\n", c, (int)tab->colWidths[c]);
            }
        }
        for (int r = 0; r < SHEET_MAX_ROWS; r++) {
            if (tab->rowHeights[r] != SHEET_DEFAULT_ROW_H) {
                AppendFmt(buf, &pos, cap, "ROWH %d %d\n", r, (int)tab->rowHeights[r]);
            }
        }
        for (int m = 0; m < tab->mergeCount; m++) {
            if (tab->merges[m].active) {
                AppendFmt(buf, &pos, cap, "MERGE %d %d %d %d\n",
                          tab->merges[m].startCol, tab->merges[m].startRow,
                          tab->merges[m].endCol, tab->merges[m].endRow);
            }
        }
        for (int v = 0; v < tab->valRuleCount; v++) {
            if (tab->valRules[v].active) {
                AppendFmt(buf, &pos, cap, "VAL %d %d %d %d ",
                          tab->valRules[v].range.startCol, tab->valRules[v].range.startRow,
                          tab->valRules[v].range.endCol, tab->valRules[v].range.endRow);
                AppendEscaped(buf, &pos, cap, tab->valRules[v].options);
                CsvAppendChar(buf, &pos, cap, '\n');
            }
        }
        if (tab->tiles) {
            for (int bi = 0; bi < tab->tileCap; bi++) {
                SheetTile* tile = tab->tiles[bi];
                if (!tile) continue;
                int baseR = (int)(tile->key >> 16) << SHEET_TILE_SHIFT;
                int baseC = (int)(tile->key & 0xFFFFu) << SHEET_TILE_SHIFT;
                for (int lr = 0; lr < SHEET_TILE_DIM; lr++) {
                    int r = baseR + lr;
                    if (r >= SHEET_MAX_ROWS) break;
                    for (int lc = 0; lc < SHEET_TILE_DIM; lc++) {
                        int c = baseC + lc;
                        if (c >= SHEET_MAX_COLS) break;
                        SheetCell* cell = &tile->cells[lr][lc];
                        const char* raw = SheetCellRaw(cell);
                        if (raw[0] != '\0' || cell->bgColor != 0xFFFFFFFF || cell->textColor != 0xFF000000 ||
                            cell->format != CELL_FMT_ALIGN_LEFT || cell->numFmt != 0 || cell->borders != 0 ||
                            cell->fontSize != 0 || cell->decPlaces != 0) {
                            AppendFmt(buf, &pos, cap, "CELL %d %d %u %u %u %X %X %X ",
                                      r, c, (unsigned)cell->format, (unsigned)cell->numFmt,
                                      (unsigned)cell->borders, (unsigned)cell->bgColor,
                                      (unsigned)cell->textColor, (unsigned)cell->borderColor);
                            AppendEscaped(buf, &pos, cap, raw);
                            CsvAppendChar(buf, &pos, cap, '\n');
                            if (cell->fontSize != 0) {
                                AppendFmt(buf, &pos, cap, "FSZ %d %d %u\n", r, c, (unsigned)cell->fontSize);
                            }
                            if (cell->decPlaces != 0) {
                                AppendFmt(buf, &pos, cap, "DEC %d %d %u\n", r, c, (unsigned)cell->decPlaces);
                            }
                        }
                    }
                }
            }
        }
    }

    bool ok = WriteBufferToFile(path, buf, pos);
    free(buf);
    if (!ok) return false;

    strncpy(wb->filepath, path, sizeof(wb->filepath) - 1);
    wb->filepath[sizeof(wb->filepath) - 1] = '\0';
    wb->isDirty = false;
    return true;
}

bool SheetFSImportXES(SheetWorkbook* wb, const char* filepath) {
    if (!wb || !filepath) return false;
    int fd = _KeOpenFile((char*)filepath, FILE_OPEN_READ_ONLY);
    if (fd < 0) return false;

    char* buf = (char*)malloc(524288);
    if (!buf) {
        _KeCloseFile(fd);
        return false;
    }
    int bytesRead = _KeReadFile(fd, buf, 524287);
    _KeCloseFile(fd);
    if (bytesRead <= 0) {
        free(buf);
        return false;
    }
    buf[bytesRead] = '\0';

    SheetModelInit(wb);
    SheetTab* curTab = &wb->tabs[0];
    int activeTabTarget = 0;

    char* line = buf;
    while (line && *line) {
        char* next = strchr(line, '\n');
        if (next) *next++ = '\0';
        size_t l = strlen(line);
        if (l > 0 && line[l - 1] == '\r') line[l - 1] = '\0';

        if (strncmp(line, "XESHEETS ", 9) == 0) {
            int ver = 0, tc = 1, act = 0;
            sscanf(line + 9, "%d %d %d", &ver, &tc, &act);
            activeTabTarget = act;
        } else if (strncmp(line, "NAME ", 5) == 0) {
            int tid = 0, sc = 0, sr = 0, ec = 0, er = 0;
            char nm[32] = {0};
            if (sscanf(line + 5, "%d %d %d %d %d %31s", &tid, &sc, &sr, &ec, &er, nm) == 6) {
                SheetRange nr = {sc, sr, ec, er};
                SheetModelDefineName(wb, nm, tid, &nr);
            }
        } else if (strncmp(line, "TAB ", 4) == 0) {
            int idx = 0, fr = 0, fc = 0;
            char tname[SHEET_TAB_NAME_LEN] = {0};
            if (sscanf(line + 4, "%d %d %d %31[^\n]", &idx, &fr, &fc, tname) >= 3) {
                if (idx == 0) {
                    SheetModelRenameTab(wb, 0, tname[0] ? tname : "Sheet1");
                } else if (idx < SHEET_MAX_TABS) {
                    SheetModelAddTab(wb, tname[0] ? tname : NULL);
                }
                if (idx >= 0 && idx < wb->tabCount) {
                    curTab = &wb->tabs[idx];
                    curTab->freezeRow = fr;
                    curTab->freezeCol = fc;
                }
            }
        } else if (strncmp(line, "TABCOLOR ", 9) == 0) {
            unsigned tc = 0;
            if (sscanf(line + 9, "%X", &tc) == 1) curTab->tabColor = (uint32_t)tc;
        } else if (strncmp(line, "NOGRID ", 7) == 0) {
            curTab->hideGridlines = true;
        } else if (strncmp(line, "COLW ", 5) == 0) {
            int c = 0, w = SHEET_DEFAULT_COL_W;
            if (sscanf(line + 5, "%d %d", &c, &w) == 2 && c >= 0 && c < SHEET_MAX_COLS) {
                curTab->colWidths[c] = (int16_t)w;
            }
        } else if (strncmp(line, "ROWH ", 5) == 0) {
            int r = 0, h = SHEET_DEFAULT_ROW_H;
            if (sscanf(line + 5, "%d %d", &r, &h) == 2 && r >= 0 && r < SHEET_MAX_ROWS) {
                curTab->rowHeights[r] = (int16_t)h;
            }
        } else if (strncmp(line, "MERGE ", 6) == 0) {
            int sc = 0, sr = 0, ec = 0, er = 0;
            if (sscanf(line + 6, "%d %d %d %d", &sc, &sr, &ec, &er) == 4 && curTab->mergeCount < 32) {
                int mid = curTab->mergeCount++;
                curTab->merges[mid].startCol = sc;
                curTab->merges[mid].startRow = sr;
                curTab->merges[mid].endCol = ec;
                curTab->merges[mid].endRow = er;
                curTab->merges[mid].active = true;
                for (int r = sr; r <= er; r++) {
                    for (int c = sc; c <= ec; c++) {
                        SheetCell* mc = SheetTabGetOrCreateCell(curTab, r, c);
                        if (mc) mc->mergeId = (int16_t)mid;
                    }
                }
            }
        } else if (strncmp(line, "CELL ", 5) == 0) {
            int r = 0, c = 0;
            unsigned fmt = 0, nf = 0, brd = 0, bg = 0xFFFFFFFF, fg = 0xFF000000, bc = 0xFF5F6368;
            int consumed = 0;
            if (sscanf(line + 5, "%d %d %u %u %u %X %X %X %n",
                       &r, &c, &fmt, &nf, &brd, &bg, &fg, &bc, &consumed) >= 8 && consumed > 0) {
                SheetCell* cell = SheetTabGetOrCreateCell(curTab, r, c);
                if (cell) {
                    char unesc[SHEET_CELL_TEXT_LEN];
                    UnescapeField(line + 5 + consumed, unesc, sizeof(unesc));
                    SheetStrSet(&cell->raw, unesc);
                    cell->format = (uint16_t)fmt;
                    cell->numFmt = (uint8_t)nf;
                    cell->borders = (uint8_t)brd;
                    cell->bgColor = (uint32_t)bg;
                    cell->textColor = (uint32_t)fg;
                    cell->borderColor = (uint32_t)bc;
                }
            }
        } else if (strncmp(line, "FSZ ", 4) == 0) {
            int r = 0, c = 0;
            unsigned fsz = 0;
            if (sscanf(line + 4, "%d %d %u", &r, &c, &fsz) == 3) {
                SheetCell* cell = SheetTabGetCell(curTab, r, c);
                if (cell) cell->fontSize = (uint8_t)fsz;
            }
        } else if (strncmp(line, "DEC ", 4) == 0) {
            int r = 0, c = 0;
            unsigned dp = 0;
            if (sscanf(line + 4, "%d %d %u", &r, &c, &dp) == 3) {
                SheetCell* cell = SheetTabGetCell(curTab, r, c);
                if (cell) cell->decPlaces = (uint8_t)dp;
            }
        } else if (strncmp(line, "VAL ", 4) == 0) {
            int sc = 0, sr = 0, ec = 0, er = 0, cons = 0;
            if (sscanf(line + 4, "%d %d %d %d %n", &sc, &sr, &ec, &er, &cons) >= 4 && cons > 0 && curTab->valRuleCount < 16) {
                SheetValRule* vr = &curTab->valRules[curTab->valRuleCount++];
                vr->range.startCol = sc; vr->range.startRow = sr;
                vr->range.endCol = ec;   vr->range.endRow = er;
                UnescapeField(line + 4 + cons, vr->options, sizeof(vr->options));
                vr->active = true;
            }
        }
        line = next;
    }

    free(buf);
    for (int t = 0; t < wb->tabCount; t++) {
        SheetModelRecomputeTabMeta(&wb->tabs[t]);
        SheetEvaluateAll(&wb->tabs[t]);
    }
    if (activeTabTarget >= 0 && activeTabTarget < wb->tabCount) {
        wb->activeTab = activeTabTarget;
    }
    strncpy(wb->filepath, filepath, sizeof(wb->filepath) - 1);
    wb->filepath[sizeof(wb->filepath) - 1] = '\0';
    wb->isDirty = false;
    return true;
}

bool SheetFSSaveWorkbook(SheetWorkbook* wb, const char* filepath) {
    const char* path = (filepath && filepath[0]) ? filepath :
                       (wb && wb->filepath[0] ? wb->filepath : "/sheet/SHEET1.CSV");
    if (EndsWithCI(path, ".xes")) {
        return SheetFSExportXES(wb, path);
    }
    return SheetFSExportCSV(wb, path);
}

bool SheetFSLoadWorkbook(SheetWorkbook* wb, const char* filepath) {
    if (!filepath || !filepath[0]) return false;
    if (EndsWithCI(filepath, ".xes")) {
        return SheetFSImportXES(wb, filepath);
    }
    return SheetFSImportCSV(wb, filepath);
}

bool SheetFSExportHTML(SheetWorkbook* wb, const char* filepath) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return false;
    EnsureSheetDir();
    const char* path = (filepath && filepath[0]) ? filepath : "/sheet/REPORT.HTML";

    size_t cap = 262144;
    char* buf = (char*)malloc(cap);
    if (!buf) return false;
    size_t pos = 0;

    AppendFmt(buf, &pos, cap, "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>%s</title>"
              "<style>table{border-collapse:collapse;font-family:sans-serif;font-size:13px}"
              "td{border:1px solid #dadce0;padding:4px 8px}</style></head><body><h3>%s</h3><table>",
              tab->name, tab->name);
    int maxR = tab->maxUsedRow >= 0 ? tab->maxUsedRow : 0;
    int maxC = tab->maxUsedCol >= 0 ? tab->maxUsedCol : 0;
    for (int r = 0; r <= maxR; r++) {
        AppendFmt(buf, &pos, cap, "<tr>");
        for (int c = 0; c <= maxC; c++) {
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            const char* disp = cell ? SheetCellDisp(cell) : "";
            const char* boldStyle = (cell && (cell->format & CELL_FMT_BOLD)) ? "font-weight:bold;" : "";
            const char* alignStyle = (cell && (cell->format & CELL_FMT_ALIGN_CENTER)) ? "text-align:center;" :
                                     ((cell && ((cell->format & CELL_FMT_ALIGN_RIGHT) || cell->type == CELL_TYPE_NUMBER)) ? "text-align:right;" : "");
            AppendFmt(buf, &pos, cap, "<td style=\"%s%s\">%s</td>", boldStyle, alignStyle, disp);
        }
        AppendFmt(buf, &pos, cap, "</tr>\n");
    }
    AppendFmt(buf, &pos, cap, "</table></body></html>\n");
    bool ok = WriteBufferToFile(path, buf, pos);
    free(buf);
    return ok;
}

bool SheetFSExportMarkdown(SheetWorkbook* wb, const char* filepath) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return false;
    EnsureSheetDir();
    const char* path = (filepath && filepath[0]) ? filepath : "/sheet/REPORT.MD";

    size_t cap = 131072;
    char* buf = (char*)malloc(cap);
    if (!buf) return false;
    size_t pos = 0;

    int maxR = tab->maxUsedRow >= 0 ? tab->maxUsedRow : 0;
    int maxC = tab->maxUsedCol >= 0 ? tab->maxUsedCol : 0;
    for (int r = 0; r <= maxR; r++) {
        AppendFmt(buf, &pos, cap, "|");
        for (int c = 0; c <= maxC; c++) {
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            const char* disp = cell ? SheetCellDisp(cell) : "";
            AppendFmt(buf, &pos, cap, " %s |", disp[0] ? disp : " ");
        }
        AppendFmt(buf, &pos, cap, "\n");
        if (r == 0) {
            AppendFmt(buf, &pos, cap, "|");
            for (int c = 0; c <= maxC; c++) AppendFmt(buf, &pos, cap, " --- |");
            AppendFmt(buf, &pos, cap, "\n");
        }
    }
    bool ok = WriteBufferToFile(path, buf, pos);
    free(buf);
    return ok;
}

static void AppendPdfEscaped(char* buf, size_t* pos, size_t cap, const char* s) {
    if (!s) return;
    for (int i = 0; s[i] && *pos + 4 < cap; i++) {
        char ch = s[i];
        if (ch == '(' || ch == ')' || ch == '\\') {
            buf[(*pos)++] = '\\';
            buf[(*pos)++] = ch;
        } else if ((unsigned char)ch >= 32 && (unsigned char)ch <= 126) {
            buf[(*pos)++] = ch;
        }
    }
    buf[*pos] = '\0';
}

static void AppendPdfColorRGB(char* buf, size_t* pos, size_t cap, uint32_t argb, const char* op) {
    double r = ((argb >> 16) & 0xFF) / 255.0;
    double g = ((argb >> 8) & 0xFF) / 255.0;
    double b = (argb & 0xFF) / 255.0;
    AppendFmt(buf, pos, cap, "%.3f %.3f %.3f %s\n", r, g, b, op);
}

struct PdfTabLayout {
    int maxC;
    double scale;
    double colW[64];
};

struct PdfPageSpec {
    int tabIdx;
    int startRow;
    int endRow;
};

bool SheetFSExportPDF(SheetWorkbook* wb, const char* filepath) {
    if (!wb || wb->tabCount <= 0) return false;
    EnsureSheetDir();
    const char* path = (filepath && filepath[0]) ? filepath : "/sheet/REPORT.PDF";

    const double pageW = 842.0, pageH = 595.0;
    const double margin = 36.0;
    const double usableW = pageW - 2.0 * margin;
    const double headerH = 26.0, footerH = 18.0;
    const double usableH = pageH - 2.0 * margin - headerH - footerH;

    /* Export all non-empty tabs; if all tabs are empty, export the active tab */
    bool anyNonEmpty = false;
    for (int t = 0; t < wb->tabCount; t++) {
        if (wb->tabs[t].maxUsedRow >= 0 || wb->tabs[t].maxUsedCol >= 0) {
            anyNonEmpty = true;
            break;
        }
    }

    PdfTabLayout* layouts = (PdfTabLayout*)calloc((size_t)wb->tabCount, sizeof(PdfTabLayout));
    const int maxPages = 256;
    PdfPageSpec* pages = (PdfPageSpec*)malloc((size_t)maxPages * sizeof(PdfPageSpec));
    if (!layouts || !pages) {
        free(layouts);
        free(pages);
        return false;
    }

    int pageCount = 0;
    for (int t = 0; t < wb->tabCount && pageCount < maxPages; t++) {
        SheetTab* tab = &wb->tabs[t];
        bool hasData = (tab->maxUsedRow >= 0 || tab->maxUsedCol >= 0);
        if (anyNonEmpty && !hasData) continue;
        if (!anyNonEmpty && t != wb->activeTab) continue;

        int maxR = tab->maxUsedRow >= 0 ? tab->maxUsedRow : 0;
        int maxC = tab->maxUsedCol >= 0 ? tab->maxUsedCol : 0;
        if (maxC >= 64) maxC = 63;

        double totalW = 0.0;
        for (int c = 0; c <= maxC; c++) {
            double w = (double)tab->colWidths[c] * 0.75;
            if (w < 24.0) w = 24.0;
            layouts[t].colW[c] = w;
            totalW += w;
        }
        double scale = (totalW > usableW && totalW > 0.0) ? (usableW / totalW) : 1.0;
        for (int c = 0; c <= maxC; c++) layouts[t].colW[c] *= scale;
        layouts[t].maxC = maxC;
        layouts[t].scale = scale;

        int tabStartPages = pageCount;
        int rCursor = 0;
        while (rCursor <= maxR && pageCount < maxPages) {
            double accH = 0.0;
            int endR = rCursor;
            while (endR <= maxR) {
                double rh = (double)tab->rowHeights[endR] * 0.75 * scale;
                if (rh < 14.0) rh = 14.0;
                if (endR > rCursor && accH + rh > usableH) break;
                accH += rh;
                endR++;
            }
            pages[pageCount].tabIdx = t;
            pages[pageCount].startRow = rCursor;
            pages[pageCount].endRow = endR - 1;
            pageCount++;
            rCursor = endR;
        }
        if (pageCount == tabStartPages && pageCount < maxPages) {
            pages[pageCount].tabIdx = t;
            pages[pageCount].startRow = 0;
            pages[pageCount].endRow = 0;
            pageCount++;
        }
    }

    if (pageCount == 0) {
        free(layouts);
        free(pages);
        return false;
    }

    int totalObjs = 4 + pageCount * 2;
    size_t* offsets = (size_t*)calloc((size_t)(totalObjs + 1), sizeof(size_t));
    size_t pdfCap = (size_t)(1048576 + pageCount * 16384);
    char* pdf = (char*)malloc(pdfCap);
    size_t streamCap = 262144;
    char* st = (char*)malloc(streamCap);
    if (!offsets || !pdf || !st) {
        free(layouts);
        free(pages);
        free(offsets);
        free(pdf);
        free(st);
        return false;
    }
    size_t pdfPos = 0;

    AppendFmt(pdf, &pdfPos, pdfCap, "%%PDF-1.4\n");

    /* 1: Catalog, 2: Pages, 3: Helvetica, 4: Helvetica-Bold */
    offsets[1] = pdfPos;
    AppendFmt(pdf, &pdfPos, pdfCap, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");

    offsets[2] = pdfPos;
    AppendFmt(pdf, &pdfPos, pdfCap, "2 0 obj\n<< /Type /Pages /Kids [");
    for (int p = 0; p < pageCount; p++) AppendFmt(pdf, &pdfPos, pdfCap, "%d 0 R ", 5 + p * 2);
    AppendFmt(pdf, &pdfPos, pdfCap, "] /Count %d >>\nendobj\n", pageCount);

    offsets[3] = pdfPos;
    AppendFmt(pdf, &pdfPos, pdfCap, "3 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n");

    offsets[4] = pdfPos;
    AppendFmt(pdf, &pdfPos, pdfCap, "4 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>\nendobj\n");

    for (int p = 0; p < pageCount; p++) {
        SheetTab* tab = &wb->tabs[pages[p].tabIdx];
        int maxC = layouts[pages[p].tabIdx].maxC;
        double scale = layouts[pages[p].tabIdx].scale;
        double* colW = layouts[pages[p].tabIdx].colW;

        size_t sp = 0;
        st[0] = '\0';

        /* Header title */
        AppendFmt(st, &sp, streamCap, "BT /F2 13 Tf 0.063 0.486 0.255 rg %.2f %.2f Td (",
                  margin, pageH - margin - 14.0);
        AppendPdfEscaped(st, &sp, streamCap, tab->name);
        AppendFmt(st, &sp, streamCap, ") Tj ET\n");

        double curYTop = margin + headerH;
        for (int r = pages[p].startRow; r <= pages[p].endRow; r++) {
            double rh = (double)tab->rowHeights[r] * 0.75 * scale;
            if (rh < 14.0) rh = 14.0;
            double yBot = pageH - curYTop - rh;
            double curX = margin;

            for (int c = 0; c <= maxC; c++) {
                double cw = colW[c];
                SheetCell* cell = SheetTabGetCell(tab, r, c);

                if (cell && cell->bgColor != 0xFFFFFFFF) {
                    AppendPdfColorRGB(st, &sp, streamCap, cell->bgColor, "rg");
                    AppendFmt(st, &sp, streamCap, "%.2f %.2f %.2f %.2f re f\n", curX, yBot, cw, rh);
                }
                if (!tab->hideGridlines || (cell && cell->borders != 0)) {
                    uint32_t bcol = (cell && cell->borders != 0 && cell->borderColor) ? cell->borderColor : 0xFFDADCE0;
                    AppendPdfColorRGB(st, &sp, streamCap, bcol, "RG");
                    AppendFmt(st, &sp, streamCap, "%.2f w %.2f %.2f %.2f %.2f re S\n",
                              (cell && cell->borders != 0) ? 0.9 : 0.4, curX, yBot, cw, rh);
                }
                if (cell && SheetCellDisp(cell)[0] != '\0' && cell->type != CELL_TYPE_SPARKLINE) {
                    const char* disp = SheetCellDisp(cell);
                    double fsz = (cell->fontSize >= 9 && cell->fontSize <= 24) ? (double)cell->fontSize * 0.75 * scale : 9.5 * scale;
                    if (fsz < 6.0) fsz = 6.0;
                    bool isBold = (cell->format & CELL_FMT_BOLD) != 0;
                    bool isRight = (cell->format & CELL_FMT_ALIGN_RIGHT) || (cell->type == CELL_TYPE_NUMBER && !(cell->format & CELL_FMT_ALIGN_CENTER));
                    bool isCenter = (cell->format & CELL_FMT_ALIGN_CENTER) != 0;
                    double estW = (double)strlen(disp) * fsz * 0.52;
                    double tx = curX + 3.0;
                    if (isRight) {
                        tx = curX + cw - 3.0 - estW;
                        if (tx < curX + 2.0) tx = curX + 2.0;
                    } else if (isCenter) {
                        tx = curX + (cw - estW) * 0.5;
                        if (tx < curX + 2.0) tx = curX + 2.0;
                    }
                    double ty = yBot + (rh - fsz) * 0.5 + 1.5;
                    uint32_t fg = (cell->error != CELL_ERR_NONE) ? 0xFFD93025 : cell->textColor;
                    AppendFmt(st, &sp, streamCap, "BT /%s %.2f Tf ", isBold ? "F2" : "F1", fsz);
                    AppendPdfColorRGB(st, &sp, streamCap, fg, "rg");
                    AppendFmt(st, &sp, streamCap, "%.2f %.2f Td (", tx, ty);
                    AppendPdfEscaped(st, &sp, streamCap, disp);
                    AppendFmt(st, &sp, streamCap, ") Tj ET\n");
                }
                curX += cw;
            }
            curYTop += rh;
        }

        /* Footer */
        AppendFmt(st, &sp, streamCap, "BT /F1 9 Tf 0.40 0.42 0.45 rg %.2f %.2f Td (Page %d of %d) Tj ET\n",
                  pageW - margin - 60.0, margin * 0.55, p + 1, pageCount);

        int pageObj = 5 + p * 2;
        int contObj = 6 + p * 2;

        offsets[pageObj] = pdfPos;
        AppendFmt(pdf, &pdfPos, pdfCap,
                  "%d 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %.0f %.0f] "
                  "/Resources << /Font << /F1 3 0 R /F2 4 0 R >> >> /Contents %d 0 R >>\nendobj\n",
                  pageObj, pageW, pageH, contObj);

        offsets[contObj] = pdfPos;
        AppendFmt(pdf, &pdfPos, pdfCap, "%d 0 obj\n<< /Length %u >>\nstream\n", contObj, (unsigned)sp);
        if (pdfPos + sp + 32 < pdfCap) {
            memcpy(pdf + pdfPos, st, sp);
            pdfPos += sp;
        }
        AppendFmt(pdf, &pdfPos, pdfCap, "\nendstream\nendobj\n");
    }
    free(st);
    free(layouts);
    free(pages);

    size_t xrefOff = pdfPos;
    AppendFmt(pdf, &pdfPos, pdfCap, "xref\n0 %d\n0000000000 65535 f \n", totalObjs + 1);
    for (int i = 1; i <= totalObjs; i++) {
        AppendFmt(pdf, &pdfPos, pdfCap, "%010u 00000 n \n", (unsigned)offsets[i]);
    }
    AppendFmt(pdf, &pdfPos, pdfCap, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%u\n%%%%EOF\n",
              totalObjs + 1, (unsigned)xrefOff);

    bool ok = WriteBufferToFile(path, pdf, pdfPos);
    free(offsets);
    free(pdf);
    return ok;
}
