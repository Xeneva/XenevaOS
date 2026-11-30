/**
* BSD 2-Clause License
*
* Copyright (c) 2022, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

#include <stdint.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/_ketimer.h>
#include <sys/_ketime.h>
#include <chitralekha.h>
#include <sys/iocodes.h>
#include <sys/mman.h>
#include "nmdapha.h"
#include "section.h"
#include <widgets/window.h>
#include <livetile.h>
#ifdef __XENEVA_UNIKERNEL__
int NamdaphaMain(int argc, char* arv[]);
extern "C" void NamdaphaThread() {
	NamdaphaMain(0, NULL);
}
#endif

typedef struct _nm_time_ {
	int day;
	int year;
	int month;
	int hour;
	int minute;
	int second;
} NamdaphaTime;

ChitralekhaApp* app;
ChWindow* win;
list_t* button_list;
list_t* windowList;
int screen_w;
int screen_h;
int bpp;
int graphicsFd;
int nbutton_x_loc;
int nbutton_y_loc;
int sndfd;
char* currenttime;
NamdaphaButton* timebutton;
ButtonInfo* defaultappico;
uint32_t gomenuh;
NamdaphaButton* gobutton;
NamdaphaTime _time;
list_t* sectList;

/* task area scrolling */
NamdaphaButton* scrollprev;
NamdaphaButton* scrollnext;
int task_scroll; /* index of the first visible app button */
int task_fit;	 /* app buttons visible at once */

extern void GoMenuThread();
void NamdaphaPaint(ChWindow* win);
/*
 * NamdaphaChangeFocus -- changes a focus of window
 * @param button -- window's button
 */
void NamdaphaChangeFocus(NamdaphaButton* button) {
	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	e.type = DEODHAI_MESSAGE_WINDOW_BRING_FRONT;
	e.dword = button->ownerId;
	e.dword2 = button->winHandle;
	e.to_id = POSTBOX_ROOT_ID;
	_KeFileIoControl(app->postboxfd, POSTBOX_PUT_EVENT, &e);
}

/* NamdaphaGetScreenWidth -- returns the screen width */
int NamdaphaGetScreenWidth() {
	return screen_w;
}

/* NamdaphaGetScreenHeight -- returns the screen height */
int NamdaphaGetScreenHeight() {
	return screen_h;
}

/* NamdaphaHideWindow -- send a hide command to deodhai 
 * @param button -- window's button
 */
void NamdaphaHideWindow(NamdaphaButton* button) {
	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	e.type = DEODHAI_MESSAGE_WINDOW_HIDE;
	e.dword = button->ownerId;
	e.dword2 = button->winHandle;
	e.to_id = POSTBOX_ROOT_ID;
	_KeFileIoControl(app->postboxfd, POSTBOX_PUT_EVENT, &e);
}

/* NamdaphaTimeButtonPaint -- paint the time button. Only the clock uses
 * this painter, so its background is opaque: the old fully-transparent
 * fill let bright wallpaper wash out the small white glyphs through the
 * glass bar until '-' and '7' were unreadable. --axiss */
void NamdaphaTimeButtonPaint(NamdaphaButton* button, ChWindow* win) {
	if (NmGamusa()) {
		NmGmClockPaint(button, win, _time.hour, _time.minute, _time.day, _time.month, _time.year);
		return;
	}
	ChDrawRect(win->canv, button->x, button->y, button->w, button->h, NAMDAPHA_TIME_BUTTON_COLOR);
	ChFontSetSize(app->baseFont, 13);
	int font_w = ChFontGetWidth(app->baseFont, button->title);
	int font_h = ChFontGetHeight(app->baseFont, button->title);
	ChFontDrawText(win->canv,
				   app->baseFont,
				   currenttime,
				   button->x + button->w / 2 - font_w / 2,
				   button->y + button->h / 2,
				   12,
				   WHITE);
	char date[20];
	memset(&date, 0, 20);

	sprintf(date, "%02d-%02d-%02d", _time.day, _time.month, _time.year);
	ChFontSetSize(app->baseFont, 12);
	int date_w = ChFontGetWidth(app->baseFont, date);
	ChFontDrawText(win->canv,
				   app->baseFont,
				   date,
				   button->x + button->w / 2 - date_w / 2,
				   button->y + button->h - 4,
				   10,
				   WHITE);
}

/* the app buttons: everything in button_list except the fixed ones */
static bool NamdaphaIsTask(NamdaphaButton* b) {
	return b && b != gobutton && b != timebutton && b != scrollprev && b != scrollnext;
}

static int NamdaphaTaskCount() {
	int n = 0;
	for (int i = 0; i < button_list->pointer; i++)
		if (NamdaphaIsTask((NamdaphaButton*)list_get_at(button_list, i)))
			n++;
	return n;
}

/* index of an app button among the app buttons, -1 if none */
static int NamdaphaTaskIndex(NamdaphaButton* b) {
	int n = 0;
	for (int i = 0; i < button_list->pointer; i++) {
		NamdaphaButton* nb = (NamdaphaButton*)list_get_at(button_list, i);
		if (!NamdaphaIsTask(nb))
			continue;
		if (nb == b)
			return n;
		n++;
	}
	return -1;
}

#ifdef NAMDAPHA_VERTICAL
#define NM_TASK_PAD	 NAMDAPHA_BUTTON_YPAD
#define NM_TASK_STEP (NAMDAPHA_BUTTON_HEIGHT + NAMDAPHA_BUTTON_YPAD)
#else
#define NM_TASK_PAD	 NAMDAPHA_BUTTON_XPAD
#define NM_TASK_STEP (NAMDAPHA_BUTTON_WIDTH + NAMDAPHA_BUTTON_XPAD)
#endif

/* position along the bar */
static void NamdaphaPlace(NamdaphaButton* b, int pos) {
#ifdef NAMDAPHA_VERTICAL
	b->y = pos;
#else
	b->x = pos;
#endif
}

/*
 * NamdaphaLayoutTasks -- place the app buttons between the Go button and
 * the clock. If they don't all fit, the prev / next arrows take the two
 * ends and the buttons scroll a whole button at a time; the ones scrolled
 * out are hidden (not painted, not hit tested).
 * @param reveal -- app button index to bring into view, -1 for none
 */
void NamdaphaLayoutTasks(int reveal) {
	int a0, a1;
#ifdef NAMDAPHA_VERTICAL
	a0 = timebutton->y + timebutton->h + NAMDAPHA_BUTTON_YPAD;
	a1 = win->info->height - NAMDAPHA_BUTTON_YPAD;
#else
	a0 = gobutton->x + gobutton->w + NAMDAPHA_BUTTON_XPAD;
	a1 = timebutton->x - NAMDAPHA_BUTTON_XPAD;
#endif
	int n = NamdaphaTaskCount();
	int fit = (a1 - a0 + NM_TASK_PAD) / NM_TASK_STEP;
	bool overflow = n > fit;
	int start = a0;
	if (overflow) {
		int in0 = a0 + NAMDAPHA_SCROLL_ARROW_W + NAMDAPHA_SCROLL_ARROW_PAD;
		int in1 = a1 - NAMDAPHA_SCROLL_ARROW_W - NAMDAPHA_SCROLL_ARROW_PAD;
		fit = (in1 - in0 + NM_TASK_PAD) / NM_TASK_STEP;
		if (fit < 1)
			fit = 1;
		/* centre the visible run between the arrows */
		start = in0 + ((in1 - in0) - (fit * NM_TASK_STEP - NM_TASK_PAD)) / 2;
		NamdaphaPlace(scrollprev, a0);
		NamdaphaPlace(scrollnext, a1 - NAMDAPHA_SCROLL_ARROW_W);
	} else {
		fit = n;
	}
	if (reveal >= 0) {
		if (reveal < task_scroll)
			task_scroll = reveal;
		else if (reveal >= task_scroll + fit)
			task_scroll = reveal - fit + 1;
	}
	if (task_scroll > n - fit)
		task_scroll = n - fit;
	if (task_scroll < 0)
		task_scroll = 0;
	task_fit = fit;
	scrollprev->hidden = !overflow;
	scrollnext->hidden = !overflow;

	int k = 0;
	for (int i = 0; i < button_list->pointer; i++) {
		NamdaphaButton* b = (NamdaphaButton*)list_get_at(button_list, i);
		if (!NamdaphaIsTask(b))
			continue;
		bool visible = k >= task_scroll && k < task_scroll + fit;
		b->hidden = !visible;
		if (visible) {
			NamdaphaPlace(b, start + (k - task_scroll) * NM_TASK_STEP);
		} else {
			b->hover = false;
			b->clicked = false;
		}
		k++;
	}
}

/* scroll the task area by delta buttons, repainting if it moved */
static void NamdaphaScrollTasks(int delta) {
	if (scrollprev->hidden)
		return;
	int old = task_scroll;
	task_scroll += delta;
	NamdaphaLayoutTasks(-1);
	if (task_scroll != old)
		NamdaphaPaint(win);
}

static void NamdaphaScrollPrevAction(NamdaphaButton* button, ChWindow* win) {
	NamdaphaScrollTasks(-(task_fit > 1 ? task_fit - 1 : 1));
}

static void NamdaphaScrollNextAction(NamdaphaButton* button, ChWindow* win) {
	NamdaphaScrollTasks(task_fit > 1 ? task_fit - 1 : 1);
}

/* the prev / next arrows */
static void NamdaphaArrowPaint(NamdaphaButton* b, ChWindow* win) {
	int dir = b == scrollprev ? -1 : 1;
	bool enabled = dir < 0 ? task_scroll > 0 : task_scroll + task_fit < NamdaphaTaskCount();
#ifdef NAMDAPHA_VERTICAL
	bool vertical = true;
#else
	bool vertical = false;
#endif
	if (NmGamusa()) {
		NmGmArrowPaint(b, win, dir, vertical, enabled);
		return;
	}
	ChDrawRect(win->canv, b->x, b->y, b->w, b->h, enabled && b->hover ? NAMDAPHA_COLOR_LIGHT : NAMDAPHA_COLOR_DARK);
	uint32_t col = enabled ? WHITE : GRAY;
	int cx = b->x + b->w / 2, cy = b->y + b->h / 2;
	for (int k = 0; k <= 6; k++) {
		int along = dir * 3 - dir * k;
		if (vertical) {
			ChDrawRect(win->canv, cx - k - 1, cy + along - 1, 2, 2, col);
			ChDrawRect(win->canv, cx + k - 1, cy + along - 1, 2, 2, col);
		} else {
			ChDrawRect(win->canv, cx + along - 1, cy - k - 1, 2, 2, col);
			ChDrawRect(win->canv, cx + along - 1, cy + k - 1, 2, 2, col);
		}
	}
}

/*
 * NamdaphaMouseHandler -- handles mouse events
 * @param win -- Pointer to Chitralekha Window
 * @param x -- Mouse x coord
 * @param y -- Mouse y coord
 * @param button -- mouse button state
 * @param scroll -- scroll information
 */
void NamdaphaMouseHandler(ChWindow* win, int x, int y, int button, int scroll) {
	/* the wheel scrolls the task area; it must not reach the buttons,
	 * whose handler treats any non-zero button as a press */
	if (button == DEODHAI_MOUSE_MSG_SCROLL_UP || button == DEODHAI_MOUSE_MSG_SCROLL_DOWN) {
		NamdaphaScrollTasks(button == DEODHAI_MOUSE_MSG_SCROLL_UP ? -1 : 1);
		return;
	}
	for (int i = 0; i < button_list->pointer; i++) {
		NamdaphaButton* widget = (NamdaphaButton*)list_get_at(button_list, i);
		if (widget->hidden)
			continue;
		if (x > win->info->x + widget->x && x < (win->info->x + widget->x + widget->w) &&
			(y > win->info->y + widget->y && y < (win->info->y + widget->y + widget->h))) {
			widget->hover = true;
			widget->kill_focus = false;
			if (widget->mouseEvent)
				widget->mouseEvent(widget, win, x, y, button);
		} else {
			if (widget->hover) {
				widget->hover = false;
				widget->kill_focus = true;
				if (widget->mouseEvent)
					widget->mouseEvent(widget, win, x, y, button);
			}
		}
	}
}

/* NamdaphaToggleLauncher -- ask XELnch to show/hide itself so it can run
 * its Metro tile animation; fall back to the plain Deodhai toggle when no
 * launcher has registered its live-tile token (older XELnch builds). */
static void NamdaphaToggleLauncher() {
	if (XelnchToggleLauncher(app->postboxfd) != 0)
		NamdaphaHideWindow(gobutton);
}

void NamdaphaGoButtonAction(NamdaphaButton* button, ChWindow* win) {
	NamdaphaToggleLauncher();
}

void NamdaphaPaint(ChWindow* win) {
	if (NmGamusa()) {
		NmGmPaintBar(win);
		for (int i = 0; i < button_list->pointer; i++) {
			NamdaphaButton* button = (NamdaphaButton*)list_get_at(button_list, i);
			if (!button->hidden && button->drawNamdaphaButton)
				button->drawNamdaphaButton(button, win);
		}
		ChWindowUpdate(win, 0, 0, win->info->width, win->info->height, 1, 0);
		return;
	}
	ChColorDrawHorizontalGradient(
		win->canv, 0, 0, win->info->width, win->info->height, NAMDAPHA_COLOR, NAMDAPHA_COLOR_DARK);
	ChDrawVerticalLine(win->canv, win->info->width - 1, 0, win->info->height, NAMDAPHA_COLOR_LIGHT);
	ChDrawVerticalLine(win->canv, win->info->width - 2, 0, win->info->height, NAMDAPHA_COLOR_LIGHT);
	for (int i = 0; i < button_list->pointer; i++) {
		NamdaphaButton* button = (NamdaphaButton*)list_get_at(button_list, i);
		if (!button->hidden && button->drawNamdaphaButton)
			button->drawNamdaphaButton(button, win);
	}

	ChDrawRectUnfilled(win->canv, 0, 0, win->info->width, win->info->height, GRAY);
	ChWindowUpdate(win, 0, 0, win->info->width, win->info->height, 1, 0);
}

/* NamdaphaFormatTime -- render "HH:MM AM" into out, which needs 9 bytes.
 * The old code assembled this with 2-byte stack buffers that had no room
 * for NUL terminators and overflowed the 8-byte currenttime heap buffer.
 * Shared by startup and the minute timer so both show the same format. */
static void NamdaphaFormatTime(char* out, int hour24, int minute) {
	int hour12 = hour24 % 12;
	if (hour12 == 0)
		hour12 = 12; /* midnight read "00:xx AM" */
	out[0] = (char)('0' + hour12 / 10);
	out[1] = (char)('0' + hour12 % 10);
	out[2] = ':';
	out[3] = (char)('0' + minute / 10);
	out[4] = (char)('0' + minute % 10);
	out[5] = ' ';
	out[6] = hour24 < 12 ? 'A' : 'P';
	out[7] = 'M';
	out[8] = '\0';
}

/*
* NamdaphaHandleMessage -- handle incoming 'Deodhai' messages
* @param e -- Pointer to PostEvent memory location where
* incoming messages are stored
*/
void NamdaphaHandleMessage(PostEvent* e) {
	switch (e->type) {
		/*handle timer message code */
	case TIMER_MESSAGE_CODE: {
		/* the same clock start-up used (wall time + zone), and the date
		 * follows it past midnight. Read every second so the minute flips
		 * on time (a minute timer counts from when the bar started, up to
		 * 59 s late) and ntpd's periodic NTP correction (Process/Ntpd)
		 * shows at once; repaint only
		 * when what the clock shows changes */
		int hour, min, sec;
		NamdaphaGetWallTime(&hour, &min, &sec, TZ_SEC_IST_INDIA);
		uint32_t year, month, day;
		NamdaphaGetYMD(&year, &month, &day, TZ_SEC_IST_INDIA);
		bool changed = hour != _time.hour || min != _time.minute || (int)day != _time.day ||
					   (int)month != _time.month || (int)year != _time.year;
		_time.second = sec;
		if (!changed) {
			memset(e, 0, sizeof(PostEvent));
			break;
		}
		_time.hour = hour;
		_time.minute = min;
		_time.second = sec;
		_time.day = day;
		_time.month = month;
		_time.year = year;
		NamdaphaFormatTime(currenttime, hour, min);
		timebutton->drawNamdaphaButton(timebutton, win);
		ChWindowUpdate(win, timebutton->x, timebutton->y, timebutton->w, timebutton->h, 0, 1);
		memset(e, 0, sizeof(PostEvent));
		break;
	}
		/* handle mouse event from deodhai */
	case DEODHAI_REPLY_MOUSE_EVENT: {
		ChWindow* handlerWin = NULL;
		uint32_t handle = e->dword4;
		for (int i = 0; i < windowList->pointer; i++) {
			ChWindow* win = (ChWindow*)list_get_at(windowList, i);
			if (win->handle == handle) {
				handlerWin = win;
				break;
			}
		}
		if (handlerWin)
			NamdaphaMouseHandler(handlerWin, e->dword, e->dword2, e->dword3, 0);
		memset(e, 0, sizeof(PostEvent));
		break;
	}

	case DEODHAI_REPLY_MOUSE_LEAVE: {
		memset(e, 0, sizeof(PostEvent));
		break;
	}
		/* handle key events from deodhai */
	case DEODHAI_REPLY_KEY_EVENT: {
		int code = e->dword;
		if (code == DEODHAI_FORCE_OPEN_LAUNCHER) {
			_KePrint("Namdapha: force launcher open received \r\n");
			NamdaphaToggleLauncher();
		}
		memset(e, 0, sizeof(PostEvent));
		break;
	}
		/* handle icon message from deodhai */
	case DEODHAI_BROADCAST_ICON: {
		_KePrint("[Namdapha]: broadcast icon received \r\n");
		NamdaphaButton* nbutton = NULL;
		for (int i = 0; i < button_list->pointer; i++) {
			NamdaphaButton* nb = (NamdaphaButton*)list_get_at(button_list, i);
			if (nb->ownerId == e->from_id) {
				nbutton = nb;
				break;
			}
		}

		if (nbutton) {
			nbutton->winHandle = e->dword;
			/* an icon is loaded once and shared by every button showing it */
			ButtonInfo* old = nbutton->nmbuttoninfo;
			ButtonInfo* found = NULL;
			for (int i = 0; i < button_list->pointer; i++) {
				NamdaphaButton* nb = (NamdaphaButton*)list_get_at(button_list, i);
				ButtonInfo* info = (ButtonInfo*)nb->nmbuttoninfo;
				if (info && info->filename && strcmp(info->filename, e->charValue3) == 0) {
					found = info;
					break;
				}
			}
			if (found != old) {
				if (!found) {
					found = NmCreateButtonInfo(e->charValue3);
					NmButtonInfoRead(found);
					if (found && !found->imageData) {
						NmButtonInfoRelease(found); /* unreadable: keep the default */
						found = NULL;
					}
				}
				if (found) {
					found->usageCount += 1;
					nbutton->nmbuttoninfo = found;
					/* a re-broadcast must not leak the icon it replaces */
					if (old && old != defaultappico)
						NmButtonInfoRelease(old);
				}
			}
			NamdaphaPaint(win);

			_KeProcessSleep(120);
		}
	skip3:
		NamdaphaPaint(win);
		memset(e, 0, sizeof(PostEvent));
		_KeProcessSleep(10);
		break;
	}
		/* handle new window_created message */
	case DEODHAI_BROADCAST_WINCREATED: {
		_KePrint("[Namdapha]: new window created msg received \r\n");
		for (int i = 0; i < button_list->pointer; i++) {
			NamdaphaButton* nb = (NamdaphaButton*)list_get_at(button_list, i);
			nb->focused = false;
		}
		NamdaphaButton* nbutton = NmCreateButton(nbutton_x_loc,
												 nbutton_y_loc,
												 NAMDAPHA_BUTTON_WIDTH,
												 NAMDAPHA_BUTTON_HEIGHT,
												 e->charValue3);

		nbutton->ownerId = e->dword;
		nbutton->nmbuttoninfo = defaultappico;
		nbutton->focused = true;
		nbutton->winHandle = e->dword2;

		list_add(button_list, nbutton);
		/* the new window's button is focused: scroll it into view */
		NamdaphaLayoutTasks(NamdaphaTaskIndex(nbutton));
	skip:
		NamdaphaPaint(win);
		memset(e, 0, sizeof(PostEvent));
		_KeProcessSleep(8);
		break;
	}
	case DEODHAI_BROADCAST_FOCUS_CHANGED: {
		for (int i = 0; i < button_list->pointer; i++) {
			NamdaphaButton* nb = (NamdaphaButton*)list_get_at(button_list, i);
			nb->focused = false;
			if (nb->ownerId == e->dword) {
				nb->focused = true;
				if (NamdaphaIsTask(nb))
					NamdaphaLayoutTasks(NamdaphaTaskIndex(nb));
			}
		}
		NamdaphaPaint(win);
		memset(e, 0, sizeof(PostEvent));
		_KeProcessSleep(10);
		break;
	}

	case DEODHAI_BROADCAST_WINDESTROYED: {
		_KePrint("Namdapha; windestroy message received \r\n");
		int ownerId = e->dword;
		int handle = e->dword2;
		NamdaphaButton* destroyable = NULL;
		for (int i = 0; i < button_list->pointer; i++) {
			NamdaphaButton* nb = (NamdaphaButton*)list_get_at(button_list, i);
			if (NamdaphaIsTask(nb) && nb->ownerId == ownerId) {
				destroyable = nb;
				list_remove(button_list, i);
				break;
			}
		}

		if (destroyable) {
			/* the default icon lives as long as the bar; others go with
			 * their last button */
			if (destroyable->nmbuttoninfo && destroyable->nmbuttoninfo != defaultappico)
				NmButtonInfoRelease(destroyable->nmbuttoninfo);
			destroyable->nmbuttoninfo = NULL;
			free(destroyable->title);
			free(destroyable);
		}
		/* close the gap; a scrolled bar slides back as buttons go */
		NamdaphaLayoutTasks(-1);

		NamdaphaPaint(win);
		memset(e, 0, sizeof(PostEvent));
		break;
	}
	default:
		memset(e, 0, sizeof(PostEvent));
		break;
	}
}

/* Play the startup sound of NamdaphaDesktop */
void NamdaphaPlayStartupSound() {
	sndfd = _KeOpenFile("/dev/sound", FILE_OPEN_WRITE);
	XEFileIOControl ioctl;
	memset(&ioctl, 0, sizeof(XEFileIOControl));
	ioctl.uint_1 = 0;

	ioctl.syscall_magic = AURORA_SYSCALL_MAGIC;

	_KeFileIoControl(sndfd, SOUND_REGISTER_SNDPLR, &ioctl);

	int song = _KeOpenFile("/snd.wav", FILE_OPEN_READ_ONLY);
	void* songbuf = malloc(4096);
	if (!songbuf)
		return;
	memset(songbuf, 0, 4096);
	_KeReadFile(song, songbuf, 4096);

	XEFileStatus fs;
	_KeFileStat(song, &fs);
	bool finished = 0;
	while (1) {
		_KeFileStat(song, &fs);

		if (fs.eof) {
			finished = 1;
			_KeCloseFile(song);
			_KeCloseFile(sndfd);
			break;
		}

		if (!finished) {
			_KeWriteFile(sndfd, songbuf, 4096);
			_KeReadFile(song, songbuf, 4096);
		}
	}
	free(songbuf);
}

extern void NamdaphaGetOnlineTime();

#define NAMDAPHA_COL 0xA6000000;
/*
* main -- namdapha entry point
*/
int main(int argc, char* arv[]) {
	app = ChitralekhaStartApp(argc, arv);
	/* Gamusa: the bar's few characters are rasterised once here, so the
	 * minute tick never re-sizes (and re-bakes) a font */
	if (NmGamusa())
		NmGmInit(app->baseFont);
	ChFontSetSize(app->baseFont, 13);
	/* create a demo canvas just for getting the graphics
	* file descriptor
	*/
	XEFileIOControl graphctl;
	memset(&graphctl, 0, sizeof(XEFileIOControl));
	graphctl.syscall_magic = AURORA_SYSCALL_MAGIC;

	/* create a temporary canvas just to get
	 * graphics file descriptor and screen resolution
	 */
	ChCanvas* canv = ChCreateCanvas(100, 100);
	screen_w = canv->screenWidth;
	screen_h = canv->screenHeight;
	bpp = canv->bpp;
	graphicsFd = canv->graphics_fd;

	free(canv);

	nbutton_x_loc = NAMDAPHA_WIDTH / 2 - NAMDAPHA_BUTTON_WIDTH / 2;

#ifdef NAMDAPHA_VERTICAL
	win = ChCreateWindow(app,
						 WINDOW_FLAG_STATIC | WINDOW_FLAG_ALWAYS_ON_TOP |
							 WINDOW_FLAG_BROADCAST_LISTENER | WINDOW_FLAG_ANIMATED,
						 "switcher",
						 0,
						 0,
						 NAMDAPHA_WIDTH,
						 screen_h);
	nbutton_y_loc = 0;
#elif NAMDAPHA_HORIZONTAL
	int nmw = screen_w - (100 * 2);
	int nmx = 100;
	if (screen_w < 1024 && screen_h < 768) {
		nmx = 0;
		nmw = screen_w;
	}
	/* the Gamusa bar is opaque paper: no glass, so the compositor keeps
	 * no blur buffers for it */
	win = ChCreateWindow(app,
						 WINDOW_FLAG_STATIC | WINDOW_FLAG_ALWAYS_ON_TOP |
							 WINDOW_FLAG_BROADCAST_LISTENER | (NmGamusa() ? 0 : WINDOW_FLAG_GLASS),
						 "switcher",
						 nmx,
						 screen_h - NAMDAPHA_WIDTH,
						 nmw,
						 NAMDAPHA_WIDTH);
	nbutton_y_loc = win->info->height - 60;
#endif

	win->color = NAMDAPHA_COL;
	win->ChWinPaint = NamdaphaPaint;

	button_list = initialize_list();
	windowList = initialize_list();
	SectionModuleInitialize(win);
	sectList = SectionsGetList();

	NamdaphaSections* appsect = CreateSection(SECTION_TITLE_APPLIST);

	list_add(windowList, win);

	int threadID = _KeGetThreadID();
	/* a second timer keeps the clock on the minute: the handler repaints
	 * only when the shown time changes */
	_KeCreateTimer(threadID, _KE_TIMER_UNDIFINED_MAXCOUNT, _KE_TIMER_UPDATE_ORDER_SECOND);
	_KeStartTimer(threadID);
	memset(&_time, 0, sizeof(NamdaphaTime));
	uint32_t year, day, month;
	NamdaphaGetYMD(&year, &month, &day, TZ_SEC_IST_INDIA);
	_time.day = day;
	_time.month = month;
	_time.year = year;

	int hour, min, sec;
	NamdaphaGetWallTime(&hour, &min, &sec, TZ_SEC_IST_INDIA);
	_time.hour = hour;
	_time.minute = min;
	_time.second = sec;

	//_KeGetCurrentTime(&_time);

	gobutton = NamdaphaInitialiseGoButton(win);
	gobutton->actionHandler = NamdaphaGoButtonAction;
	list_add(button_list, gobutton);

	/* default application icon, if any application
	 * fails to set an icon, this icon will appear
	 */
	defaultappico = NmCreateButtonInfo("/icons/appico.bmp");
	NmButtonInfoRead(defaultappico);

	_KePrint("[namdapha]: default app icon loaded \r\n");
	/* 9 bytes hold "HH:MM AM" plus NUL; the old 8-byte buffer overflowed
	 * by one on every minute tick. --axiss */
	currenttime = (char*)malloc(16);
	memset(currenttime, 0, 16);
	NamdaphaFormatTime(currenttime, _time.hour, _time.minute);

	/* now initialise the time button */
	timebutton = NmCreateButton(win->info->width - NAMDAPHA_TIME_BUTTON_W,
								NmGamusa() ? NM_GM_CLOCK_Y : 10,
								NAMDAPHA_TIME_BUTTON_W,
								NmGamusa() ? NM_GM_CLOCK_H : 50,
								"06:51 PM");
	timebutton->mouseEvent = 0;
	timebutton->drawNamdaphaButton = NamdaphaTimeButtonPaint;
	timebutton->nmbuttoninfo = 0;
	timebutton->actionHandler = 0;
	list_add(button_list, timebutton);
#ifdef NAMDAPHA_VERTICAL
	nbutton_y_loc = timebutton->y + timebutton->h + NAMDAPHA_BUTTON_YPAD;
	scrollprev = NmCreateButton(nbutton_x_loc, 0, NAMDAPHA_BUTTON_WIDTH, NAMDAPHA_SCROLL_ARROW_W, (char*)"prev");
	scrollnext = NmCreateButton(nbutton_x_loc, 0, NAMDAPHA_BUTTON_WIDTH, NAMDAPHA_SCROLL_ARROW_W, (char*)"next");
#elif NAMDAPHA_HORIZONTAL
	nbutton_x_loc = gobutton->x + gobutton->w + NAMDAPHA_BUTTON_XPAD;
	scrollprev = NmCreateButton(0, nbutton_y_loc, NAMDAPHA_SCROLL_ARROW_W, NAMDAPHA_BUTTON_HEIGHT, (char*)"prev");
	scrollnext = NmCreateButton(0, nbutton_y_loc, NAMDAPHA_SCROLL_ARROW_W, NAMDAPHA_BUTTON_HEIGHT, (char*)"next");
#endif
	/* task area scroll arrows, shown only when the app buttons overflow */
	scrollprev->drawNamdaphaButton = NamdaphaArrowPaint;
	scrollprev->actionHandler = NamdaphaScrollPrevAction;
	scrollnext->drawNamdaphaButton = NamdaphaArrowPaint;
	scrollnext->actionHandler = NamdaphaScrollNextAction;
	list_add(button_list, scrollprev);
	list_add(button_list, scrollnext);
	NamdaphaLayoutTasks(-1);

	win->info->alpha = 0;
	win->info->alphaValue = 0.3f;
	ChWindowPaint(win);
	gomenuh = ChGetWindowHandle(app, "Xeneva Launcher");
	gobutton->winHandle = gomenuh;
	NamdaphaGetOnlineTime();

	//NamdaphaPlayStartupSound();
	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	while (1) {
		int err = _KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e);
		NamdaphaHandleMessage(&e);
		if (err == POSTBOX_NO_EVENT)
			_KePauseThread();
	}
}
