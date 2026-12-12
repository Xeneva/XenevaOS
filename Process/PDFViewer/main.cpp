/**
 * @file main.cpp
 * @brief Native XenevaOS PDF Viewer application (/pdfview.exe)
 */

#include <stdint.h>
#include <_xeneva.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/iocodes.h>
#include <chitralekha.h>
#include <draw.h>
#include <font.h>
#include <keycode.h>
#include <widgets/window.h>
#include "pdf_doc.h"

#define COLOR_TB_BG      0xFFF8F9FA
#define COLOR_TB_BORDER  0xFFDADCE0
#define COLOR_BACKDROP   0xFFE8EAED
#define COLOR_ACCENT     0xFF107C41

static ChitralekhaApp* g_App = NULL;
static ChWindow* g_Win = NULL;
static ChFont* g_Font = NULL;
static PdfDocument g_Doc;
static int g_CurPage = 0;
static int g_ZoomPct = 90;
static int g_ScrollX = 0;
static int g_ScrollY = 0;
static bool g_PromptOpen = false;
static char g_PromptBuf[256] = "/sheet/REPORT.PDF";
static int g_PromptCursor = 17;
static char g_Status[96] = "Ready";

static ChWidget g_Toolbar;
static ChWidget g_Canvas;

static void RepaintAll(void) {
    if (!g_Win) return;
    if (g_Toolbar.ChPaintHandler) g_Toolbar.ChPaintHandler(&g_Toolbar, g_Win);
    if (g_Canvas.ChPaintHandler) g_Canvas.ChPaintHandler(&g_Canvas, g_Win);
    ChWindowUpdate(g_Win, 0, 26, g_Win->info->width, g_Win->info->height - 26, 0, 1);
}

static void LoadPdfOnly(const char* path) {
    if (PdfDocLoad(&g_Doc, path)) {
        g_CurPage = 0;
        g_ScrollX = 0;
        g_ScrollY = 0;
        snprintf(g_Status, sizeof(g_Status), "Loaded %s (%d pg, %d ops)",
                 g_Doc.filepath, g_Doc.pageCount, g_Doc.pageCount > 0 ? g_Doc.pages[0].opCount : 0);
    } else {
        snprintf(g_Status, sizeof(g_Status), "Failed to open %s", path ? path : "");
    }
}

static void OpenPdfPath(const char* path) {
    LoadPdfOnly(path);
    RepaintAll();
}

static void ToolbarPaint(ChWidget* wid, ChWindow* win) {
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, COLOR_TB_BG);
    ChDrawHorizontalLine(win->canv, wid->x, wid->y + wid->h - 1, wid->w, COLOR_TB_BORDER);

    ChFontSetSize(g_Font, 12);
    struct { int x; int w; const char* lbl; } btns[] = {
        { 8,   46, "Open" },
        { 60,  44, "Prev" },
        { 110, 44, "Next" },
        { 164, 26, "-" },
        { 194, 26, "+" }
    };
    for (int i = 0; i < 5; i++) {
        ChDrawRect(win->canv, btns[i].x, wid->y + 4, btns[i].w, 24, 0xFFFFFFFF);
        ChDrawRectUnfilled(win->canv, btns[i].x, wid->y + 4, btns[i].w, 24, COLOR_TB_BORDER);
        int tw = (int)ChFontGetWidth(g_Font, (char*)btns[i].lbl);
        ChFontDrawText(win->canv, g_Font, (char*)btns[i].lbl,
                       btns[i].x + (btns[i].w - tw) / 2, wid->y + 20, 12, 0xFF3C4043);
    }

    char info[64];
    if (g_PromptOpen) {
        snprintf(info, sizeof(info), "Path: %s", g_PromptBuf);
        ChDrawRect(win->canv, 232, wid->y + 4, wid->w - 240, 24, 0xFFFFFDE7);
        ChDrawRectUnfilled(win->canv, 232, wid->y + 4, wid->w - 240, 24, COLOR_ACCENT);
        ChRect cl = {236, wid->y + 4, wid->w - 248, 24};
        ChFontDrawTextClipped(win->canv, g_Font, info, 238, wid->y + 20, 0xFF202124, &cl);
    } else {
        snprintf(info, sizeof(info), "Page %d/%d   %d%%   %s",
                 g_Doc.pageCount > 0 ? g_CurPage + 1 : 0, g_Doc.pageCount, g_ZoomPct, g_Status);
        ChRect cl = {232, wid->y + 4, wid->w - 240, 24};
        ChFontDrawTextClipped(win->canv, g_Font, info, 234, wid->y + 20, 0xFF5F6368, &cl);
    }
}

static void ToolbarMouse(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    (void)wid; (void)y;
    if (button != 1 || !win || !win->info) return;
    int rx = x - win->info->x;
    if (rx >= 8 && rx < 54) {
        g_PromptOpen = !g_PromptOpen;
        if (g_Doc.filepath[0]) {
            strncpy(g_PromptBuf, g_Doc.filepath, sizeof(g_PromptBuf) - 1);
            g_PromptBuf[sizeof(g_PromptBuf) - 1] = '\0';
        }
        g_PromptCursor = (int)strlen(g_PromptBuf);
        RepaintAll();
    } else if (rx >= 60 && rx < 104) {
        if (g_CurPage > 0) { g_CurPage--; g_ScrollY = 0; RepaintAll(); }
    } else if (rx >= 110 && rx < 154) {
        if (g_CurPage + 1 < g_Doc.pageCount) { g_CurPage++; g_ScrollY = 0; RepaintAll(); }
    } else if (rx >= 164 && rx < 190) {
        if (g_ZoomPct > 50) { g_ZoomPct -= 15; RepaintAll(); }
    } else if (rx >= 194 && rx < 220) {
        if (g_ZoomPct < 200) { g_ZoomPct += 15; RepaintAll(); }
    }
}

static void CanvasPaint(ChWidget* wid, ChWindow* win) {
    ChDrawRect(win->canv, wid->x, wid->y, wid->w, wid->h, COLOR_BACKDROP);
    if (!g_Doc.loaded || g_CurPage < 0 || g_CurPage >= g_Doc.pageCount) {
        ChFontSetSize(g_Font, 14);
        ChFontDrawText(win->canv, g_Font, (char*)"No PDF loaded. Click Open to load a .pdf file.",
                       wid->x + 32, wid->y + 60, 14, 0xFF5F6368);
        return;
    }

    PdfPage* pg = &g_Doc.pages[g_CurPage];
    double scale = (double)g_ZoomPct / 100.0;
    int pw = (int)(pg->widthPt * scale);
    int ph = (int)(pg->heightPt * scale);

    int ox = wid->x + (wid->w > pw ? (wid->w - pw) / 2 : 16) - g_ScrollX;
    int oy = wid->y + 16 - g_ScrollY;

    /* Page paper shadow & sheet */
    ChRect clip = {wid->x, wid->y, wid->w, wid->h};
    if (ox + 3 >= 0 && oy + 3 >= 0 && pw > 0 && ph > 0) ChDrawRectClipped(win->canv, (unsigned)(ox + 3), (unsigned)(oy + 3), (unsigned)pw, (unsigned)ph, &clip, 0xFFBDC1C6);
    if (ox >= 0 && oy >= 0 && pw > 0 && ph > 0) {
        ChDrawRectClipped(win->canv, (unsigned)ox, (unsigned)oy, (unsigned)pw, (unsigned)ph, &clip, 0xFFFFFFFF);
        ChDrawRectUnfilledClipped(win->canv, (unsigned)ox, (unsigned)oy, (unsigned)pw, (unsigned)ph, &clip, 0xFF9AA0A6);
    }

    for (int i = 0; i < pg->opCount; i++) {
        PdfDrawOp* op = &pg->ops[i];
        if (op->type == PDF_OP_FILL_RECT || op->type == PDF_OP_STROKE_RECT) {
            int rx = ox + (int)(op->x * scale);
            int ry = oy + (int)(op->y * scale);
            int rw = (int)(op->w * scale);
            int rh = (int)(op->h * scale);
            if (rx < wid->x) { rw -= (wid->x - rx); rx = wid->x; }
            if (ry < wid->y) { rh -= (wid->y - ry); ry = wid->y; }
            if (rx >= 0 && ry >= 0 && rw > 0 && rh > 0) {
                if (op->type == PDF_OP_FILL_RECT) ChDrawRectClipped(win->canv, (unsigned)rx, (unsigned)ry, (unsigned)rw, (unsigned)rh, &clip, op->color);
                else ChDrawRectUnfilledClipped(win->canv, (unsigned)rx, (unsigned)ry, (unsigned)rw, (unsigned)rh, &clip, op->color);
            }
        } else if (op->type == PDF_OP_LINE) {
            int x1 = ox + (int)(op->x * scale), y1 = oy + (int)(op->y * scale);
            int x2 = ox + (int)(op->w * scale), y2 = oy + (int)(op->h * scale);
            if (y1 >= wid->y && y1 < wid->y + wid->h && x1 >= wid->x && x2 < wid->x + wid->w) {
                ChDrawLine(win->canv, x1, y1, x2, y2, op->color);
            }
        } else if (op->type == PDF_OP_TEXT) {
            int tx = ox + (int)(op->x * scale);
            int ty = oy + (int)(op->y * scale);
            int fsz = (int)(op->fontSize * scale + 0.5);
            if (fsz < 8) fsz = 8;
            if (fsz > 32) fsz = 32;
            ChFontSetSize(g_Font, fsz);
            ChFontDrawTextClipped(win->canv, g_Font, op->text, tx, ty, op->color, &clip);
            if (op->bold) {
                ChFontDrawTextClipped(win->canv, g_Font, op->text, tx + 1, ty, op->color, &clip);
            }
        }
    }
}

static void CanvasMouse(ChWidget* wid, ChWindow* win, int x, int y, int button) {
    (void)wid; (void)win; (void)x; (void)y;
    if (button == DEODHAI_MOUSE_MSG_SCROLL_UP) {
        g_ScrollY -= 36;
        if (g_ScrollY < 0) g_ScrollY = 0;
        RepaintAll();
    } else if (button == DEODHAI_MOUSE_MSG_SCROLL_DOWN) {
        g_ScrollY += 36;
        RepaintAll();
    }
}

static void PdfClose(ChWindow* win, ChWinGlobalControl* ctl) {
    (void)ctl;
    PdfDocDestroy(&g_Doc);
    ChWindowCloseWindow(win);
}

static void HandleKey(int code, char ascii) {
    if (g_PromptOpen) {
        int len = (int)strlen(g_PromptBuf);
        if (code == 28 || ascii == '\n' || ascii == '\r') {
            g_PromptOpen = false;
            OpenPdfPath(g_PromptBuf);
        } else if (code == 1 || code == KEY_ESCAPE) {
            g_PromptOpen = false;
            RepaintAll();
        } else if ((code == 14 || ascii == '\b') && g_PromptCursor > 0) {
            memmove(&g_PromptBuf[g_PromptCursor - 1], &g_PromptBuf[g_PromptCursor], (size_t)(len - g_PromptCursor + 1));
            g_PromptCursor--;
            RepaintAll();
        } else if (ascii >= 32 && ascii <= 126 && len < (int)sizeof(g_PromptBuf) - 1) {
            memmove(&g_PromptBuf[g_PromptCursor + 1], &g_PromptBuf[g_PromptCursor], (size_t)(len - g_PromptCursor + 1));
            g_PromptBuf[g_PromptCursor++] = ascii;
            RepaintAll();
        }
        return;
    }
    if (code == KEY_DOWN || code == 0x50) { g_ScrollY += 40; RepaintAll(); }
    else if (code == KEY_UP || code == 0x48) { g_ScrollY -= 40; if (g_ScrollY < 0) g_ScrollY = 0; RepaintAll(); }
    else if (code == KEY_LEFT || code == 0x4B) { if (g_CurPage > 0) { g_CurPage--; g_ScrollY = 0; RepaintAll(); } }
    else if (code == KEY_RIGHT || code == 0x4D) { if (g_CurPage + 1 < g_Doc.pageCount) { g_CurPage++; g_ScrollY = 0; RepaintAll(); } }
}

int main(int argc, char* argv[]) {
    g_App = ChitralekhaStartApp(argc, argv);
    g_Win = ChCreateWindow(g_App, WINDOW_FLAG_MOVABLE | WINDOW_FLAG_STYLE_KNOT,
                           (char*)"PDFViewer", 80, 50, 820, 560);
    g_Win->color = COLOR_BACKDROP;

    for (unsigned int i = 0; i < (unsigned int)g_Win->GlobalControls->pointer; i++) {
        ChWinGlobalControl* ctl = (ChWinGlobalControl*)list_get_at(g_Win->GlobalControls, i);
        if (ctl->type == WINDOW_GLOBAL_CONTROL_CLOSE) { ctl->ChGlobalActionEvent = PdfClose; break; }
    }

    ChWindowBroadcastIcon(g_App, (char*)"/icons/doc.bmp");
    g_Font = ChInitialiseFont((char*)CALIBRI);

    g_Toolbar.x = 0; g_Toolbar.y = 26; g_Toolbar.w = 820; g_Toolbar.h = 32;
    g_Toolbar.visible = true;
    g_Toolbar.ChPaintHandler = ToolbarPaint;
    g_Toolbar.ChMouseEvent = ToolbarMouse;
    ChWindowAddWidget(g_Win, &g_Toolbar);

    g_Canvas.x = 0; g_Canvas.y = 58; g_Canvas.w = 820; g_Canvas.h = 560 - 58;
    g_Canvas.visible = true;
    g_Canvas.ChPaintHandler = CanvasPaint;
    g_Canvas.ChMouseEvent = CanvasMouse;
    ChWindowAddWidget(g_Win, &g_Canvas);

    ChWindowPaint(g_Win);

    if (argc > 1 && argv[1] && argv[1][0] == '/') {
        OpenPdfPath(argv[1]);
    } else if (argc >= 1 && argv[0] && argv[0][0] == '/' && !strstr(argv[0], ".exe")) {
        OpenPdfPath(argv[0]);
    }
    PostEvent e;
    memset(&e, 0, sizeof(e));
    setjmp(g_Win->jump);

    while (1) {
        int err = _KeFileIoControl(g_App->postboxfd, POSTBOX_GET_EVENT, &e);
        switch (e.type) {
            case DEODHAI_REPLY_MOUSE_EVENT: {
                ChWindow* mw = ChGetWindowByHandle(g_Win, e.dword4);
                ChWindowHandleMouse(mw, e.dword, e.dword2, e.dword3);
                memset(&e, 0, sizeof(e));
                break;
            }
            case DEODHAI_REPLY_KEY_EVENT: {
                int code = e.dword;
                ChitralekhaProcessKey(code);
                if (!(code & 0x80)) {
                    HandleKey(code, ChitralekhaKeyToASCII(code));
                }
                memset(&e, 0, sizeof(e));
                break;
            }
            case DEODHAI_REPLY_FOCUS_CHANGED:
                ChWindowHandleFocus(ChGetWindowByHandle(g_Win, e.dword2), e.dword, e.dword2);
                memset(&e, 0, sizeof(e));
                break;
            default:
                memset(&e, 0, sizeof(e));
                break;
        }
        if (err == POSTBOX_NO_EVENT) _KePauseThread();
    }
    return 0;
}
