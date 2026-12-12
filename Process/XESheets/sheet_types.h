/**
 * @file sheet_types.h
 * @brief Core types, constants, and limits for XESheets spreadsheet application
 */

#ifndef __SHEET_TYPES_H__
#define __SHEET_TYPES_H__

#include <stdint.h>
#include <stdbool.h>

#define SHEET_MAX_COLS        702  /* Columns A to ZZ */
#define SHEET_MAX_ROWS        1024 /* Rows 1 to 1024 */
#define SHEET_TILE_SHIFT      4    /* 16x16 cells per sparse tile */
#define SHEET_TILE_DIM        (1 << SHEET_TILE_SHIFT)
#define SHEET_TILE_MASK       (SHEET_TILE_DIM - 1)
#define SHEET_MAX_TABS        8    /* Up to 8 multi-sheet tabs */
#define SHEET_TAB_NAME_LEN    32
#define SHEET_CELL_TEXT_LEN   256  /* Editing / formula input limit */
#define SHEET_DISP_TEXT_LEN   128
#define SHEET_SSO_LEN         24
#define SHEET_PATH_MAX        128

/* Default Grid Layout */
#define SHEET_DEFAULT_COL_W   72
#define SHEET_DEFAULT_ROW_H   22
#define SHEET_ROW_HEADER_W    44
#define SHEET_COL_HEADER_H    22

/* Cell Types */
enum CellType {
    CELL_TYPE_EMPTY = 0,
    CELL_TYPE_TEXT,
    CELL_TYPE_NUMBER,
    CELL_TYPE_FORMULA,
    CELL_TYPE_BOOL,
    CELL_TYPE_SPARKLINE
};

/* Cell Errors */
enum CellError {
    CELL_ERR_NONE = 0,
    CELL_ERR_DIV0,   /* #DIV/0! */
    CELL_ERR_VALUE,  /* #VALUE! */
    CELL_ERR_NAME,   /* #NAME? */
    CELL_ERR_CYCLE,  /* #CYCLE! */
    CELL_ERR_REF,    /* #REF! */
    CELL_ERR_NA      /* #N/A */
};

/* Formatting Flags */
#define CELL_FMT_BOLD         (1 << 0)
#define CELL_FMT_ALIGN_LEFT   (0)
#define CELL_FMT_ALIGN_CENTER (1 << 1)
#define CELL_FMT_ALIGN_RIGHT  (1 << 2)
#define CELL_FMT_ITALIC       (1 << 3)
#define CELL_FMT_UNDERLINE    (1 << 4)
#define CELL_FMT_STRIKE       (1 << 5)
#define CELL_FMT_WRAP         (1 << 6)

/* Border Bitmask */
#define CELL_BORDER_TOP       (1 << 0)
#define CELL_BORDER_RIGHT     (1 << 1)
#define CELL_BORDER_BOTTOM    (1 << 2)
#define CELL_BORDER_LEFT      (1 << 3)
#define CELL_BORDER_DOUBLE_B  (1 << 4)

/* Number Display Formats */
enum CellNumFormat {
    NUM_FMT_GENERAL = 0,
    NUM_FMT_DECIMAL2,     /* 0.00 */
    NUM_FMT_THOUSANDS,    /* #,##0 */
    NUM_FMT_PERCENT,      /* 0.0% */
    NUM_FMT_CURRENCY_INR, /* Rs #,##0.00 */
    NUM_FMT_CURRENCY_USD, /* $#,##0.00 */
    NUM_FMT_DATE_ISO,     /* YYYY-MM-DD */
    NUM_FMT_SCIENTIFIC,   /* 0.00E+00 */
    NUM_FMT_ACCOUNTING,   /* #,##0.00 with (neg) */
    NUM_FMT_COMMA_DEC     /* #,##0.00 */
};

/* Small-String-Optimized String */
typedef struct _SheetStr {
    char inlineBuf[SHEET_SSO_LEN];
    char* heap;
    uint16_t len;
    uint16_t cap;
} SheetStr;

/* Typed Evaluation Result */
typedef struct _SheetValue {
    uint8_t valType; /* CellType / VAL_* */
    uint8_t error;   /* CellError */
    double numVal;
    SheetStr strVal;
} SheetValue;

/* Single Spreadsheet Cell */
typedef struct _SheetCell {
    SheetStr raw;
    SheetStr disp;
    double computedValue;
    uint8_t type;
    uint8_t error;
    uint16_t format;
    uint8_t numFmt;
    uint8_t borders;
    uint8_t fontSize; /* 0 = default 13px */
    uint8_t decPlaces; /* 0 = auto, else decPlaces-1 (0..6) */
    int16_t cachedTextW;
    uint32_t bgColor;
    uint32_t textColor;
    uint32_t borderColor;
    int16_t mergeId; /* -1 if not merged */
} SheetCell;

/* 16x16 Sparse Tile */
typedef struct _SheetTile {
    uint32_t key; /* (tileRow << 16) | tileCol */
    SheetCell cells[SHEET_TILE_DIM][SHEET_TILE_DIM];
} SheetTile;

/* Merge Region */
typedef struct _SheetMerge {
    int startCol;
    int startRow;
    int endCol;
    int endRow;
    bool active;
} SheetMerge;

/* Cell Selection / Coordinate Pair */
typedef struct _SheetCoord {
    int col; /* 0 .. SHEET_MAX_COLS - 1 */
    int row; /* 0 .. SHEET_MAX_ROWS - 1 */
} SheetCoord;

/* Range Selection */
typedef struct _SheetRange {
    int startCol;
    int startRow;
    int endCol;
    int endRow;
} SheetRange;

/* Conditional Formatting Rule */
enum CondRuleOp {
    COND_OP_GT = 0,
    COND_OP_LT,
    COND_OP_EQ,
    COND_OP_CONTAINS,
    COND_OP_DATABAR
};

typedef struct _SheetCondRule {
    SheetRange range;
    uint8_t op;
    double val;
    double maxVal;
    char text[32];
    uint32_t bgColor;
    uint32_t textColor;
    bool active;
} SheetCondRule;

/* Embedded Floating Chart */
enum SheetChartType {
    CHART_TYPE_COLUMN = 0,
    CHART_TYPE_LINE,
    CHART_TYPE_PIE
};

typedef struct _SheetChart {
    bool active;
    uint8_t type;
    SheetRange range;
    int x;
    int y;
    int w;
    int h;
    char title[32];
} SheetChart;

/* Data Validation Dropdown Rule */
typedef struct _SheetValRule {
    SheetRange range;
    char options[128];
    bool active;
} SheetValRule;

/* Single Sheet Tab */
typedef struct _SheetTab {
    char name[SHEET_TAB_NAME_LEN];
    SheetTile** tiles;
    int tileCap;
    int tileCount;
    int16_t colWidths[SHEET_MAX_COLS];
    int16_t rowHeights[SHEET_MAX_ROWS];
    uint8_t rowHidden[(SHEET_MAX_ROWS + 7) / 8];
    uint8_t colHidden[(SHEET_MAX_COLS + 7) / 8];
    int freezeRow;
    int freezeCol;
    int maxUsedRow;
    int maxUsedCol;
    int formulaCount;
    SheetMerge merges[32];
    int mergeCount;
    SheetCondRule condRules[16];
    int condRuleCount;
    SheetValRule valRules[16];
    int valRuleCount;
    SheetChart charts[4];
    int chartCount;
    bool filterActive;
    int filterCol;
    uint32_t tabColor;
    bool hideGridlines;
} SheetTab;

/* Named Range */
#define SHEET_MAX_NAMES 32
typedef struct _SheetNamedRange {
    char name[32];
    int tabIdx;
    SheetRange range;
    bool active;
} SheetNamedRange;

/* Multi-Tab Workbook */
typedef struct _SheetWorkbook {
    SheetTab tabs[SHEET_MAX_TABS];
    int tabCount;
    int activeTab;
    char filepath[SHEET_PATH_MAX];
    bool isDirty;
    SheetNamedRange names[SHEET_MAX_NAMES];
    int nameCount;
} SheetWorkbook;

/* Calculation Summary Statistics */
typedef struct _SheetStats {
    double sum;
    double avg;
    double min;
    double max;
    int count;
    int numCount;
} SheetStats;

#endif /* __SHEET_TYPES_H__ */
