/**
 * @file pdf_doc.h
 * @brief Lightweight PDF 1.4 parser and display-list builder for XenevaOS PDFViewer
 */

#ifndef __PDF_DOC_H__
#define __PDF_DOC_H__

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PDF_MAX_PAGES 64

enum PdfDrawOpType {
    PDF_OP_FILL_RECT = 0,
    PDF_OP_STROKE_RECT,
    PDF_OP_LINE,
    PDF_OP_TEXT
};

typedef struct _PdfDrawOp {
    uint8_t type;
    double x, y, w, h;   /* In PDF user-space points (top-down converted during parse) */
    uint32_t color;      /* 0xAARRGGBB */
    double fontSize;
    bool bold;
    char text[160];
} PdfDrawOp;

typedef struct _PdfPage {
    double widthPt;
    double heightPt;
    PdfDrawOp* ops;
    int opCount;
    int opCap;
} PdfPage;

typedef struct _PdfDocument {
    PdfPage pages[PDF_MAX_PAGES];
    int pageCount;
    char filepath[256];
    bool loaded;
    bool hasUnsupportedStreams;
} PdfDocument;

bool PdfDocLoad(PdfDocument* doc, const char* filepath);
void PdfDocDestroy(PdfDocument* doc);

#ifdef __cplusplus
}
#endif

#endif /* __PDF_DOC_H__ */
