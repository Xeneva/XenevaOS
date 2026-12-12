/**
 * @file sheet_eval.cpp
 * @brief Typed recursive-descent formula engine, cross-sheet refs, and number formatter for XESheets
 */

#include "sheet_eval.h"
#include "sheet_model.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <math.h>
#include <time.h>

static inline int IsAlnum(int c) {
    return isalpha(c) || isdigit(c);
}

static int StrCaseCmpN(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb) return ca - cb;
        if (ca == 0) return 0;
    }
    return 0;
}

static int StrCaseCmp(const char* a, const char* b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* -------------------------------------------------------------
 * Coordinate & Range Parsing (A..ZZ, 1..1024, optional $)
 * ------------------------------------------------------------- */

void SheetCoordToString(int col, int row, char* buf, int maxLen) {
    if (!buf || maxLen < 4) return;
    if (col < 0) col = 0;
    if (col >= SHEET_MAX_COLS) col = SHEET_MAX_COLS - 1;
    if (row < 0) row = 0;
    if (row >= SHEET_MAX_ROWS) row = SHEET_MAX_ROWS - 1;
    if (col < 26) {
        snprintf(buf, maxLen, "%c%d", (char)('A' + col), row + 1);
    } else {
        int c2 = col - 26;
        snprintf(buf, maxLen, "%c%c%d", (char)('A' + (c2 / 26)), (char)('A' + (c2 % 26)), row + 1);
    }
}

int SheetParseCellRef(const char* str, int* outCol, int* outRow) {
    if (!str) return 0;
    int idx = 0;
    if (str[idx] == '$') idx++;
    if (!isalpha((unsigned char)str[idx])) return 0;
    int col = toupper((unsigned char)str[idx]) - 'A';
    idx++;

    if (isalpha((unsigned char)str[idx])) {
        int c2 = toupper((unsigned char)str[idx]) - 'A';
        col = 26 + col * 26 + c2;
        idx++;
    }
    if (col < 0 || col >= SHEET_MAX_COLS) return 0;

    if (str[idx] == '$') idx++;
    if (!isdigit((unsigned char)str[idx])) return 0;

    int rowNum = 0;
    while (isdigit((unsigned char)str[idx])) {
        rowNum = rowNum * 10 + (str[idx] - '0');
        idx++;
    }
    if (rowNum < 1 || rowNum > SHEET_MAX_ROWS) return 0;

    if (outCol) *outCol = col;
    if (outRow) *outRow = rowNum - 1;
    return idx;
}

int SheetParseRange(const char* str, SheetRange* outRange) {
    if (!str) return 0;
    int col1 = 0, row1 = 0;
    int len1 = SheetParseCellRef(str, &col1, &row1);
    if (len1 == 0) return 0;

    if (str[len1] != ':') return 0;

    int col2 = 0, row2 = 0;
    int len2 = SheetParseCellRef(str + len1 + 1, &col2, &row2);
    if (len2 == 0) return 0;

    if (outRange) {
        outRange->startCol = (col1 <= col2) ? col1 : col2;
        outRange->endCol   = (col1 <= col2) ? col2 : col1;
        outRange->startRow = (row1 <= row2) ? row1 : row2;
        outRange->endRow   = (row1 <= row2) ? row2 : row1;
    }
    return len1 + 1 + len2;
}

/* -------------------------------------------------------------
 * Number & Display Formatting
 * ------------------------------------------------------------- */

static void FormatWithCommas(double val, int decimals, const char* prefix, char* buf, int maxLen) {
    bool neg = val < 0.0;
    double absVal = fabs(val);
    char numStr[64];
    if (decimals == 0) {
        snprintf(numStr, sizeof(numStr), "%lld", (long long)llround(absVal));
    } else {
        snprintf(numStr, sizeof(numStr), "%.2f", absVal);
    }

    const char* dot = strchr(numStr, '.');
    int intLen = dot ? (int)(dot - numStr) : (int)strlen(numStr);

    char out[96];
    int o = 0;
    if (neg && o < 90) out[o++] = '-';
    if (prefix) {
        for (int i = 0; prefix[i] && o < 90; i++) out[o++] = prefix[i];
    }
    for (int i = 0; i < intLen && o < 90; i++) {
        if (i > 0 && ((intLen - i) % 3) == 0) {
            out[o++] = ',';
        }
        out[o++] = numStr[i];
    }
    if (dot) {
        for (int i = 0; dot[i] && o < 94; i++) out[o++] = dot[i];
    }
    out[o] = '\0';
    strncpy(buf, out, (size_t)(maxLen - 1));
    buf[maxLen - 1] = '\0';
}

/* Excel serial day (1900 epoch, day 25569 = 1970-01-01) -> YYYY-MM-DD */
static void SerialDaysToYMD(int serial, int* outY, int* outM, int* outD) {
    time_t ts = (time_t)(serial - 25569) * 86400;
    struct tm* tmVal = gmtime(&ts);
    if (tmVal) {
        *outY = tmVal->tm_year + 1900;
        *outM = tmVal->tm_mon + 1;
        *outD = tmVal->tm_mday;
    } else {
        *outY = 1970;
        *outM = 1;
        *outD = 1;
    }
}

void SheetFormatNumber(double val, char* buf, int maxLen) {
    if (!buf || maxLen <= 0) return;
    if (isnan(val)) {
        snprintf(buf, maxLen, "#VALUE!");
        return;
    }
    if (isinf(val)) {
        snprintf(buf, maxLen, (val > 0) ? "#DIV/0!" : "-#DIV/0!");
        return;
    }

    double intPart = 0.0;
    if (fabs(modf(val, &intPart)) < 1e-9 && fabs(val) < 1e14) {
        snprintf(buf, maxLen, "%lld", (long long)val);
    } else {
        snprintf(buf, maxLen, "%.4g", val);
    }
}

static void FormatFixedDec(double val, int d, const char* suffix, char* buf, int maxLen) {
    static const char* kFmts[7] = { "%.0f", "%.1f", "%.2f", "%.3f", "%.4f", "%.5f", "%.6f" };
    if (d < 0) d = 0;
    if (d > 6) d = 6;
    char tmp[64];
    snprintf(tmp, sizeof(tmp), kFmts[d], val);
    if (suffix && suffix[0]) {
        snprintf(buf, maxLen, "%s%s", tmp, suffix);
    } else {
        strncpy(buf, tmp, (size_t)(maxLen - 1));
        buf[maxLen - 1] = '\0';
    }
}

void SheetFormatCellValueEx(double val, uint8_t numFmt, uint8_t decPlaces, char* buf, int maxLen) {
    if (!buf || maxLen <= 0) return;
    if (isnan(val) || isinf(val)) {
        SheetFormatNumber(val, buf, maxLen);
        return;
    }

    int dp = (decPlaces > 0 && decPlaces <= 7) ? (int)(decPlaces - 1) : -1;

    switch (numFmt) {
    case NUM_FMT_DECIMAL2: {
        int d = (dp >= 0) ? dp : 2;
        FormatFixedDec(val, d, NULL, buf, maxLen);
        break;
    }
    case NUM_FMT_THOUSANDS: {
        int d = (dp >= 0) ? dp : 0;
        FormatWithCommas(val, d, NULL, buf, maxLen);
        break;
    }
    case NUM_FMT_COMMA_DEC: {
        int d = (dp >= 0) ? dp : 2;
        FormatWithCommas(val, d, NULL, buf, maxLen);
        break;
    }
    case NUM_FMT_ACCOUNTING: {
        int d = (dp >= 0) ? dp : 2;
        if (val < -1e-12) {
            char inner[96];
            FormatWithCommas(-val, d, NULL, inner, sizeof(inner));
            snprintf(buf, maxLen, "(%s)", inner);
        } else {
            FormatWithCommas(val, d, NULL, buf, maxLen);
        }
        break;
    }
    case NUM_FMT_PERCENT: {
        int d = (dp >= 0) ? dp : 1;
        FormatFixedDec(val * 100.0, d, "%", buf, maxLen);
        break;
    }
    case NUM_FMT_CURRENCY_INR: {
        int d = (dp >= 0) ? dp : 2;
        if (val < -1e-12) {
            char inner[96];
            FormatWithCommas(-val, d, "Rs ", inner, sizeof(inner));
            snprintf(buf, maxLen, "(%s)", inner);
        } else {
            FormatWithCommas(val, d, "Rs ", buf, maxLen);
        }
        break;
    }
    case NUM_FMT_CURRENCY_USD: {
        int d = (dp >= 0) ? dp : 2;
        if (val < -1e-12) {
            char inner[96];
            FormatWithCommas(-val, d, "$", inner, sizeof(inner));
            snprintf(buf, maxLen, "(%s)", inner);
        } else {
            FormatWithCommas(val, d, "$", buf, maxLen);
        }
        break;
    }
    case NUM_FMT_DATE_ISO: {
        int y, m, d;
        SerialDaysToYMD((int)val, &y, &m, &d);
        snprintf(buf, maxLen, "%04d-%02d-%02d", y, m, d);
        break;
    }
    case NUM_FMT_SCIENTIFIC: {
        static const char* kSci[7] = { "%.0e", "%.1e", "%.2e", "%.3e", "%.4e", "%.5e", "%.6e" };
        int d = (dp >= 0) ? dp : 2;
        if (d > 6) d = 6;
        snprintf(buf, maxLen, kSci[d], val);
        break;
    }
    case NUM_FMT_GENERAL:
    default:
        if (dp >= 0) {
            FormatFixedDec(val, dp, NULL, buf, maxLen);
        } else {
            SheetFormatNumber(val, buf, maxLen);
        }
        break;
    }
}

void SheetFormatCellValue(double val, uint8_t numFmt, char* buf, int maxLen) {
    SheetFormatCellValueEx(val, numFmt, 0, buf, maxLen);
}

/* -------------------------------------------------------------
 * Evaluation State (2-bit per cell across active workbook)
 * ------------------------------------------------------------- */

static uint8_t s_evalState[SHEET_MAX_ROWS][(SHEET_MAX_COLS + 3) / 4];
static SheetWorkbook* s_activeWorkbook = NULL;
static SheetTab* s_evalStateTab = NULL;

static inline uint8_t GetEvalState(SheetTab* tab, int r, int c) {
    if (tab != s_evalStateTab) return 0;
    return (s_evalState[r][c >> 2] >> ((c & 3) * 2)) & 3u;
}

static inline void SetEvalState(SheetTab* tab, int r, int c, uint8_t st) {
    if (tab != s_evalStateTab) return;
    int shift = (c & 3) * 2;
    s_evalState[r][c >> 2] = (uint8_t)((s_evalState[r][c >> 2] & ~(3u << shift)) | ((st & 3u) << shift));
}

/* -------------------------------------------------------------
 * Typed Value Variant & Recursive-Descent Parser
 * ------------------------------------------------------------- */

typedef struct {
    uint8_t type; /* CELL_TYPE_EMPTY, NUMBER, TEXT, BOOL */
    uint8_t err;
    double num;
    char str[128];
} Val;

typedef struct {
    bool isRange;
    SheetTab* rangeTab;
    SheetRange range;
    Val val;
} FuncArg;

typedef struct {
    const char* src;
    int pos;
    SheetWorkbook* wb;
    SheetTab* tab;
    int curRow;
    int curCol;
    uint8_t err;
} EvalCtx;

static inline Val MakeEmpty(void) {
    Val v;
    v.type = CELL_TYPE_EMPTY;
    v.err = CELL_ERR_NONE;
    v.num = 0.0;
    v.str[0] = '\0';
    return v;
}

static inline Val MakeNum(double n) {
    Val v;
    v.type = CELL_TYPE_NUMBER;
    v.err = CELL_ERR_NONE;
    v.num = n;
    SheetFormatNumber(n, v.str, sizeof(v.str));
    return v;
}

static inline Val MakeBool(bool b) {
    Val v;
    v.type = CELL_TYPE_BOOL;
    v.err = CELL_ERR_NONE;
    v.num = b ? 1.0 : 0.0;
    snprintf(v.str, sizeof(v.str), b ? "TRUE" : "FALSE");
    return v;
}

static inline Val MakeStr(const char* s) {
    Val v;
    v.type = CELL_TYPE_TEXT;
    v.err = CELL_ERR_NONE;
    v.num = 0.0;
    if (s) {
        strncpy(v.str, s, sizeof(v.str) - 1);
        v.str[sizeof(v.str) - 1] = '\0';
    } else {
        v.str[0] = '\0';
    }
    return v;
}

static inline Val MakeErr(uint8_t e) {
    Val v = MakeEmpty();
    v.err = e;
    return v;
}

static double ValToNum(const Val* v, uint8_t* err) {
    if (v->err != CELL_ERR_NONE) {
        if (*err == CELL_ERR_NONE) *err = v->err;
        return 0.0;
    }
    if (v->type == CELL_TYPE_NUMBER || v->type == CELL_TYPE_BOOL || v->type == CELL_TYPE_EMPTY) {
        return v->num;
    }
    char* endp = NULL;
    double d = strtod(v->str, &endp);
    if (endp != v->str && *endp == '\0') return d;
    if (*err == CELL_ERR_NONE) *err = CELL_ERR_VALUE;
    return 0.0;
}

static void ValToStr(const Val* v, char* buf, int maxLen) {
    if (!v || !buf || maxLen <= 0) return;
    if (v->type == CELL_TYPE_EMPTY) {
        buf[0] = '\0';
    } else if (v->type == CELL_TYPE_NUMBER) {
        SheetFormatNumber(v->num, buf, maxLen);
    } else {
        strncpy(buf, v->str, (size_t)(maxLen - 1));
        buf[maxLen - 1] = '\0';
    }
}

static void SkipWhitespace(EvalCtx* ctx) {
    while (ctx->src[ctx->pos] == ' ' || ctx->src[ctx->pos] == '\t' ||
           ctx->src[ctx->pos] == '\r' || ctx->src[ctx->pos] == '\n') {
        ctx->pos++;
    }
}

static Val ParseComparison(EvalCtx* ctx);

static void SkipArgExpr(EvalCtx* ctx) {
    int depth = 0;
    bool inQuotes = false;
    while (ctx->src[ctx->pos] != '\0') {
        char ch = ctx->src[ctx->pos];
        if (ch == '"') {
            inQuotes = !inQuotes;
        } else if (!inQuotes) {
            if (ch == '(') depth++;
            else if (ch == ')') {
                if (depth == 0) break;
                depth--;
            } else if (ch == ',' && depth == 0) {
                break;
            }
        }
        ctx->pos++;
    }
}

static SheetTab* FindTabByName(SheetWorkbook* wb, const char* name) {
    if (!wb || !name) return NULL;
    for (int i = 0; i < wb->tabCount; i++) {
        if (StrCaseCmp(wb->tabs[i].name, name) == 0) {
            return &wb->tabs[i];
        }
    }
    return NULL;
}

static Val ResolveCellValue(EvalCtx* ctx, SheetTab* targetTab, int col, int row) {
    if (!targetTab || col < 0 || col >= SHEET_MAX_COLS || row < 0 || row >= SHEET_MAX_ROWS) {
        ctx->err = CELL_ERR_REF;
        return MakeErr(CELL_ERR_REF);
    }

    SheetCell* cell = SheetTabGetCell(targetTab, row, col);
    if (!cell || SheetCellRaw(cell)[0] == '\0') {
        return MakeEmpty();
    }

    uint8_t st = GetEvalState(targetTab, row, col);
    if (st == 1) {
        ctx->err = CELL_ERR_CYCLE;
        return MakeErr(CELL_ERR_CYCLE);
    }
    if (st == 0) {
        SheetEvaluateCell(targetTab, row, col);
    }

    if (cell->error != CELL_ERR_NONE) {
        ctx->err = cell->error;
        return MakeErr(cell->error);
    }

    if (cell->type == CELL_TYPE_TEXT) {
        return MakeStr(SheetCellDisp(cell));
    }
    if (cell->type == CELL_TYPE_BOOL) {
        return MakeBool(cell->computedValue != 0.0);
    }
    if (cell->type == CELL_TYPE_FORMULA) {
        /* If formula evaluated to non-numeric string, return string */
        const char* disp = SheetCellDisp(cell);
        if (disp[0] != '\0' && cell->computedValue == 0.0) {
            char* endp = NULL;
            strtod(disp, &endp);
            if (endp == disp || *endp != '\0') {
                return MakeStr(disp);
            }
        }
        return MakeNum(cell->computedValue);
    }
    return MakeNum(cell->computedValue);
}

/* Try parsing optional sheet prefix: Sheet2! or 'Sheet 2'! */
static SheetTab* TryParseSheetPrefix(EvalCtx* ctx, int* savedPos) {
    *savedPos = ctx->pos;
    SkipWhitespace(ctx);
    char sheetName[SHEET_TAB_NAME_LEN];
    int nLen = 0;

    if (ctx->src[ctx->pos] == '\'') {
        int p = ctx->pos + 1;
        while (ctx->src[p] != '\0' && ctx->src[p] != '\'' && nLen < SHEET_TAB_NAME_LEN - 1) {
            sheetName[nLen++] = ctx->src[p++];
        }
        if (ctx->src[p] == '\'' && ctx->src[p + 1] == '!') {
            sheetName[nLen] = '\0';
            ctx->pos = p + 2;
            return FindTabByName(ctx->wb, sheetName);
        }
    } else {
        int p = ctx->pos;
        while ((IsAlnum((unsigned char)ctx->src[p]) || ctx->src[p] == '_') && nLen < SHEET_TAB_NAME_LEN - 1) {
            sheetName[nLen++] = ctx->src[p++];
        }
        if (nLen > 0 && ctx->src[p] == '!') {
            sheetName[nLen] = '\0';
            ctx->pos = p + 1;
            return FindTabByName(ctx->wb, sheetName);
        }
    }

    ctx->pos = *savedPos;
    return NULL;
}

/* -------------------------------------------------------------
 * Table-Driven Excel Built-in Function Handlers (DRY)
 * ------------------------------------------------------------- */

static bool MatchesCriteria(const Val* cellVal, const Val* critVal) {
    char crit[128];
    ValToStr(critVal, crit, sizeof(crit));

    /* Check operator prefix: >=, <=, <>, !=, >, <, = */
    int op = 0; /* 0=eq, 1=gt, 2=lt, 3=ge, 4=le, 5=ne */
    const char* rhs = crit;
    if (crit[0] == '>' && crit[1] == '=') { op = 3; rhs = crit + 2; }
    else if (crit[0] == '<' && crit[1] == '=') { op = 4; rhs = crit + 2; }
    else if ((crit[0] == '<' && crit[1] == '>') || (crit[0] == '!' && crit[1] == '=')) { op = 5; rhs = crit + 2; }
    else if (crit[0] == '>') { op = 1; rhs = crit + 1; }
    else if (crit[0] == '<') { op = 2; rhs = crit + 1; }
    else if (crit[0] == '=') { op = 0; rhs = crit + 1; }

    char* endp = NULL;
    double rhsNum = strtod(rhs, &endp);
    bool rhsIsNum = (rhs[0] != '\0' && endp != rhs && *endp == '\0');

    if (rhsIsNum && (cellVal->type == CELL_TYPE_NUMBER || cellVal->type == CELL_TYPE_BOOL)) {
        double lhs = cellVal->num;
        switch (op) {
        case 0: return fabs(lhs - rhsNum) < 1e-9;
        case 1: return lhs > rhsNum;
        case 2: return lhs < rhsNum;
        case 3: return lhs >= rhsNum - 1e-9;
        case 4: return lhs <= rhsNum + 1e-9;
        case 5: return fabs(lhs - rhsNum) >= 1e-9;
        }
    }

    char cellStr[128];
    ValToStr(cellVal, cellStr, sizeof(cellStr));
    int cmp = StrCaseCmp(cellStr, rhs);
    if (op == 5) return cmp != 0;
    if (op == 1) return cmp > 0;
    if (op == 2) return cmp < 0;
    if (op == 3) return cmp >= 0;
    if (op == 4) return cmp <= 0;
    return cmp == 0;
}

typedef Val (*SheetBuiltinFn)(EvalCtx* ctx, FuncArg* args, int argc);

static Val FnSumFamily(EvalCtx* ctx, FuncArg* args, int argc, int mode) {
    /* mode: 0=SUM, 1=AVG, 2=COUNT, 3=COUNTA, 4=COUNTBLANK, 5=MIN, 6=MAX, 7=PRODUCT */
    double sum = 0.0, prod = 1.0, minV = 0.0, maxV = 0.0;
    int numCnt = 0, nonEmptyCnt = 0, blankCnt = 0;

    for (int i = 0; i < argc; i++) {
        if (args[i].isRange) {
            SheetTab* rt = args[i].rangeTab;
            SheetRange rg = args[i].range;
            for (int r = rg.startRow; r <= rg.endRow; r++) {
                for (int c = rg.startCol; c <= rg.endCol; c++) {
                    SheetCell* cell = SheetTabGetCell(rt, r, c);
                    if (!cell || SheetCellRaw(cell)[0] == '\0') {
                        blankCnt++;
                        continue;
                    }
                    nonEmptyCnt++;
                    Val cv = ResolveCellValue(ctx, rt, c, r);
                    if (cv.err != CELL_ERR_NONE) return cv;
                    if (cv.type == CELL_TYPE_NUMBER) {
                        sum += cv.num;
                        prod *= cv.num;
                        if (numCnt == 0) { minV = maxV = cv.num; }
                        else {
                            if (cv.num < minV) minV = cv.num;
                            if (cv.num > maxV) maxV = cv.num;
                        }
                        numCnt++;
                    }
                }
            }
        } else {
            Val v = args[i].val;
            if (v.err != CELL_ERR_NONE) return v;
            if (v.type == CELL_TYPE_EMPTY) {
                blankCnt++;
            } else {
                nonEmptyCnt++;
                uint8_t e = CELL_ERR_NONE;
                double d = ValToNum(&v, &e);
                if (e == CELL_ERR_NONE) {
                    sum += d;
                    prod *= d;
                    if (numCnt == 0) { minV = maxV = d; }
                    else {
                        if (d < minV) minV = d;
                        if (d > maxV) maxV = d;
                    }
                    numCnt++;
                }
            }
        }
    }

    switch (mode) {
    case 0: return MakeNum(sum);
    case 1: return (numCnt == 0) ? MakeErr(CELL_ERR_DIV0) : MakeNum(sum / (double)numCnt);
    case 2: return MakeNum((double)numCnt);
    case 3: return MakeNum((double)nonEmptyCnt);
    case 4: return MakeNum((double)blankCnt);
    case 5: return MakeNum(numCnt == 0 ? 0.0 : minV);
    case 6: return MakeNum(numCnt == 0 ? 0.0 : maxV);
    case 7: return MakeNum(numCnt == 0 ? 0.0 : prod);
    default: return MakeEmpty();
    }
}

static Val FnSum(EvalCtx* ctx, FuncArg* a, int n)        { return FnSumFamily(ctx, a, n, 0); }
static Val FnAvg(EvalCtx* ctx, FuncArg* a, int n)        { return FnSumFamily(ctx, a, n, 1); }
static Val FnCount(EvalCtx* ctx, FuncArg* a, int n)      { return FnSumFamily(ctx, a, n, 2); }
static Val FnCountA(EvalCtx* ctx, FuncArg* a, int n)     { return FnSumFamily(ctx, a, n, 3); }
static Val FnCountBlank(EvalCtx* ctx, FuncArg* a, int n) { return FnSumFamily(ctx, a, n, 4); }
static Val FnMin(EvalCtx* ctx, FuncArg* a, int n)        { return FnSumFamily(ctx, a, n, 5); }
static Val FnMax(EvalCtx* ctx, FuncArg* a, int n)        { return FnSumFamily(ctx, a, n, 6); }
static Val FnProduct(EvalCtx* ctx, FuncArg* a, int n)    { return FnSumFamily(ctx, a, n, 7); }

static Val FnCondAgg(EvalCtx* ctx, FuncArg* a, int n, int mode) {
    /* mode: 0=COUNTIF, 1=SUMIF, 2=AVERAGEIF */
    if (!a[0].isRange) return MakeErr(CELL_ERR_VALUE);
    SheetTab* critTab = a[0].rangeTab;
    SheetRange critRng = a[0].range;
    SheetTab* sumTab = (n >= 3 && a[2].isRange) ? a[2].rangeTab : critTab;
    SheetRange sumRng = (n >= 3 && a[2].isRange) ? a[2].range : critRng;

    double sum = 0.0;
    int matchCnt = 0;
    int rows = critRng.endRow - critRng.startRow + 1;
    int cols = critRng.endCol - critRng.startCol + 1;

    for (int dr = 0; dr < rows; dr++) {
        for (int dc = 0; dc < cols; dc++) {
            Val cv = ResolveCellValue(ctx, critTab, critRng.startCol + dc, critRng.startRow + dr);
            if (cv.err != CELL_ERR_NONE) continue;
            if (MatchesCriteria(&cv, &a[1].val)) {
                if (mode == 0) {
                    matchCnt++;
                } else {
                    Val sv = ResolveCellValue(ctx, sumTab, sumRng.startCol + dc, sumRng.startRow + dr);
                    if (sv.err == CELL_ERR_NONE && sv.type == CELL_TYPE_NUMBER) {
                        sum += sv.num;
                        matchCnt++;
                    }
                }
            }
        }
    }

    if (mode == 0) return MakeNum((double)matchCnt);
    if (mode == 1) return MakeNum(sum);
    return (matchCnt == 0) ? MakeErr(CELL_ERR_DIV0) : MakeNum(sum / (double)matchCnt);
}

static Val FnCountIf(EvalCtx* ctx, FuncArg* a, int n) { return FnCondAgg(ctx, a, n, 0); }
static Val FnSumIf(EvalCtx* ctx, FuncArg* a, int n)   { return FnCondAgg(ctx, a, n, 1); }
static Val FnAvgIf(EvalCtx* ctx, FuncArg* a, int n)   { return FnCondAgg(ctx, a, n, 2); }

static Val FnMultiCondAgg(EvalCtx* ctx, FuncArg* a, int n, bool isSum) {
    /* SUMIFS(sum_range, crit_range1, crit1, ...) or COUNTIFS(crit_range1, crit1, ...) */
    int startIdx = isSum ? 1 : 0;
    if (isSum && !a[0].isRange) return MakeErr(CELL_ERR_VALUE);
    if ((n - startIdx) < 2 || ((n - startIdx) % 2) != 0) return MakeErr(CELL_ERR_VALUE);
    if (!a[startIdx].isRange) return MakeErr(CELL_ERR_VALUE);

    SheetRange baseRng = isSum ? a[0].range : a[startIdx].range;
    int rows = baseRng.endRow - baseRng.startRow + 1;
    int cols = baseRng.endCol - baseRng.startCol + 1;
    double sum = 0.0;
    int cnt = 0;

    for (int dr = 0; dr < rows; dr++) {
        for (int dc = 0; dc < cols; dc++) {
            bool allMatch = true;
            for (int p = startIdx; p < n; p += 2) {
                if (!a[p].isRange) { allMatch = false; break; }
                Val cv = ResolveCellValue(ctx, a[p].rangeTab, a[p].range.startCol + dc, a[p].range.startRow + dr);
                if (cv.err != CELL_ERR_NONE || !MatchesCriteria(&cv, &a[p + 1].val)) {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) {
                if (!isSum) {
                    cnt++;
                } else {
                    Val sv = ResolveCellValue(ctx, a[0].rangeTab, baseRng.startCol + dc, baseRng.startRow + dr);
                    if (sv.err == CELL_ERR_NONE && sv.type == CELL_TYPE_NUMBER) sum += sv.num;
                }
            }
        }
    }
    return isSum ? MakeNum(sum) : MakeNum((double)cnt);
}

static Val FnSumIfs(EvalCtx* ctx, FuncArg* a, int n)   { return FnMultiCondAgg(ctx, a, n, true); }
static Val FnCountIfs(EvalCtx* ctx, FuncArg* a, int n) { return FnMultiCondAgg(ctx, a, n, false); }

static Val FnVLookup(EvalCtx* ctx, FuncArg* a, int n) {
    if (!a[1].isRange) return MakeErr(CELL_ERR_VALUE);
    uint8_t e = CELL_ERR_NONE;
    int colIdx = (int)ValToNum(&a[2].val, &e);
    if (e != CELL_ERR_NONE || colIdx < 1) return MakeErr(CELL_ERR_VALUE);
    bool exact = (n >= 4) ? (ValToNum(&a[3].val, &e) == 0.0) : false;

    SheetTab* rt = a[1].rangeTab;
    SheetRange rg = a[1].range;
    if (rg.startCol + colIdx - 1 > rg.endCol) return MakeErr(CELL_ERR_REF);

    char keyStr[128];
    ValToStr(&a[0].val, keyStr, sizeof(keyStr));
    int bestRow = -1;

    for (int r = rg.startRow; r <= rg.endRow; r++) {
        Val cv = ResolveCellValue(ctx, rt, rg.startCol, r);
        if (cv.err != CELL_ERR_NONE) continue;
        if (a[0].val.type == CELL_TYPE_NUMBER && cv.type == CELL_TYPE_NUMBER) {
            if (fabs(cv.num - a[0].val.num) < 1e-9) { bestRow = r; break; }
            if (!exact && cv.num <= a[0].val.num) bestRow = r;
        } else {
            char cStr[128];
            ValToStr(&cv, cStr, sizeof(cStr));
            if (StrCaseCmp(cStr, keyStr) == 0) { bestRow = r; break; }
        }
    }
    if (bestRow < 0) return MakeErr(CELL_ERR_NA);
    return ResolveCellValue(ctx, rt, rg.startCol + colIdx - 1, bestRow);
}

static Val FnXLookup(EvalCtx* ctx, FuncArg* a, int n) {
    if (!a[1].isRange || !a[2].isRange) return MakeErr(CELL_ERR_VALUE);
    SheetTab* lt = a[1].rangeTab;
    SheetTab* rt = a[2].rangeTab;
    SheetRange lrg = a[1].range;
    SheetRange rrg = a[2].range;

    char keyStr[128];
    ValToStr(&a[0].val, keyStr, sizeof(keyStr));

    bool isRowVec = (lrg.startRow == lrg.endRow);
    int len = isRowVec ? (lrg.endCol - lrg.startCol + 1) : (lrg.endRow - lrg.startRow + 1);
    for (int idx = 0; idx < len; idx++) {
        int lc = isRowVec ? (lrg.startCol + idx) : lrg.startCol;
        int lr = isRowVec ? lrg.startRow : (lrg.startRow + idx);
        Val cv = ResolveCellValue(ctx, lt, lc, lr);
        if (cv.err != CELL_ERR_NONE) continue;
        bool match = false;
        if (a[0].val.type == CELL_TYPE_NUMBER && cv.type == CELL_TYPE_NUMBER) {
            match = (fabs(cv.num - a[0].val.num) < 1e-9);
        } else {
            char cStr[128];
            ValToStr(&cv, cStr, sizeof(cStr));
            match = (StrCaseCmp(cStr, keyStr) == 0);
        }
        if (match) {
            int rc = isRowVec ? (rrg.startCol + idx) : rrg.startCol;
            int rr = isRowVec ? rrg.startRow : (rrg.startRow + idx);
            if (rc > rrg.endCol || rr > rrg.endRow) return MakeErr(CELL_ERR_REF);
            return ResolveCellValue(ctx, rt, rc, rr);
        }
    }
    if (n >= 4) return a[3].val;
    return MakeErr(CELL_ERR_NA);
}

static Val FnSubtotal(EvalCtx* ctx, FuncArg* a, int n) {
    uint8_t e = CELL_ERR_NONE;
    int fn = (int)ValToNum(&a[0].val, &e);
    if (e != CELL_ERR_NONE) return MakeErr(CELL_ERR_VALUE);
    int op = fn % 100;
    double sum = 0.0, prod = 1.0, minV = 0.0, maxV = 0.0;
    int numCnt = 0, anyCnt = 0;

    for (int i = 1; i < n; i++) {
        if (a[i].isRange) {
            SheetTab* rt = a[i].rangeTab;
            SheetRange rg = a[i].range;
            for (int r = rg.startRow; r <= rg.endRow; r++) {
                if (rt && (rt->rowHidden[r >> 3] & (1u << (r & 7)))) continue;
                for (int c = rg.startCol; c <= rg.endCol; c++) {
                    Val v = ResolveCellValue(ctx, rt, c, r);
                    if (v.err != CELL_ERR_NONE) return v;
                    if (v.type == CELL_TYPE_EMPTY) continue;
                    anyCnt++;
                    if (v.type == CELL_TYPE_NUMBER) {
                        if (numCnt == 0 || v.num < minV) minV = v.num;
                        if (numCnt == 0 || v.num > maxV) maxV = v.num;
                        sum += v.num;
                        prod *= v.num;
                        numCnt++;
                    }
                }
            }
        } else if (a[i].val.type != CELL_TYPE_EMPTY) {
            anyCnt++;
            if (a[i].val.type == CELL_TYPE_NUMBER) {
                double x = a[i].val.num;
                if (numCnt == 0 || x < minV) minV = x;
                if (numCnt == 0 || x > maxV) maxV = x;
                sum += x;
                prod *= x;
                numCnt++;
            }
        }
    }

    switch (op) {
        case 1: return numCnt > 0 ? MakeNum(sum / numCnt) : MakeErr(CELL_ERR_DIV0);
        case 2: return MakeNum((double)numCnt);
        case 3: return MakeNum((double)anyCnt);
        case 4: return MakeNum(numCnt > 0 ? maxV : 0.0);
        case 5: return MakeNum(numCnt > 0 ? minV : 0.0);
        case 6: return MakeNum(numCnt > 0 ? prod : 0.0);
        case 9: return MakeNum(sum);
        default: return MakeErr(CELL_ERR_VALUE);
    }
}

static Val FnPmt(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx;
    uint8_t e = CELL_ERR_NONE;
    double rate = ValToNum(&a[0].val, &e);
    double nper = ValToNum(&a[1].val, &e);
    double pv = ValToNum(&a[2].val, &e);
    double fv = (n >= 4) ? ValToNum(&a[3].val, &e) : 0.0;
    if (e != CELL_ERR_NONE || nper == 0.0) return MakeErr(CELL_ERR_VALUE);
    if (fabs(rate) < 1e-12) return MakeNum(-(pv + fv) / nper);
    double pvif = pow(1.0 + rate, nper);
    return MakeNum(-(pv * pvif + fv) * rate / (pvif - 1.0));
}

static Val FnPv(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx;
    uint8_t e = CELL_ERR_NONE;
    double rate = ValToNum(&a[0].val, &e);
    double nper = ValToNum(&a[1].val, &e);
    double pmt = ValToNum(&a[2].val, &e);
    double fv = (n >= 4) ? ValToNum(&a[3].val, &e) : 0.0;
    if (e != CELL_ERR_NONE) return MakeErr(CELL_ERR_VALUE);
    if (fabs(rate) < 1e-12) return MakeNum(-(pmt * nper + fv));
    double pvif = pow(1.0 + rate, nper);
    return MakeNum(-(pmt * (pvif - 1.0) / rate + fv) / pvif);
}

static Val FnFv(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx;
    uint8_t e = CELL_ERR_NONE;
    double rate = ValToNum(&a[0].val, &e);
    double nper = ValToNum(&a[1].val, &e);
    double pmt = ValToNum(&a[2].val, &e);
    double pv = (n >= 4) ? ValToNum(&a[3].val, &e) : 0.0;
    if (e != CELL_ERR_NONE) return MakeErr(CELL_ERR_VALUE);
    if (fabs(rate) < 1e-12) return MakeNum(-(pv + pmt * nper));
    double pvif = pow(1.0 + rate, nper);
    return MakeNum(-(pv * pvif + pmt * (pvif - 1.0) / rate));
}

static Val FnNpv(EvalCtx* ctx, FuncArg* a, int n) {
    uint8_t e = CELL_ERR_NONE;
    double rate = ValToNum(&a[0].val, &e);
    if (e != CELL_ERR_NONE || rate <= -1.0) return MakeErr(CELL_ERR_VALUE);
    double npv = 0.0;
    int period = 1;
    for (int i = 1; i < n; i++) {
        if (a[i].isRange) {
            SheetTab* rt = a[i].rangeTab;
            SheetRange rg = a[i].range;
            for (int r = rg.startRow; r <= rg.endRow; r++) {
                for (int c = rg.startCol; c <= rg.endCol; c++) {
                    Val v = ResolveCellValue(ctx, rt, c, r);
                    if (v.err != CELL_ERR_NONE) return v;
                    if (v.type == CELL_TYPE_NUMBER) {
                        npv += v.num / pow(1.0 + rate, (double)period);
                        period++;
                    }
                }
            }
        } else if (a[i].val.type == CELL_TYPE_NUMBER) {
            npv += a[i].val.num / pow(1.0 + rate, (double)period);
            period++;
        }
    }
    return MakeNum(npv);
}

static Val FnIrr(EvalCtx* ctx, FuncArg* a, int n) {
    if (!a[0].isRange) return MakeErr(CELL_ERR_VALUE);
    double cf[256];
    int cnt = 0;
    SheetTab* rt = a[0].rangeTab;
    SheetRange rg = a[0].range;
    for (int r = rg.startRow; r <= rg.endRow && cnt < 256; r++) {
        for (int c = rg.startCol; c <= rg.endCol && cnt < 256; c++) {
            Val v = ResolveCellValue(ctx, rt, c, r);
            if (v.err != CELL_ERR_NONE) return v;
            if (v.type == CELL_TYPE_NUMBER) cf[cnt++] = v.num;
        }
    }
    if (cnt < 2) return MakeErr(CELL_ERR_VALUE);
    uint8_t e = CELL_ERR_NONE;
    double r = (n >= 2) ? ValToNum(&a[1].val, &e) : 0.1;
    for (int iter = 0; iter < 40; iter++) {
        double f = 0.0, df = 0.0;
        double base = 1.0 + r;
        if (fabs(base) < 1e-9) base = 1e-9;
        for (int t = 0; t < cnt; t++) {
            double denom = pow(base, (double)t);
            f += cf[t] / denom;
            if (t > 0) df -= (double)t * cf[t] / (denom * base);
        }
        if (fabs(f) < 1e-7) return MakeNum(r);
        if (fabs(df) < 1e-12) break;
        r -= f / df;
    }
    return MakeErr(CELL_ERR_VALUE);
}

static Val FnHLookup(EvalCtx* ctx, FuncArg* a, int n) {
    if (!a[1].isRange) return MakeErr(CELL_ERR_VALUE);
    uint8_t e = CELL_ERR_NONE;
    int rowIdx = (int)ValToNum(&a[2].val, &e);
    if (e != CELL_ERR_NONE || rowIdx < 1) return MakeErr(CELL_ERR_VALUE);
    bool exact = (n >= 4) ? (ValToNum(&a[3].val, &e) == 0.0) : false;

    SheetTab* rt = a[1].rangeTab;
    SheetRange rg = a[1].range;
    if (rg.startRow + rowIdx - 1 > rg.endRow) return MakeErr(CELL_ERR_REF);

    char keyStr[128];
    ValToStr(&a[0].val, keyStr, sizeof(keyStr));
    int bestCol = -1;

    for (int c = rg.startCol; c <= rg.endCol; c++) {
        Val cv = ResolveCellValue(ctx, rt, c, rg.startRow);
        if (cv.err != CELL_ERR_NONE) continue;
        if (a[0].val.type == CELL_TYPE_NUMBER && cv.type == CELL_TYPE_NUMBER) {
            if (fabs(cv.num - a[0].val.num) < 1e-9) { bestCol = c; break; }
            if (!exact && cv.num <= a[0].val.num) bestCol = c;
        } else {
            char cStr[128];
            ValToStr(&cv, cStr, sizeof(cStr));
            if (StrCaseCmp(cStr, keyStr) == 0) { bestCol = c; break; }
        }
    }
    if (bestCol < 0) return MakeErr(CELL_ERR_NA);
    return ResolveCellValue(ctx, rt, bestCol, rg.startRow + rowIdx - 1);
}

static Val FnIndex(EvalCtx* ctx, FuncArg* a, int n) {
    if (!a[0].isRange) return MakeErr(CELL_ERR_VALUE);
    uint8_t e = CELL_ERR_NONE;
    int rOff = (int)ValToNum(&a[1].val, &e);
    int cOff = (n >= 3) ? (int)ValToNum(&a[2].val, &e) : 1;
    if (e != CELL_ERR_NONE || rOff < 1 || cOff < 1) return MakeErr(CELL_ERR_VALUE);

    int tr = a[0].range.startRow + rOff - 1;
    int tc = a[0].range.startCol + cOff - 1;
    if (tr > a[0].range.endRow || tc > a[0].range.endCol) return MakeErr(CELL_ERR_REF);
    return ResolveCellValue(ctx, a[0].rangeTab, tc, tr);
}

static Val FnMatch(EvalCtx* ctx, FuncArg* a, int n) {
    (void)n;
    if (!a[1].isRange) return MakeErr(CELL_ERR_VALUE);
    SheetTab* rt = a[1].rangeTab;
    SheetRange rg = a[1].range;
    char keyStr[128];
    ValToStr(&a[0].val, keyStr, sizeof(keyStr));

    int idx = 1;
    for (int r = rg.startRow; r <= rg.endRow; r++) {
        for (int c = rg.startCol; c <= rg.endCol; c++) {
            Val cv = ResolveCellValue(ctx, rt, c, r);
            if (cv.err == CELL_ERR_NONE) {
                if (a[0].val.type == CELL_TYPE_NUMBER && cv.type == CELL_TYPE_NUMBER) {
                    if (fabs(cv.num - a[0].val.num) < 1e-9) return MakeNum((double)idx);
                } else {
                    char cs[128];
                    ValToStr(&cv, cs, sizeof(cs));
                    if (StrCaseCmp(cs, keyStr) == 0) return MakeNum((double)idx);
                }
            }
            idx++;
        }
    }
    return MakeErr(CELL_ERR_NA);
}

static Val FnAbs(EvalCtx* ctx, FuncArg* a, int n)   { (void)ctx; (void)n; uint8_t e=0; double d=ValToNum(&a[0].val,&e); return e?MakeErr(e):MakeNum(fabs(d)); }
static Val FnInt(EvalCtx* ctx, FuncArg* a, int n)   { (void)ctx; (void)n; uint8_t e=0; double d=ValToNum(&a[0].val,&e); return e?MakeErr(e):MakeNum(floor(d)); }
static Val FnFloor(EvalCtx* ctx, FuncArg* a, int n) { (void)ctx; (void)n; uint8_t e=0; double d=ValToNum(&a[0].val,&e); return e?MakeErr(e):MakeNum(floor(d)); }
static Val FnCeil(EvalCtx* ctx, FuncArg* a, int n)  { (void)ctx; (void)n; uint8_t e=0; double d=ValToNum(&a[0].val,&e); return e?MakeErr(e):MakeNum(ceil(d)); }
static Val FnSqrt(EvalCtx* ctx, FuncArg* a, int n)  { (void)ctx; (void)n; uint8_t e=0; double d=ValToNum(&a[0].val,&e); return (e||d<0.0)?MakeErr(e?e:CELL_ERR_VALUE):MakeNum(sqrt(d)); }
static Val FnPower(EvalCtx* ctx, FuncArg* a, int n) { (void)ctx; (void)n; uint8_t e=0; double x=ValToNum(&a[0].val,&e), y=ValToNum(&a[1].val,&e); return e?MakeErr(e):MakeNum(pow(x,y)); }
static Val FnMod(EvalCtx* ctx, FuncArg* a, int n)   { (void)ctx; (void)n; uint8_t e=0; double x=ValToNum(&a[0].val,&e), y=ValToNum(&a[1].val,&e); if(e)return MakeErr(e); return (fabs(y)<1e-12)?MakeErr(CELL_ERR_DIV0):MakeNum(fmod(x,y)); }

static Val FnRound(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; uint8_t e = 0;
    double x = ValToNum(&a[0].val, &e);
    if (e) return MakeErr(e);
    int digits = (n >= 2) ? (int)ValToNum(&a[1].val, &e) : 0;
    if (e) return MakeErr(e);
    double factor = pow(10.0, (double)digits);
    return MakeNum((double)roundf((float)(x * factor)) / factor);
}

static Val FnRoundDir(EvalCtx* ctx, FuncArg* a, int n, bool up) {
    (void)ctx; uint8_t e = 0;
    double x = ValToNum(&a[0].val, &e);
    int digits = (n >= 2) ? (int)ValToNum(&a[1].val, &e) : 0;
    if (e) return MakeErr(e);
    double factor = pow(10.0, (double)digits);
    double scaled = x * factor;
    double res = up ? ((x >= 0) ? ceil(scaled) : floor(scaled)) : ((x >= 0) ? floor(scaled) : ceil(scaled));
    return MakeNum(res / factor);
}
static Val FnRoundUp(EvalCtx* ctx, FuncArg* a, int n)   { return FnRoundDir(ctx, a, n, true); }
static Val FnRoundDown(EvalCtx* ctx, FuncArg* a, int n) { return FnRoundDir(ctx, a, n, false); }
static Val FnRand(EvalCtx* ctx, FuncArg* a, int n)      { (void)ctx; (void)a; (void)n; return MakeNum((double)rand() / (double)RAND_MAX); }

static Val FnToday(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; (void)a; (void)n;
    time_t now = time(NULL);
    return MakeNum((double)((now / 86400) + 25569));
}
static Val FnNow(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; (void)a; (void)n;
    time_t now = time(NULL);
    return MakeNum((double)now / 86400.0 + 25569.0);
}
static Val FnDatePart(EvalCtx* ctx, FuncArg* a, int n, int part) {
    (void)ctx; (void)n; uint8_t e = 0;
    int ser = (int)ValToNum(&a[0].val, &e);
    if (e) return MakeErr(e);
    int y, m, d;
    SerialDaysToYMD(ser, &y, &m, &d);
    if (part == 0) return MakeNum((double)y);
    if (part == 1) return MakeNum((double)m);
    return MakeNum((double)d);
}
static Val FnYear(EvalCtx* ctx, FuncArg* a, int n)  { return FnDatePart(ctx, a, n, 0); }
static Val FnMonth(EvalCtx* ctx, FuncArg* a, int n) { return FnDatePart(ctx, a, n, 1); }
static Val FnDay(EvalCtx* ctx, FuncArg* a, int n)   { return FnDatePart(ctx, a, n, 2); }

static Val FnRow(EvalCtx* ctx, FuncArg* a, int n) {
    if (n == 0) return MakeNum((double)(ctx->curRow + 1));
    if (a[0].isRange) return MakeNum((double)(a[0].range.startRow + 1));
    return MakeNum((double)(ctx->curRow + 1));
}
static Val FnColumn(EvalCtx* ctx, FuncArg* a, int n) {
    if (n == 0) return MakeNum((double)(ctx->curCol + 1));
    if (a[0].isRange) return MakeNum((double)(a[0].range.startCol + 1));
    return MakeNum((double)(ctx->curCol + 1));
}

static Val FnAnd(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; uint8_t e = 0;
    for (int i = 0; i < n; i++) {
        if (fabs(ValToNum(&a[i].val, &e)) <= 1e-9) return MakeBool(false);
        if (e) return MakeErr(e);
    }
    return MakeBool(true);
}
static Val FnOr(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; uint8_t e = 0;
    for (int i = 0; i < n; i++) {
        if (fabs(ValToNum(&a[i].val, &e)) > 1e-9) return MakeBool(true);
        if (e) return MakeErr(e);
    }
    return MakeBool(false);
}
static Val FnNot(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; (void)n; uint8_t e = 0;
    double d = ValToNum(&a[0].val, &e);
    return e ? MakeErr(e) : MakeBool(fabs(d) <= 1e-9);
}
static Val FnIsError(EvalCtx* ctx, FuncArg* a, int n) { (void)ctx; (void)n; return MakeBool(a[0].val.err != CELL_ERR_NONE); }
static Val FnIfError(EvalCtx* ctx, FuncArg* a, int n) { (void)ctx; (void)n; return (a[0].val.err != CELL_ERR_NONE) ? a[1].val : a[0].val; }
static Val FnIsBlank(EvalCtx* ctx, FuncArg* a, int n) { (void)ctx; (void)n; return MakeBool(a[0].val.type == CELL_TYPE_EMPTY && a[0].val.err == CELL_ERR_NONE); }
static Val FnIsNumber(EvalCtx* ctx, FuncArg* a, int n) { (void)ctx; (void)n; return MakeBool(a[0].val.type == CELL_TYPE_NUMBER); }

static Val FnLen(EvalCtx* ctx, FuncArg* a, int n)   { (void)ctx; (void)n; char s[128]; ValToStr(&a[0].val, s, sizeof(s)); return MakeNum((double)strlen(s)); }
static Val FnUpper(EvalCtx* ctx, FuncArg* a, int n) { (void)ctx; (void)n; char s[128]; ValToStr(&a[0].val, s, sizeof(s)); for(int i=0;s[i];i++) s[i]=(char)toupper((unsigned char)s[i]); return MakeStr(s); }
static Val FnLower(EvalCtx* ctx, FuncArg* a, int n) { (void)ctx; (void)n; char s[128]; ValToStr(&a[0].val, s, sizeof(s)); for(int i=0;s[i];i++) s[i]=(char)tolower((unsigned char)s[i]); return MakeStr(s); }
static Val FnTrim(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; (void)n; char s[128]; ValToStr(&a[0].val, s, sizeof(s));
    int i = 0; while (s[i] == ' ' || s[i] == '\t') i++;
    int len = (int)strlen(s + i);
    while (len > 0 && (s[i + len - 1] == ' ' || s[i + len - 1] == '\t')) len--;
    s[i + len] = '\0';
    return MakeStr(s + i);
}
static Val FnLeft(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; char s[128]; ValToStr(&a[0].val, s, sizeof(s));
    uint8_t e = 0; int cnt = (n >= 2) ? (int)ValToNum(&a[1].val, &e) : 1;
    if (e || cnt < 0) return MakeErr(CELL_ERR_VALUE);
    if (cnt < (int)strlen(s)) s[cnt] = '\0';
    return MakeStr(s);
}
static Val FnRight(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; char s[128]; ValToStr(&a[0].val, s, sizeof(s));
    uint8_t e = 0; int cnt = (n >= 2) ? (int)ValToNum(&a[1].val, &e) : 1;
    if (e || cnt < 0) return MakeErr(CELL_ERR_VALUE);
    int len = (int)strlen(s);
    return MakeStr((cnt >= len) ? s : (s + len - cnt));
}
static Val FnMid(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; (void)n; char s[128]; ValToStr(&a[0].val, s, sizeof(s));
    uint8_t e = 0; int start = (int)ValToNum(&a[1].val, &e); int cnt = (int)ValToNum(&a[2].val, &e);
    if (e || start < 1 || cnt < 0) return MakeErr(CELL_ERR_VALUE);
    int len = (int)strlen(s);
    if (start - 1 >= len) return MakeStr("");
    char out[128];
    int copyLen = (cnt < (int)sizeof(out) - 1) ? cnt : (int)sizeof(out) - 1;
    strncpy(out, s + start - 1, (size_t)copyLen);
    out[copyLen] = '\0';
    return MakeStr(out);
}
static Val FnFind(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; char needle[128], hay[128];
    ValToStr(&a[0].val, needle, sizeof(needle)); ValToStr(&a[1].val, hay, sizeof(hay));
    uint8_t e = 0; int start = (n >= 3) ? (int)ValToNum(&a[2].val, &e) : 1;
    if (e || start < 1 || start - 1 > (int)strlen(hay)) return MakeErr(CELL_ERR_VALUE);
    const char* hit = strstr(hay + start - 1, needle);
    return hit ? MakeNum((double)((hit - hay) + 1)) : MakeErr(CELL_ERR_VALUE);
}
static Val FnConcat(EvalCtx* ctx, FuncArg* a, int n) {
    (void)ctx; char out[128] = {0}; int pos = 0;
    for (int i = 0; i < n && pos < 127; i++) {
        char tmp[128]; ValToStr(&a[i].val, tmp, sizeof(tmp));
        int l = (int)strlen(tmp);
        if (pos + l > 127) l = 127 - pos;
        memcpy(out + pos, tmp, (size_t)l);
        pos += l;
    }
    out[pos] = '\0';
    return MakeStr(out);
}

typedef struct {
    const char* name;
    uint8_t minArgs;
    uint8_t maxArgs;
    SheetBuiltinFn fn;
} SheetFuncEntry;

static Val FnSparkline(EvalCtx* ctx, FuncArg* a, int n) {
    if (!a[0].isRange) return MakeErr(CELL_ERR_VALUE);
    int spType = 0; /* 0=line, 1=bar, 2=winloss */
    if (n >= 2) {
        char tbuf[32];
        ValToStr(&a[1].val, tbuf, sizeof(tbuf));
        if (StrCaseCmp(tbuf, "bar") == 0) spType = 1;
        else if (StrCaseCmp(tbuf, "winloss") == 0) spType = 2;
    }
    int tabIdx = 0;
    if (ctx->wb && a[0].rangeTab) {
        for (int t = 0; t < ctx->wb->tabCount; t++) {
            if (&ctx->wb->tabs[t] == a[0].rangeTab) { tabIdx = t; break; }
        }
    }
    Val v = MakeNum((double)spType);
    v.type = CELL_TYPE_SPARKLINE;
    snprintf(v.str, sizeof(v.str), "%d,%d,%d,%d,%d",
             a[0].range.startCol, a[0].range.startRow,
             a[0].range.endCol, a[0].range.endRow, tabIdx);
    return v;
}

static const SheetFuncEntry g_FuncTable[] = {
    {"SUM",        1, 16, FnSum},
    {"AVERAGE",    1, 16, FnAvg},
    {"AVG",        1, 16, FnAvg},
    {"COUNT",      1, 16, FnCount},
    {"COUNTA",     1, 16, FnCountA},
    {"COUNTBLANK", 1, 16, FnCountBlank},
    {"MIN",        1, 16, FnMin},
    {"MAX",        1, 16, FnMax},
    {"PRODUCT",    1, 16, FnProduct},
    {"COUNTIF",    2, 2,  FnCountIf},
    {"SUMIF",      2, 3,  FnSumIf},
    {"AVERAGEIF",  2, 3,  FnAvgIf},
    {"COUNTIFS",   2, 16, FnCountIfs},
    {"SUMIFS",     3, 16, FnSumIfs},
    {"VLOOKUP",    3, 4,  FnVLookup},
    {"HLOOKUP",    3, 4,  FnHLookup},
    {"XLOOKUP",    3, 4,  FnXLookup},
    {"SUBTOTAL",   2, 16, FnSubtotal},
    {"PMT",        3, 4,  FnPmt},
    {"PV",         3, 4,  FnPv},
    {"FV",         3, 4,  FnFv},
    {"NPV",        2, 16, FnNpv},
    {"IRR",        1, 2,  FnIrr},
    {"INDEX",      2, 3,  FnIndex},
    {"MATCH",      2, 3,  FnMatch},
    {"ABS",        1, 1,  FnAbs},
    {"SQRT",       1, 1,  FnSqrt},
    {"ROUND",      1, 2,  FnRound},
    {"ROUNDUP",    1, 2,  FnRoundUp},
    {"ROUNDDOWN",  1, 2,  FnRoundDown},
    {"INT",        1, 1,  FnInt},
    {"FLOOR",      1, 1,  FnFloor},
    {"CEIL",       1, 1,  FnCeil},
    {"MOD",        2, 2,  FnMod},
    {"POWER",      2, 2,  FnPower},
    {"RAND",       0, 0,  FnRand},
    {"TODAY",      0, 0,  FnToday},
    {"NOW",        0, 0,  FnNow},
    {"YEAR",       1, 1,  FnYear},
    {"MONTH",      1, 1,  FnMonth},
    {"DAY",        1, 1,  FnDay},
    {"ROW",        0, 1,  FnRow},
    {"COLUMN",     0, 1,  FnColumn},
    {"AND",        1, 16, FnAnd},
    {"OR",         1, 16, FnOr},
    {"NOT",        1, 1,  FnNot},
    {"ISERROR",    1, 1,  FnIsError},
    {"IFERROR",    2, 2,  FnIfError},
    {"ISBLANK",    1, 1,  FnIsBlank},
    {"ISNUMBER",   1, 1,  FnIsNumber},
    {"LEN",        1, 1,  FnLen},
    {"TRIM",       1, 1,  FnTrim},
    {"UPPER",      1, 1,  FnUpper},
    {"LOWER",      1, 1,  FnLower},
    {"LEFT",       1, 2,  FnLeft},
    {"RIGHT",      1, 2,  FnRight},
    {"MID",        3, 3,  FnMid},
    {"FIND",       2, 3,  FnFind},
    {"CONCAT",     1, 16, FnConcat},
    {"SPARKLINE",  1, 2,  FnSparkline}
};

int SheetGetFuncCount(void) {
    return (int)(sizeof(g_FuncTable) / sizeof(g_FuncTable[0])) + 1; /* +1 for IF */
}

const char* SheetGetFuncName(int index) {
    int n = (int)(sizeof(g_FuncTable) / sizeof(g_FuncTable[0]));
    if (index == 0) return "IF";
    if (index > 0 && index <= n) return g_FuncTable[index - 1].name;
    return NULL;
}

const char* SheetGetFuncSignature(const char* name) {
    if (!name || !name[0]) return NULL;
    static const struct { const char* name; const char* sig; } kSigs[] = {
        {"IF",        "IF(cond, true_val, false_val)"},
        {"SUM",       "SUM(val1, [val2], ...)"},
        {"AVERAGE",   "AVERAGE(val1, [val2], ...)"},
        {"AVG",       "AVG(val1, [val2], ...)"},
        {"COUNT",     "COUNT(val1, [val2], ...)"},
        {"COUNTA",    "COUNTA(val1, [val2], ...)"},
        {"MIN",       "MIN(val1, [val2], ...)"},
        {"MAX",       "MAX(val1, [val2], ...)"},
        {"SUMIF",     "SUMIF(range, criteria, [sum_range])"},
        {"COUNTIF",   "COUNTIF(range, criteria)"},
        {"SUMIFS",    "SUMIFS(sum_range, crit_range1, crit1, ...)"},
        {"COUNTIFS",  "COUNTIFS(crit_range1, crit1, ...)"},
        {"VLOOKUP",   "VLOOKUP(key, range, col_idx, [sorted])"},
        {"HLOOKUP",   "HLOOKUP(key, range, row_idx, [sorted])"},
        {"XLOOKUP",   "XLOOKUP(key, lookup_rng, return_rng, [if_not_found])"},
        {"INDEX",     "INDEX(range, row, [col])"},
        {"MATCH",     "MATCH(key, range, [match_type])"},
        {"SUBTOTAL",  "SUBTOTAL(func_num, range1, ...)  [9=SUM,1=AVG,2=CNT]"},
        {"PMT",       "PMT(rate, nper, pv, [fv])"},
        {"PV",        "PV(rate, nper, pmt, [fv])"},
        {"FV",        "FV(rate, nper, pmt, [pv])"},
        {"NPV",       "NPV(rate, cashflow1, ...)"},
        {"IRR",       "IRR(values_range, [guess])"},
        {"ROUND",     "ROUND(num, [digits])"},
        {"IFERROR",   "IFERROR(value, value_if_error)"},
        {"SPARKLINE", "SPARKLINE(range, [\"line\"|\"bar\"|\"winloss\"])"}
    };
    int cnt = (int)(sizeof(kSigs) / sizeof(kSigs[0]));
    for (int i = 0; i < cnt; i++) {
        if (StrCaseCmp(name, kSigs[i].name) == 0) return kSigs[i].sig;
    }
    return NULL;
}

bool SheetToggleAbsRefAtCursor(char* buf, int cap, int* cursor) {
    if (!buf || !cursor || buf[0] != '=') return false;
    int len = (int)strlen(buf);
    int cur = *cursor;
    if (cur < 1) cur = 1;
    if (cur > len) cur = len;

    int start = cur;
    while (start > 1) {
        char ch = buf[start - 1];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '$') {
            start--;
        } else break;
    }
    int end = cur;
    while (end < len) {
        char ch = buf[end];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '$') {
            end++;
        } else break;
    }
    if (end <= start) return false;

    int p = start;
    bool colAbs = (buf[p] == '$');
    if (colAbs) p++;
    int colStart = p;
    while (p < end && ((buf[p] >= 'A' && buf[p] <= 'Z') || (buf[p] >= 'a' && buf[p] <= 'z'))) p++;
    int colLen = p - colStart;
    if (colLen < 1 || colLen > 2) return false;
    bool rowAbs = (p < end && buf[p] == '$');
    if (rowAbs) p++;
    int rowStart = p;
    while (p < end && buf[p] >= '0' && buf[p] <= '9') p++;
    int rowLen = p - rowStart;
    if (rowLen < 1 || p != end) return false;

    /* Cycle: A1 -> $A$1 -> A$1 -> $A1 -> A1 */
    bool nextColAbs = false, nextRowAbs = false;
    if (!colAbs && !rowAbs) { nextColAbs = true; nextRowAbs = true; }
    else if (colAbs && rowAbs) { nextColAbs = false; nextRowAbs = true; }
    else if (!colAbs && rowAbs) { nextColAbs = true; nextRowAbs = false; }

    char rep[16];
    int rp = 0;
    if (nextColAbs) rep[rp++] = '$';
    for (int i = 0; i < colLen; i++) rep[rp++] = buf[colStart + i];
    if (nextRowAbs) rep[rp++] = '$';
    for (int i = 0; i < rowLen; i++) rep[rp++] = buf[rowStart + i];
    rep[rp] = '\0';

    int oldLen = end - start;
    if (len - oldLen + rp >= cap) return false;
    memmove(&buf[start + rp], &buf[end], (size_t)(len - end + 1));
    memcpy(&buf[start], rep, (size_t)rp);
    *cursor = start + rp;
    return true;
}

int SheetExtractFormulaRefs(const char* expr, SheetRange* outRanges, int maxRanges) {
    if (!expr || expr[0] != '=' || !outRanges || maxRanges <= 0) return 0;
    int cnt = 0;
    bool inQ = false;
    for (int i = 1; expr[i] && cnt < maxRanges; ) {
        if (expr[i] == '"') { inQ = !inQ; i++; continue; }
        if (inQ) { i++; continue; }
        SheetRange rng;
        int rl = SheetParseRange(&expr[i], &rng);
        if (rl > 0) {
            outRanges[cnt++] = rng;
            i += rl;
            continue;
        }
        int c = 0, r = 0;
        int cl = SheetParseCellRef(&expr[i], &c, &r);
        if (cl > 0) {
            outRanges[cnt].startCol = c;
            outRanges[cnt].endCol = c;
            outRanges[cnt].startRow = r;
            outRanges[cnt].endRow = r;
            cnt++;
            i += cl;
            continue;
        }
        i++;
    }
    return cnt;
}

void SheetRewriteFormulaRefs(const char* src, char* dst, int dstMax,
                             int dCol, int dRow, bool structural, int atCol, int atRow) {
    if (!src || !dst || dstMax <= 0) return;
    if (src[0] != '=') {
        strncpy(dst, src, (size_t)(dstMax - 1));
        dst[dstMax - 1] = '\0';
        return;
    }

    int i = 0, o = 0;
    bool inQuotes = false;
    while (src[i] != '\0' && o < dstMax - 1) {
        if (src[i] == '"') {
            inQuotes = !inQuotes;
            dst[o++] = src[i++];
            continue;
        }
        if (inQuotes) {
            dst[o++] = src[i++];
            continue;
        }

        /* Check if token at src[i] is a cell reference (not preceded by alnum or followed by '(' or '!') */
        bool validStart = (i == 0 || (!IsAlnum((unsigned char)src[i - 1]) && src[i - 1] != '_' && src[i - 1] != '\''));
        if (validStart && (src[i] == '$' || isalpha((unsigned char)src[i]))) {
            int p = i;
            bool lockCol = false;
            bool lockRow = false;
            if (src[p] == '$') { lockCol = true; p++; }
            if (isalpha((unsigned char)src[p])) {
                int c = toupper((unsigned char)src[p]) - 'A';
                p++;
                if (isalpha((unsigned char)src[p])) {
                    c = 26 + c * 26 + (toupper((unsigned char)src[p]) - 'A');
                    p++;
                }
                if (src[p] == '$') { lockRow = true; p++; }
                if (isdigit((unsigned char)src[p])) {
                    int rowNum = 0;
                    while (isdigit((unsigned char)src[p])) {
                        rowNum = rowNum * 10 + (src[p] - '0');
                        p++;
                    }
                    bool validEnd = (src[p] == '\0' || (!IsAlnum((unsigned char)src[p]) && src[p] != '(' && src[p] != '!' && src[p] != '_'));
                    if (validEnd && c >= 0 && c < SHEET_MAX_COLS && rowNum >= 1 && rowNum <= SHEET_MAX_ROWS) {
                        int r = rowNum - 1;
                        bool badRef = false;
                        if (!structural) {
                            if (!lockCol) c += dCol;
                            if (!lockRow) r += dRow;
                        } else {
                            if (atCol >= 0) {
                                if (dCol < 0 && c == atCol) badRef = true;
                                else if (c >= atCol) c += dCol;
                            }
                            if (atRow >= 0) {
                                if (dRow < 0 && r == atRow) badRef = true;
                                else if (r >= atRow) r += dRow;
                            }
                        }
                        if (badRef || c < 0 || c >= SHEET_MAX_COLS || r < 0 || r >= SHEET_MAX_ROWS) {
                            const char* errTok = "#REF!";
                            for (int k = 0; errTok[k] && o < dstMax - 1; k++) dst[o++] = errTok[k];
                        } else {
                            char coord[16];
                            SheetCoordToString(c, r, coord, sizeof(coord));
                            if (lockCol && o < dstMax - 1) dst[o++] = '$';
                            int ci = 0;
                            while (isalpha((unsigned char)coord[ci]) && o < dstMax - 1) dst[o++] = coord[ci++];
                            if (lockRow && o < dstMax - 1) dst[o++] = '$';
                            while (coord[ci] && o < dstMax - 1) dst[o++] = coord[ci++];
                        }
                        i = p;
                        continue;
                    }
                }
            }
        }
        dst[o++] = src[i++];
    }
    dst[o] = '\0';
}

/* -------------------------------------------------------------
 * Expression Grammar
 * ------------------------------------------------------------- */

static Val ParseIdentOrFunc(EvalCtx* ctx) {
    SkipWhitespace(ctx);

    int savedPos = ctx->pos;
    SheetTab* prefTab = TryParseSheetPrefix(ctx, &savedPos);
    if (ctx->pos != savedPos && !prefTab) {
        ctx->err = CELL_ERR_REF;
        return MakeErr(CELL_ERR_REF);
    }

    if (prefTab) {
        int col = 0, row = 0;
        int refLen = SheetParseCellRef(ctx->src + ctx->pos, &col, &row);
        if (refLen > 0) {
            ctx->pos += refLen;
            return ResolveCellValue(ctx, prefTab, col, row);
        }
        ctx->err = CELL_ERR_REF;
        return MakeErr(CELL_ERR_REF);
    }

    int start = ctx->pos;
    if (ctx->src[ctx->pos] == '$') {
        int col = 0, row = 0;
        int refLen = SheetParseCellRef(ctx->src + ctx->pos, &col, &row);
        if (refLen > 0) {
            ctx->pos += refLen;
            return ResolveCellValue(ctx, ctx->tab, col, row);
        }
    }

    while (IsAlnum((unsigned char)ctx->src[ctx->pos]) || ctx->src[ctx->pos] == '_') {
        ctx->pos++;
    }
    int len = ctx->pos - start;
    if (len == 0) {
        ctx->err = CELL_ERR_VALUE;
        return MakeErr(CELL_ERR_VALUE);
    }

    char name[32];
    if (len >= (int)sizeof(name)) len = sizeof(name) - 1;
    for (int i = 0; i < len; i++) {
        name[i] = (char)toupper((unsigned char)ctx->src[start + i]);
    }
    name[len] = '\0';

    SkipWhitespace(ctx);
    if (ctx->src[ctx->pos] == '(') {
        ctx->pos++;

        /* Short-circuit IF(cond, trueExpr, falseExpr) */
        if (strcmp(name, "IF") == 0) {
            SkipWhitespace(ctx);
            if (ctx->src[ctx->pos] == ')') {
                ctx->pos++;
                ctx->err = CELL_ERR_VALUE;
                return MakeErr(CELL_ERR_VALUE);
            }
            Val condVal = ParseComparison(ctx);
            if (condVal.err != CELL_ERR_NONE) return condVal;

            SkipWhitespace(ctx);
            if (ctx->src[ctx->pos] != ',') {
                ctx->err = CELL_ERR_VALUE;
                return MakeErr(CELL_ERR_VALUE);
            }
            ctx->pos++;

            uint8_t e = CELL_ERR_NONE;
            double condNum = ValToNum(&condVal, &e);
            if (e != CELL_ERR_NONE) return MakeErr(e);

            Val res = MakeNum(0.0);
            if (fabs(condNum) > 1e-9) {
                res = ParseComparison(ctx);
                SkipWhitespace(ctx);
                if (ctx->src[ctx->pos] == ',') {
                    ctx->pos++;
                    SkipArgExpr(ctx);
                }
            } else {
                SkipArgExpr(ctx);
                SkipWhitespace(ctx);
                if (ctx->src[ctx->pos] == ',') {
                    ctx->pos++;
                    res = ParseComparison(ctx);
                }
            }

            SkipWhitespace(ctx);
            if (ctx->src[ctx->pos] == ')') ctx->pos++;
            else { ctx->err = CELL_ERR_VALUE; return MakeErr(CELL_ERR_VALUE); }
            return res;
        }

        FuncArg args[16];
        int argc = 0;
        SkipWhitespace(ctx);
        if (ctx->src[ctx->pos] != ')') {
            while (argc < 16) {
                SkipWhitespace(ctx);
                int rSaved = ctx->pos;
                SheetTab* rTab = TryParseSheetPrefix(ctx, &rSaved);
                if (ctx->pos != rSaved && !rTab) {
                    ctx->err = CELL_ERR_REF;
                    return MakeErr(CELL_ERR_REF);
                }
                SheetRange range;
                int rangeLen = SheetParseRange(ctx->src + ctx->pos, &range);
                if (rangeLen > 0) {
                    ctx->pos += rangeLen;
                    args[argc].isRange = true;
                    args[argc].rangeTab = rTab ? rTab : ctx->tab;
                    args[argc].range = range;
                    argc++;
                } else {
                    ctx->pos = rSaved;
                    char nm[32];
                    int ni = 0;
                    int np = ctx->pos;
                    while (ctx->src[np] && ((ctx->src[np] >= 'A' && ctx->src[np] <= 'Z') ||
                                            (ctx->src[np] >= 'a' && ctx->src[np] <= 'z') ||
                                            (ctx->src[np] >= '0' && ctx->src[np] <= '9') ||
                                            ctx->src[np] == '_') && ni < 31) {
                        nm[ni++] = ctx->src[np++];
                    }
                    nm[ni] = '\0';
                    const SheetNamedRange* nr = (ni > 0 && (ctx->src[np] == ',' || ctx->src[np] == ')' || ctx->src[np] == ' '))
                                                ? SheetModelFindName(ctx->wb, nm) : NULL;
                    if (nr && ctx->wb && nr->tabIdx >= 0 && nr->tabIdx < ctx->wb->tabCount) {
                        ctx->pos = np;
                        args[argc].isRange = true;
                        args[argc].rangeTab = &ctx->wb->tabs[nr->tabIdx];
                        args[argc].range = nr->range;
                        argc++;
                    } else {
                        args[argc].isRange = false;
                        args[argc].rangeTab = NULL;
                        args[argc].val = ParseComparison(ctx);
                        argc++;
                    }
                }

                SkipWhitespace(ctx);
                if (ctx->src[ctx->pos] == ',') ctx->pos++;
                else break;
            }
        }

        if (ctx->src[ctx->pos] == ')') ctx->pos++;
        else { ctx->err = CELL_ERR_VALUE; return MakeErr(CELL_ERR_VALUE); }

        int nFuncs = (int)(sizeof(g_FuncTable) / sizeof(g_FuncTable[0]));
        for (int i = 0; i < nFuncs; i++) {
            if (strcmp(name, g_FuncTable[i].name) == 0) {
                if (argc < g_FuncTable[i].minArgs || argc > g_FuncTable[i].maxArgs) {
                    ctx->err = CELL_ERR_VALUE;
                    return MakeErr(CELL_ERR_VALUE);
                }
                Val res = g_FuncTable[i].fn(ctx, args, argc);
                if (res.err != CELL_ERR_NONE && ctx->err == CELL_ERR_NONE) ctx->err = res.err;
                return res;
            }
        }
        ctx->err = CELL_ERR_NAME;
        return MakeErr(CELL_ERR_NAME);
    }

    if (strcmp(name, "TRUE") == 0) return MakeBool(true);
    if (strcmp(name, "FALSE") == 0) return MakeBool(false);

    int col = 0, row = 0;
    int refLen = SheetParseCellRef(name, &col, &row);
    if (refLen == len) {
        return ResolveCellValue(ctx, ctx->tab, col, row);
    }

    const SheetNamedRange* nr = SheetModelFindName(ctx->wb, name);
    if (nr && ctx->wb && nr->tabIdx >= 0 && nr->tabIdx < ctx->wb->tabCount) {
        return ResolveCellValue(ctx, &ctx->wb->tabs[nr->tabIdx], nr->range.startCol, nr->range.startRow);
    }

    ctx->err = CELL_ERR_NAME;
    return MakeErr(CELL_ERR_NAME);
}

static Val ParsePrimary(EvalCtx* ctx) {
    SkipWhitespace(ctx);
    char c = ctx->src[ctx->pos];

    if (c == '"') {
        ctx->pos++;
        char buf[128];
        int bi = 0;
        while (ctx->src[ctx->pos] != '\0' && ctx->src[ctx->pos] != '"') {
            if (bi < (int)sizeof(buf) - 1) buf[bi++] = ctx->src[ctx->pos];
            ctx->pos++;
        }
        buf[bi] = '\0';
        if (ctx->src[ctx->pos] == '"') ctx->pos++;
        return MakeStr(buf);
    }

    if (c == '(') {
        ctx->pos++;
        Val v = ParseComparison(ctx);
        SkipWhitespace(ctx);
        if (ctx->src[ctx->pos] == ')') ctx->pos++;
        else ctx->err = CELL_ERR_VALUE;
        return v;
    }

    if (isdigit((unsigned char)c) || c == '.') {
        const char* start = ctx->src + ctx->pos;
        char* end = NULL;
        double val = strtod(start, &end);
        if (end == start) {
            ctx->err = CELL_ERR_VALUE;
            return MakeErr(CELL_ERR_VALUE);
        }
        ctx->pos += (int)(end - start);
        return MakeNum(val);
    }

    if (isalpha((unsigned char)c) || c == '_' || c == '$' || c == '\'') {
        return ParseIdentOrFunc(ctx);
    }

    ctx->err = CELL_ERR_VALUE;
    return MakeErr(CELL_ERR_VALUE);
}

static Val ParseUnary(EvalCtx* ctx) {
    SkipWhitespace(ctx);
    if (ctx->src[ctx->pos] == '+') {
        ctx->pos++;
        return ParseUnary(ctx);
    }
    if (ctx->src[ctx->pos] == '-') {
        ctx->pos++;
        Val v = ParseUnary(ctx);
        uint8_t e = CELL_ERR_NONE;
        double d = ValToNum(&v, &e);
        return e ? MakeErr(e) : MakeNum(-d);
    }
    return ParsePrimary(ctx);
}

static Val ParsePower(EvalCtx* ctx) {
    Val base = ParseUnary(ctx);
    SkipWhitespace(ctx);
    if (ctx->src[ctx->pos] == '^') {
        ctx->pos++;
        Val exp = ParsePower(ctx);
        uint8_t e = CELL_ERR_NONE;
        double b = ValToNum(&base, &e);
        double p = ValToNum(&exp, &e);
        return e ? MakeErr(e) : MakeNum(pow(b, p));
    }
    return base;
}

static Val ParseTerm(EvalCtx* ctx) {
    Val left = ParsePower(ctx);
    while (1) {
        SkipWhitespace(ctx);
        char op = ctx->src[ctx->pos];
        if (op == '*' || op == '/') {
            ctx->pos++;
            Val right = ParsePower(ctx);
            uint8_t e = CELL_ERR_NONE;
            double l = ValToNum(&left, &e);
            double r = ValToNum(&right, &e);
            if (e) { left = MakeErr(e); break; }
            if (op == '*') left = MakeNum(l * r);
            else {
                if (fabs(r) < 1e-12) { ctx->err = CELL_ERR_DIV0; return MakeErr(CELL_ERR_DIV0); }
                left = MakeNum(l / r);
            }
        } else break;
    }
    return left;
}

static Val ParseExpr(EvalCtx* ctx) {
    Val left = ParseTerm(ctx);
    while (1) {
        SkipWhitespace(ctx);
        char op = ctx->src[ctx->pos];
        if (op == '+' || op == '-') {
            ctx->pos++;
            Val right = ParseTerm(ctx);
            uint8_t e = CELL_ERR_NONE;
            double l = ValToNum(&left, &e);
            double r = ValToNum(&right, &e);
            if (e) { left = MakeErr(e); break; }
            left = MakeNum((op == '+') ? (l + r) : (l - r));
        } else if (op == '&') {
            ctx->pos++;
            Val right = ParseTerm(ctx);
            if (left.err != CELL_ERR_NONE) return left;
            if (right.err != CELL_ERR_NONE) return right;
            char s1[128], s2[128], out[128];
            ValToStr(&left, s1, sizeof(s1));
            ValToStr(&right, s2, sizeof(s2));
            snprintf(out, sizeof(out), "%s%s", s1, s2);
            left = MakeStr(out);
        } else break;
    }
    return left;
}

static Val ParseComparison(EvalCtx* ctx) {
    Val left = ParseExpr(ctx);
    SkipWhitespace(ctx);
    char op1 = ctx->src[ctx->pos];
    char op2 = ctx->src[ctx->pos + 1];

    int cmpType = -1;
    if (op1 == '=' && op2 == '=') { cmpType = 0; ctx->pos += 2; }
    else if (op1 == '=') { cmpType = 0; ctx->pos += 1; }
    else if ((op1 == '<' && op2 == '>') || (op1 == '!' && op2 == '=')) { cmpType = 1; ctx->pos += 2; }
    else if (op1 == '<' && op2 == '=') { cmpType = 2; ctx->pos += 2; }
    else if (op1 == '>' && op2 == '=') { cmpType = 3; ctx->pos += 2; }
    else if (op1 == '<') { cmpType = 4; ctx->pos += 1; }
    else if (op1 == '>') { cmpType = 5; ctx->pos += 1; }

    if (cmpType < 0) return left;

    Val right = ParseExpr(ctx);
    if (left.err != CELL_ERR_NONE) return left;
    if (right.err != CELL_ERR_NONE) return right;

    if (left.type == CELL_TYPE_TEXT || right.type == CELL_TYPE_TEXT) {
        char s1[128], s2[128];
        ValToStr(&left, s1, sizeof(s1));
        ValToStr(&right, s2, sizeof(s2));
        int c = StrCaseCmp(s1, s2);
        if (cmpType == 0) return MakeBool(c == 0);
        if (cmpType == 1) return MakeBool(c != 0);
        if (cmpType == 2) return MakeBool(c <= 0);
        if (cmpType == 3) return MakeBool(c >= 0);
        if (cmpType == 4) return MakeBool(c < 0);
        return MakeBool(c > 0);
    }

    uint8_t e = 0;
    double l = ValToNum(&left, &e);
    double r = ValToNum(&right, &e);
    if (e) return MakeErr(e);
    if (cmpType == 0) return MakeBool(fabs(l - r) < 1e-9);
    if (cmpType == 1) return MakeBool(fabs(l - r) >= 1e-9);
    if (cmpType == 2) return MakeBool(l <= r + 1e-9);
    if (cmpType == 3) return MakeBool(l >= r - 1e-9);
    if (cmpType == 4) return MakeBool(l < r);
    return MakeBool(l > r);
}

/* -------------------------------------------------------------
 * Public Evaluator Entrypoints
 * ------------------------------------------------------------- */

void SheetEvaluateCell(SheetTab* tab, int row, int col) {
    if (!tab || row < 0 || row >= SHEET_MAX_ROWS || col < 0 || col >= SHEET_MAX_COLS) return;

    SheetCell* cell = SheetTabGetCell(tab, row, col);
    if (!cell) {
        SetEvalState(tab, row, col, 2);
        return;
    }
    SetEvalState(tab, row, col, 1);
    cell->cachedTextW = -1;

    const char* raw = SheetCellRaw(cell);
    char dispBuf[SHEET_DISP_TEXT_LEN];

    if (raw[0] == '\0') {
        cell->type = CELL_TYPE_EMPTY;
        cell->error = CELL_ERR_NONE;
        cell->computedValue = 0.0;
        SheetStrSet(&cell->disp, "");
        SetEvalState(tab, row, col, 2);
        return;
    }

    if (raw[0] == '=') {
        cell->type = CELL_TYPE_FORMULA;
        EvalCtx ctx;
        ctx.src = raw + 1;
        ctx.pos = 0;
        ctx.wb = s_activeWorkbook;
        ctx.tab = tab;
        ctx.curRow = row;
        ctx.curCol = col;
        ctx.err = CELL_ERR_NONE;

        Val res = ParseComparison(&ctx);
        SkipWhitespace(&ctx);
        if (ctx.src[ctx.pos] != '\0' && ctx.err == CELL_ERR_NONE) {
            ctx.err = CELL_ERR_VALUE;
        }
        cell->error = (res.err != CELL_ERR_NONE) ? res.err : ctx.err;
        cell->computedValue = res.num;

        if (cell->error == CELL_ERR_DIV0) snprintf(dispBuf, sizeof(dispBuf), "#DIV/0!");
        else if (cell->error == CELL_ERR_CYCLE) snprintf(dispBuf, sizeof(dispBuf), "#CYCLE!");
        else if (cell->error == CELL_ERR_REF) snprintf(dispBuf, sizeof(dispBuf), "#REF!");
        else if (cell->error == CELL_ERR_NAME) snprintf(dispBuf, sizeof(dispBuf), "#NAME?");
        else if (cell->error == CELL_ERR_NA) snprintf(dispBuf, sizeof(dispBuf), "#N/A");
        else if (cell->error != CELL_ERR_NONE) snprintf(dispBuf, sizeof(dispBuf), "#VALUE!");
        else if (res.type == CELL_TYPE_SPARKLINE) {
            cell->type = CELL_TYPE_SPARKLINE;
            strncpy(dispBuf, res.str, sizeof(dispBuf) - 1);
            dispBuf[sizeof(dispBuf) - 1] = '\0';
        } else if (res.type == CELL_TYPE_TEXT || res.type == CELL_TYPE_BOOL) {
            strncpy(dispBuf, res.str, sizeof(dispBuf) - 1);
            dispBuf[sizeof(dispBuf) - 1] = '\0';
        } else {
            SheetFormatCellValueEx(res.num, cell->numFmt, cell->decPlaces, dispBuf, sizeof(dispBuf));
        }

        SheetStrSet(&cell->disp, dispBuf);
        SetEvalState(tab, row, col, 2);
        return;
    }

    char* endPtr = NULL;
    double numVal = strtod(raw, &endPtr);
    if (endPtr != raw && *endPtr == '\0') {
        cell->type = CELL_TYPE_NUMBER;
        cell->error = CELL_ERR_NONE;
        cell->computedValue = numVal;
        SheetFormatCellValueEx(numVal, cell->numFmt, cell->decPlaces, dispBuf, sizeof(dispBuf));
        SheetStrSet(&cell->disp, dispBuf);
    } else {
        cell->type = CELL_TYPE_TEXT;
        cell->error = CELL_ERR_NONE;
        cell->computedValue = 0.0;
        SheetStrSet(&cell->disp, raw);
    }

    SetEvalState(tab, row, col, 2);
}

void SheetEvaluateAll(SheetTab* tab) {
    if (!tab) return;

    int maxR = tab->maxUsedRow;
    int maxC = tab->maxUsedCol;
    if (maxR < 0 || maxC < 0) return;
    if (maxR >= SHEET_MAX_ROWS) maxR = SHEET_MAX_ROWS - 1;
    if (maxC >= SHEET_MAX_COLS) maxC = SHEET_MAX_COLS - 1;

    s_evalStateTab = tab;
    size_t rowBytes = (size_t)((maxC >> 2) + 1);
    for (int r = 0; r <= maxR; r++) {
        memset(s_evalState[r], 0, rowBytes);
    }

    for (int r = 0; r <= maxR; r++) {
        for (int c = 0; c <= maxC; c++) {
            if (GetEvalState(tab, r, c) == 0) {
                SheetCell* cell = SheetTabGetCell(tab, r, c);
                if (cell && SheetCellRaw(cell)[0] != '\0') {
                    SheetEvaluateCell(tab, r, c);
                } else {
                    SetEvalState(tab, r, c, 2);
                }
            }
        }
    }
    s_evalStateTab = NULL;
}

void SheetEvaluateWorkbook(SheetWorkbook* wb) {
    if (!wb) return;
    s_activeWorkbook = wb;
    for (int t = 0; t < wb->tabCount; t++) {
        SheetEvaluateAll(&wb->tabs[t]);
    }
}

void SheetComputeStats(SheetTab* tab, const SheetRange* range, SheetStats* outStats) {
    if (!tab || !range || !outStats) return;

    outStats->sum = 0.0;
    outStats->avg = 0.0;
    outStats->min = 0.0;
    outStats->max = 0.0;
    outStats->count = 0;
    outStats->numCount = 0;

    bool firstNum = true;
    for (int r = range->startRow; r <= range->endRow; r++) {
        for (int c = range->startCol; c <= range->endCol; c++) {
            SheetCell* cell = SheetTabGetCell(tab, r, c);
            if (cell && SheetCellRaw(cell)[0] != '\0') {
                outStats->count++;
                if (cell->type == CELL_TYPE_NUMBER || (cell->type == CELL_TYPE_FORMULA && cell->error == CELL_ERR_NONE)) {
                    double val = cell->computedValue;
                    outStats->sum += val;
                    outStats->numCount++;
                    if (firstNum) {
                        outStats->min = val;
                        outStats->max = val;
                        firstNum = false;
                    } else {
                        if (val < outStats->min) outStats->min = val;
                        if (val > outStats->max) outStats->max = val;
                    }
                }
            }
        }
    }

    if (outStats->numCount > 0) {
        outStats->avg = outStats->sum / (double)outStats->numCount;
    }
}

bool SheetEvalGoalSeek(SheetWorkbook* wb, int targetCol, int targetRow,
                       double targetVal, int inputCol, int inputRow) {
    SheetTab* tab = SheetModelGetActiveTab(wb);
    if (!tab) return false;
    SheetCell* tCell = SheetTabGetCell(tab, targetRow, targetCol);
    if (!tCell || SheetCellRaw(tCell)[0] != '=') return false;

    SheetRange undoRng = { inputCol, inputRow, inputCol, inputRow };
    SheetModelPushUndo(wb, &undoRng);

    SheetCell* iCell = SheetTabGetOrCreateCell(tab, inputRow, inputCol);
    if (!iCell) return false;

    double x0 = (iCell->type == CELL_TYPE_NUMBER) ? iCell->computedValue : 1.0;
    double x1 = (fabs(x0) > 1e-6) ? (x0 * 1.05) : 1.0;

    auto evalAt = [&](double x) -> double {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.10g", x);
        SheetStrSet(&iCell->raw, buf);
        iCell->type = CELL_TYPE_NUMBER;
        iCell->computedValue = x;
        SheetEvaluateWorkbook(wb);
        return tCell->computedValue - targetVal;
    };

    double f0 = evalAt(x0);
    if (fabs(f0) < 1e-6) return true;
    double f1 = evalAt(x1);

    for (int iter = 0; iter < 50; iter++) {
        if (fabs(f1) < 1e-6) return true;
        double denom = f1 - f0;
        double x2;
        if (fabs(denom) < 1e-12) {
            x2 = x1 + (f1 > 0 ? -1.0 : 1.0);
        } else {
            x2 = x1 - f1 * (x1 - x0) / denom;
        }
        if (isnan(x2) || isinf(x2)) break;
        x0 = x1; f0 = f1;
        x1 = x2; f1 = evalAt(x1);
    }
    return fabs(f1) < 1e-3;
}
