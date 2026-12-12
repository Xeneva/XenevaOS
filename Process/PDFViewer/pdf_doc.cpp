/**
 * @file pdf_doc.cpp
 * @brief Lightweight PDF 1.4 parser and display-list builder for XenevaOS PDFViewer
 */

#include "pdf_doc.h"
#include <sys/_kefile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int objNum;
    const char* start;
    size_t len;
} PdfObjSpan;

static uint8_t* ReadWholeFile(const char* filepath, size_t* outSize) {
    if (!filepath || !filepath[0]) return NULL;
    int fd = _KeOpenFile((char*)filepath, FILE_OPEN_READ_ONLY);
    if (fd < 0) return NULL;
    size_t cap = 1048576;
    uint8_t* buf = (uint8_t*)malloc(cap);
    if (!buf) { _KeCloseFile(fd); return NULL; }
    int got = _KeReadFile(fd, buf, cap - 1);
    _KeCloseFile(fd);
    if (got <= 0) {
        free(buf);
        return NULL;
    }
    buf[got] = '\0';
    if (outSize) *outSize = (size_t)got;
    return buf;
}

static void AddPageOp(PdfPage* pg, const PdfDrawOp* op) {
    if (!pg || !op) return;
    if (pg->opCount >= pg->opCap) {
        int newCap = pg->opCap ? pg->opCap * 2 : 128;
        PdfDrawOp* nb = (PdfDrawOp*)malloc((size_t)newCap * sizeof(PdfDrawOp));
        if (!nb) return;
        if (pg->ops && pg->opCount > 0) {
            memcpy(nb, pg->ops, (size_t)pg->opCount * sizeof(PdfDrawOp));
        }
        if (pg->ops) free(pg->ops);
        pg->ops = nb;
        pg->opCap = newCap;
    }
    pg->ops[pg->opCount++] = *op;
}

static const PdfObjSpan* FindObj(const PdfObjSpan* objs, int cnt, int num) {
    for (int i = 0; i < cnt; i++) {
        if (objs[i].objNum == num) return &objs[i];
    }
    return NULL;
}

static const char* FindInSpan(const char* hay, size_t len, const char* needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || len < nlen) return NULL;
    for (size_t i = 0; i <= len - nlen; i++) {
        if (memcmp(hay + i, needle, nlen) == 0) return hay + i;
    }
    return NULL;
}

static uint32_t RgbToArgb(double r, double g, double b) {
    int ir = (int)(r * 255.0 + 0.5);
    int ig = (int)(g * 255.0 + 0.5);
    int ib = (int)(b * 255.0 + 0.5);
    if (ir < 0) ir = 0; if (ir > 255) ir = 255;
    if (ig < 0) ig = 0; if (ig > 255) ig = 255;
    if (ib < 0) ib = 0; if (ib > 255) ib = 255;
    return 0xFF000000u | ((uint32_t)ir << 16) | ((uint32_t)ig << 8) | (uint32_t)ib;
}

static void ParseContentStream(PdfPage* pg, const char* st, size_t len, bool isCompressed, PdfDocument* doc) {
    if (isCompressed) {
        doc->hasUnsupportedStreams = true;
        PdfDrawOp op;
        memset(&op, 0, sizeof(op));
        op.type = PDF_OP_TEXT;
        op.x = 40.0; op.y = 60.0; op.fontSize = 12.0; op.color = 0xFFD93025;
        snprintf(op.text, sizeof(op.text), "[Compressed FlateDecode stream - not supported]");
        AddPageOp(pg, &op);
        return;
    }

    double nums[16];
    int nCnt = 0;
    uint32_t fillCol = 0xFF000000;
    uint32_t strokeCol = 0xFF000000;
    bool hasRect = false;
    double rx = 0, ry = 0, rw = 0, rh = 0;
    double pathX = 0, pathY = 0;
    bool hasLine = false;
    double lx1 = 0, ly1 = 0, lx2 = 0, ly2 = 0;

    bool inText = false;
    double tx = 0, ty = 0, fontSize = 11.0;
    bool fontBold = false;
    char curFont[32] = "/F1";
    char textBuf[160] = {0};
    bool hasText = false;

    size_t i = 0;
    while (i < len) {
        char ch = st[i];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') { i++; continue; }
        if (ch == '%') {
            while (i < len && st[i] != '\n' && st[i] != '\r') i++;
            continue;
        }
        if (ch == '(') {
            i++;
            int ti = 0;
            int depth = 1;
            while (i < len && depth > 0) {
                char c = st[i++];
                if (c == '\\' && i < len) {
                    char esc = st[i++];
                    if (esc == 'n') c = '\n';
                    else if (esc == 'r') c = '\r';
                    else if (esc == 't') c = '\t';
                    else c = esc;
                } else if (c == '(') {
                    depth++;
                } else if (c == ')') {
                    depth--;
                    if (depth == 0) break;
                }
                if (ti < (int)sizeof(textBuf) - 1) textBuf[ti++] = c;
            }
            textBuf[ti] = '\0';
            hasText = true;
            continue;
        }
        if (ch == '[' || ch == ']') { i++; continue; }

        if (ch == '/') {
            char nm[32];
            int ni = 0;
            while (i < len && st[i] != ' ' && st[i] != '\t' && st[i] != '\r' && st[i] != '\n' &&
                   st[i] != '/' && st[i] != '(' && st[i] != '[') {
                if (ni < 31) nm[ni++] = st[i];
                i++;
            }
            nm[ni] = '\0';
            if (ni == 0) { i++; continue; }
            strncpy(curFont, nm, sizeof(curFont) - 1);
            curFont[sizeof(curFont) - 1] = '\0';
            continue;
        }

        if ((ch >= '0' && ch <= '9') || ch == '-' || ch == '+' || ch == '.') {
            char nb[32];
            int ni = 0;
            while (i < len && ((st[i] >= '0' && st[i] <= '9') || st[i] == '-' || st[i] == '+' || st[i] == '.')) {
                if (ni < 31) nb[ni++] = st[i];
                i++;
            }
            nb[ni] = '\0';
            if (nCnt < 16) nums[nCnt++] = strtod(nb, NULL);
            continue;
        }

        /* Operator token */
        char op[32];
        int oi = 0;
        while (i < len && ((st[i] >= 'A' && st[i] <= 'Z') || (st[i] >= 'a' && st[i] <= 'z') ||
                           (st[i] >= '0' && st[i] <= '9') || st[i] == '*' || st[i] == '\'')) {
            if (oi < 31) op[oi++] = st[i];
            i++;
        }
        op[oi] = '\0';
        if (oi == 0) { i++; continue; }

        if (strcmp(op, "rg") == 0 && nCnt >= 3) {
            fillCol = RgbToArgb(nums[nCnt - 3], nums[nCnt - 2], nums[nCnt - 1]);
        } else if (strcmp(op, "RG") == 0 && nCnt >= 3) {
            strokeCol = RgbToArgb(nums[nCnt - 3], nums[nCnt - 2], nums[nCnt - 1]);
        } else if (strcmp(op, "g") == 0 && nCnt >= 1) {
            fillCol = RgbToArgb(nums[nCnt - 1], nums[nCnt - 1], nums[nCnt - 1]);
        } else if (strcmp(op, "G") == 0 && nCnt >= 1) {
            strokeCol = RgbToArgb(nums[nCnt - 1], nums[nCnt - 1], nums[nCnt - 1]);
        } else if (strcmp(op, "re") == 0 && nCnt >= 4) {
            rx = nums[nCnt - 4]; ry = nums[nCnt - 3]; rw = nums[nCnt - 2]; rh = nums[nCnt - 1];
            hasRect = true;
        } else if (strcmp(op, "m") == 0 && nCnt >= 2) {
            pathX = nums[nCnt - 2]; pathY = nums[nCnt - 1];
        } else if (strcmp(op, "l") == 0 && nCnt >= 2) {
            lx1 = pathX; ly1 = pathY;
            lx2 = nums[nCnt - 2]; ly2 = nums[nCnt - 1];
            pathX = lx2; pathY = ly2;
            hasLine = true;
        } else if (strcmp(op, "f") == 0 || strcmp(op, "F") == 0 || strcmp(op, "S") == 0 ||
                   strcmp(op, "s") == 0 || strcmp(op, "B") == 0 || strcmp(op, "b") == 0) {
            if (hasRect) {
                bool doFill = (op[0] == 'f' || op[0] == 'F' || op[0] == 'B' || op[0] == 'b');
                bool doStroke = (op[0] == 'S' || op[0] == 's' || op[0] == 'B' || op[0] == 'b');
                if (doFill) {
                    PdfDrawOp d; memset(&d, 0, sizeof(d));
                    d.type = PDF_OP_FILL_RECT;
                    d.x = rx; d.y = pg->heightPt - ry - rh; d.w = rw; d.h = rh;
                    d.color = fillCol;
                    AddPageOp(pg, &d);
                }
                if (doStroke) {
                    PdfDrawOp d; memset(&d, 0, sizeof(d));
                    d.type = PDF_OP_STROKE_RECT;
                    d.x = rx; d.y = pg->heightPt - ry - rh; d.w = rw; d.h = rh;
                    d.color = strokeCol;
                    AddPageOp(pg, &d);
                }
                hasRect = false;
            }
            if (hasLine) {
                PdfDrawOp d; memset(&d, 0, sizeof(d));
                d.type = PDF_OP_LINE;
                d.x = lx1; d.y = pg->heightPt - ly1;
                d.w = lx2; d.h = pg->heightPt - ly2;
                d.color = strokeCol;
                AddPageOp(pg, &d);
                hasLine = false;
            }
        } else if (strcmp(op, "BT") == 0) {
            inText = true;
            tx = 0; ty = 0;
        } else if (strcmp(op, "ET") == 0) {
            inText = false;
        } else if (strcmp(op, "Tf") == 0 && nCnt >= 1) {
            fontSize = nums[nCnt - 1];
            fontBold = (strcmp(curFont, "/F2") == 0 || strstr(curFont, "Bold") != NULL);
        } else if ((strcmp(op, "Td") == 0 || strcmp(op, "TD") == 0) && nCnt >= 2) {
            tx += nums[nCnt - 2];
            ty += nums[nCnt - 1];
        } else if (strcmp(op, "Tm") == 0 && nCnt >= 6) {
            tx = nums[nCnt - 2];
            ty = nums[nCnt - 1];
        } else if ((strcmp(op, "Tj") == 0 || strcmp(op, "TJ") == 0) && inText && hasText) {
            PdfDrawOp d; memset(&d, 0, sizeof(d));
            d.type = PDF_OP_TEXT;
            d.x = tx;
            d.y = pg->heightPt - ty;
            d.fontSize = fontSize;
            d.bold = fontBold;
            d.color = fillCol;
            strncpy(d.text, textBuf, sizeof(d.text) - 1);
            d.text[sizeof(d.text) - 1] = '\0';
            AddPageOp(pg, &d);
            hasText = false;
        }

        nCnt = 0;
    }
}

bool PdfDocLoad(PdfDocument* doc, const char* filepath) {
    if (!doc || !filepath || !filepath[0]) return false;
    PdfDocDestroy(doc);
    memset(doc, 0, sizeof(PdfDocument));

    size_t sz = 0;
    uint8_t* raw = ReadWholeFile(filepath, &sz);
    if (!raw) return false;
    const char* data = (const char*)raw;

    if (sz < 8 || memcmp(data, "%PDF-", 5) != 0) {
        free(raw);
        return false;
    }

    PdfObjSpan objs[512];
    int objCount = 0;
    size_t pos = 0;
    while (pos < sz && objCount < 512) {
        const char* p = data + pos;
        if (*p >= '0' && *p <= '9' && (pos == 0 || data[pos - 1] == '\n' || data[pos - 1] == '\r')) {
            char* ep = NULL;
            long onum = strtol(p, &ep, 10);
            if (ep > p && *ep == ' ') {
                long ogen = strtol(ep + 1, &ep, 10);
                (void)ogen;
                if (ep && memcmp(ep, " obj", 4) == 0) {
                    const char* body = ep + 4;
                    const char* endp = FindInSpan(body, sz - (size_t)(body - data), "endobj");
                    if (endp) {
                        objs[objCount].objNum = (int)onum;
                        objs[objCount].start = body;
                        objs[objCount].len = (size_t)(endp - body);
                        objCount++;
                        pos = (size_t)(endp - data) + 6;
                        continue;
                    }
                }
            }
        }
        pos++;
    }

    /* Collect all /Type /Page objects */
    for (int i = 0; i < objCount && doc->pageCount < PDF_MAX_PAGES; i++) {
        const char* tp = FindInSpan(objs[i].start, objs[i].len, "/Type");
        if (!tp) continue;
        const char* pgTok = FindInSpan(objs[i].start, objs[i].len, "/Page");
        if (!pgTok) continue;
        if (pgTok[5] == 's') continue; /* Skip /Pages */

        PdfPage* pg = &doc->pages[doc->pageCount++];
        pg->widthPt = 612.0;
        pg->heightPt = 792.0;

        const char* mb = FindInSpan(objs[i].start, objs[i].len, "/MediaBox");
        if (mb) {
            const char* br = FindInSpan(mb, objs[i].len - (size_t)(mb - objs[i].start), "[");
            if (br) {
                char* ep = (char*)(br + 1);
                while (*ep == ' ' || *ep == '\t') ep++;
                double x0 = strtod(ep, &ep);
                while (*ep == ' ' || *ep == '\t') ep++;
                double y0 = strtod(ep, &ep);
                while (*ep == ' ' || *ep == '\t') ep++;
                double x1 = strtod(ep, &ep);
                while (*ep == ' ' || *ep == '\t') ep++;
                double y1 = strtod(ep, &ep);
                if (x1 > x0 && y1 > y0) {
                    pg->widthPt = x1 - x0;
                    pg->heightPt = y1 - y0;
                }
            }
        }

        const char* ct = FindInSpan(objs[i].start, objs[i].len, "/Contents");
        if (ct) {
            const char* cp = ct + 9;
            while (*cp == ' ' || *cp == '\t' || *cp == '[') cp++;
            int cObj = (int)strtol(cp, NULL, 10);
            if (cObj > 0) {
                const PdfObjSpan* cs = FindObj(objs, objCount, cObj);
                if (cs) {
                    bool isComp = (FindInSpan(cs->start, cs->len, "/FlateDecode") != NULL);
                    const char* stStart = FindInSpan(cs->start, cs->len, "stream");
                    if (stStart) {
                        stStart += 6;
                        if (*stStart == '\r') stStart++;
                        if (*stStart == '\n') stStart++;
                        const char* stEnd = FindInSpan(stStart, cs->len - (size_t)(stStart - cs->start), "endstream");
                        if (stEnd && stEnd >= stStart) {
                            ParseContentStream(pg, stStart, (size_t)(stEnd - stStart), isComp, doc);
                        }
                    }
                }
            }
        }
    }

    free(raw);
    strncpy(doc->filepath, filepath, sizeof(doc->filepath) - 1);
    doc->filepath[sizeof(doc->filepath) - 1] = '\0';
    doc->loaded = (doc->pageCount > 0);
    return doc->loaded;
}

void PdfDocDestroy(PdfDocument* doc) {
    if (!doc) return;
    for (int i = 0; i < doc->pageCount; i++) {
        if (doc->pages[i].ops) {
            free(doc->pages[i].ops);
            doc->pages[i].ops = NULL;
        }
        doc->pages[i].opCount = 0;
        doc->pages[i].opCap = 0;
    }
    doc->pageCount = 0;
    doc->loaded = false;
}
