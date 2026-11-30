#include <stdint.h>
#include <_xeneva.h>
#include <stdio.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/iocodes.h>
#include <chitralekha.h>
#include <widgets/base.h>
#include <widgets/window.h>
#include <string.h>
#include <stdlib.h>
#include <keycode.h>
#include "notes_ui.h"
#include "notes_fs.h"
#include "notes_editor.h"
#include <maibra/chmaibra.h>

ChitralekhaApp* app;
ChWindow* mainWin;

/* ---- Maibra: the note is the document a received widget works on ---- */

extern ChNotesEditor* notesEditor;

/* the line the cursor is on */
static int NotesMaibraLine(char* buf, uint32_t cap) {
	ChNotesEditor* ed = notesEditor;
	if (!ed || !cap)
		return -1;
	int s = ed->cursorIndex;
	while (s > 0 && ed->textBuffer[s - 1].c != '\n')
		s--;
	int e = ed->cursorIndex;
	while (e < ed->textLength && ed->textBuffer[e].c != '\n')
		e++;
	uint32_t n = 0;
	for (int i = s; i < e && n + 1 < cap; i++)
		buf[n++] = ed->textBuffer[i].c;
	buf[n] = 0;
	return (int)n;
}

/* text goes at the end of the cursor's line, as if typed there */
static int NotesMaibraInsert(const char* text) {
	ChNotesEditor* ed = notesEditor;
	if (!ed)
		return -1;
	while (ed->cursorIndex < ed->textLength && ed->textBuffer[ed->cursorIndex].c != '\n')
		ed->cursorIndex++;
	ed->selectionStart = -1;
	ed->selectionEnd = -1;
	bool focused = ed->focused;
	ed->focused = true;
	for (const char* p = text; *p; p++)
		ChNotesEditorHandleKey(ed, *p);
	ed->focused = focused;
	return 0;
}

void NotesClose(ChWindow* win, ChWinGlobalControl* ctl) {
	OnSaveNoteClicked(NULL, win);
	ChWindowCloseWindow(win);
}

void NotesHandleKey(int ascii_code) {
	if (!notesEditor)
		return;

	if (NotesTitleBarHandleKey(ascii_code, mainWin)) {
		return;
	}

	int len = notesEditor->textLength;
	if (len < 32760) {
		ChNotesEditorHandleKey(notesEditor, ascii_code);
	}
}

void WindowHandleMessage(PostEvent* e) {
	/* Maibra: widgets dropped on the window */
	if (ChMaibraHandleEvent(mainWin, e)) {
		memset(e, 0, sizeof(PostEvent));
		return;
	}
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		int handle = e->dword4;
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
			ChWindow* mouseWin = ChGetWindowByHandle(mainWin, handle);
			ChWindowHandleMouse(mouseWin, e->dword, e->dword2, e->dword3);
		} else if (e->dword5 == WINDOW_HANDLE_TYPE_POPUP) {
			ChWindow* pw = ChGetPopupWindowByHandle(mainWin, handle);
			ChPopupWindowHandleMouse(pw, e->dword, e->dword2, e->dword3);
		}
		ChMaibraPaintWidgets(mainWin);      /* the editor may have painted over them */
		memset(e, 0, sizeof(PostEvent));
		break;
	}
	case DEODHAI_REPLY_KEY_EVENT: {
		int code = e->dword;
		ChitralekhaProcessKey(code);
		char c = ChitralekhaKeyToASCII(code);
		NotesHandleKey(c);
		ChMaibraPaintWidgets(mainWin);
		memset(e, 0, sizeof(PostEvent));
		break;
	}
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		int focus_val = e->dword;
		int handle = e->dword2;
		ChWindow* focWin = ChGetWindowByHandle(mainWin, handle);
		ChWindowHandleFocus(focWin, focus_val, handle);
		memset(e, 0, sizeof(PostEvent));
		break;
	}
	}
}

int main(int argc, char* argv[]) {
	app = ChitralekhaStartApp(argc, argv);

	// Create a large, premium window
	mainWin = ChCreateWindow(app, WINDOW_FLAG_MOVABLE, (char*)"XENotes", 100, 100, 600, 480);
	mainWin->color = 0xFFF0F0F0; // Light grey/white background

	// Bind close button
	for (int i = 0; i < mainWin->GlobalControls->pointer; i++) {
		ChWinGlobalControl* ctl = (ChWinGlobalControl*)list_get_at(mainWin->GlobalControls, i);
		if (ctl->type == WINDOW_GLOBAL_CONTROL_CLOSE) {
			ctl->ChGlobalActionEvent = NotesClose;
			break;
		}
	}

	/* broadcast the note icon to broadcast listeners */
	ChWindowBroadcastIcon(app, "/icons/notes.bmp");

	// Initialize the custom UI (Sidebar and TextBox)
	NotesInitializeUI(mainWin);

	ChWindowPaint(mainWin);

	/* take widgets other apps drag in, and let them work on the note */
	ChMaibraSetTextHost(NotesMaibraLine, NotesMaibraInsert);
	ChMaibraAcceptDrops(mainWin);
	_KePrint("[xenotes] window at (%d,%d) %dx%d\r\n", mainWin->info->x, mainWin->info->y, mainWin->info->width,
			 mainWin->info->height);

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));

	// Setup the jump buffer for window destruction recovery
	setjmp(mainWin->jump);

	// Main event loop
	while (1) {
		int err = _KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e);
		WindowHandleMessage(&e);
		if (err == POSTBOX_NO_EVENT) {
			_KePauseThread();
		}
	}

	return 0;
}
