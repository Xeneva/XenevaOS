/**
* BSD 2-Clause License
*
* Copyright (c) 2024-2026, Manas Kamal Choudhury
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

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/_ketime.h>
#include <sys/iocodes.h>
#include <sys/ctrlsettings.h>
#include <keycode.h>

ControlApp control;

/* page refresh period while a page asks for ticks */
#define CONTROL_TICK_MS 100

extern void ControlViewBeginTransition();
extern void ControlViewMouseLeave();

static char ctrlSaveStatus[96];

/**
 * @brief ControlNowMs -- milliseconds since boot
 */
uint64_t ControlNowMs() {
	return _KeGetCurrentMS();
}

/**
 * @brief ControlSaveSettings -- write the settings store and keep a status
 * line describing where it went
 */
void ControlSaveSettings() {
	char root[8];
	int r = ControlSettingsSave();
	if (r == CONTROL_SETTINGS_SAVED_DISK && ControlSettingsStorageRoot(root, sizeof(root)) == 0)
		snprintf(ctrlSaveStatus, sizeof(ctrlSaveStatus), "Settings saved to %s/%s", root, CONTROL_SETTINGS_DIR);
	else if (r == CONTROL_SETTINGS_SAVED_ROOT)
		snprintf(ctrlSaveStatus, sizeof(ctrlSaveStatus), "No storage disk found, settings kept until restart");
	else
		snprintf(ctrlSaveStatus, sizeof(ctrlSaveStatus), "Settings could not be saved");
}

/**
 * @brief ControlSaveStatus -- result of the last save, empty before the first
 */
const char* ControlSaveStatus() {
	return ctrlSaveStatus;
}

/* layout of the message Init reads from its pipe */
typedef struct _control_init_request_ {
	char message[60];
	uint16_t fromProcessId;
	uint16_t toProcessId;
} ControlInitMessage;

/**
 * @brief ControlInitRequest -- send one request to Init
 * @return true when Init's pipe took it
 */
bool ControlInitRequest(const char* message) {
	int pipe = _KeOpenFile((char*)"/pipe/init", FILE_OPEN_READ_ONLY | FILE_OPEN_WRITE);
	if (pipe < 0)
		return false;
	ControlInitMessage msg;
	memset(&msg, 0, sizeof(msg));
	strncpy(msg.message, message, sizeof(msg.message) - 1);
	_KeWriteFile(pipe, &msg, sizeof(msg));
	_KeCloseFile(pipe);
	return true;
}

/**
 * @brief ControlStartNetManager -- netmngr for one interface. Init starts
 * it with the network group; without Init's pipe it is started directly.
 */
bool ControlStartNetManager(const char* ifname) {
	char msg[60];
	snprintf(msg, sizeof(msg), "init.request.netmngr %s", ifname);
	if (ControlInitRequest(msg))
		return true;
	static char arg[16];
	snprintf(arg, sizeof(arg), "%s", ifname);
	char* argv[1] = { arg };
	int id = _KeCreateProcess(0, (char*)"netmngr");
	if (id == -1)
		return false;
	return _KeProcessLoadExec(id, (char*)"/netmngr.exe", 1, argv) != -1;
}

/**
 * @brief ControlSidebarMarkPage -- highlight the sidebar row of a page
 */
static void ControlSidebarMarkPage(ControlPage* page) {
	ChSidebar* sb = control.sidebar;
	for (int s = 0; s < sb->sectionCount; s++)
		for (int i = 0; i < sb->sections[s].itemCount; i++)
			sb->sections[s].items[i].selected = (sb->sections[s].items[i].data == page) ? 1 : 0;
}

/**
 * @brief ControlSelectPage -- show a page, with the slide animation when
 * another page was visible before
 */
void ControlSelectPage(ControlPage* page) {
	if (!page || page == control.current)
		return;
	ControlPage* old = control.current;
	if (old) {
		if (old->Leave)
			old->Leave(old);
		if (control.focusedField)
			((ControlField*)control.focusedField)->focused = false;
		if (control.hovered) {
			control.hovered->hover = false;
			control.hovered->clicked = false;
		}
	}
	control.hovered = NULL;
	control.captured = NULL;
	control.focusedField = NULL;
	control.scrollDrag = false;
	control.previous = old;
	control.current = page;
	if (!(page->flags & CONTROL_PAGE_BUILT)) {
		page->width = control.viewW;
		if (page->Build)
			page->Build(page);
		page->flags |= CONTROL_PAGE_BUILT;
	}
	if (page->Enter)
		page->Enter(page);
	ControlPageRender(page);
	if (old)
		ControlViewBeginTransition();
	else
		ControlViewPresent();
}

/**
 * @brief ControlSidebarSelect -- sidebar row clicked
 */
static void ControlSidebarSelect(ChSidebarItem* item, ChWindow* win) {
	(void)win;
	ControlSelectPage((ControlPage*)item->data);
}

/**
 * @brief ControlScreenSize -- size of the display
 */
static void ControlScreenSize(int* w, int* h) {
	*w = 1024;
	*h = 768;
	int fd = _KeOpenFile((char*)"/dev/graph", FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return;
	XEFileIOControl ioctl;
	memset(&ioctl, 0, sizeof(ioctl));
	ioctl.syscall_magic = AURORA_SYSCALL_MAGIC;
	_KeFileIoControl(fd, SCREEN_GETWIDTH, &ioctl);
	if (ioctl.uint_1)
		*w = (int)ioctl.uint_1;
	_KeFileIoControl(fd, SCREEN_GETHEIGHT, &ioctl);
	if (ioctl.uint_1)
		*h = (int)ioctl.uint_1;
	_KeCloseFile(fd);
}

/**
 * @brief ControlBuildSidebar -- sections and rows of the navigation sidebar
 */
static void ControlBuildSidebar(int width, int height) {
	ChSidebar* sb = ChSidebarCreate(0, CONTROL_TITLEBAR, width, height);
	sb->bgColor = CONTROL_COLOR_SIDEBAR;
	sb->hoverColor = CONTROL_COLOR_SIDEBAR_HOV;
	sb->selectedColor = CONTROL_COLOR_ACCENT;
	sb->textColor = CONTROL_COLOR_TEXT;
	sb->selectedTextColor = 0xFFFFFFFF;
	sb->headerTextColor = CONTROL_COLOR_TEXT_DIM;
	sb->base.visible = true;

	ChSidebarSection* conn = ChSidebarAddSection(sb, "Connections");
	ChSidebarAddItem(conn, "Wi-Fi", NULL, 0, 0, control.pages[0]);
	ChSidebarAddItem(conn, "Bluetooth", NULL, 0, 0, control.pages[1]);
	ChSidebarAddItem(conn, "Network", NULL, 0, 0, control.pages[2]);
	ChSidebarSection* dev = ChSidebarAddSection(sb, "Device");
	ChSidebarAddItem(dev, "Sound", NULL, 0, 0, control.pages[3]);
	ChSidebarAddItem(dev, "Appearance", NULL, 0, 0, control.pages[7]);
	ChSidebarAddItem(dev, "Date & Time", NULL, 0, 0, control.pages[4]);
	ChSidebarAddItem(dev, "Power", NULL, 0, 0, control.pages[5]);
	ChSidebarSection* sys = ChSidebarAddSection(sb, "System");
	ChSidebarAddItem(sys, "About", NULL, 0, 0, control.pages[6]);

	/* item arrays are reallocated while rows are added, callbacks go in last */
	for (int s = 0; s < sb->sectionCount; s++)
		for (int i = 0; i < sb->sections[s].itemCount; i++)
			sb->sections[s].items[i].OnSelect = ControlSidebarSelect;
	control.sidebar = sb;
}

/**
 * @brief ControlHandleMessage -- events from the compositor
 */
static void ControlHandleMessage(PostEvent* e) {
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		ChWindow* w = ChGetWindowByHandle(control.win, e->dword4);
		if (w)
			ChWindowHandleMouse(w, e->dword, e->dword2, e->dword3);
		break;
	}
	case DEODHAI_REPLY_TOUCH_EVENT: {
		/* a touch is a pointer move followed by the button state, so
		 * widgets that act on a press at the last pointer position work */
		ChWindow* w = ChGetWindowByHandle(control.win, e->dword4);
		if (w) {
			ChWindowHandleMouse(w, e->dword, e->dword2, 0);
			if (e->dword3)
				ChWindowHandleMouse(w, e->dword, e->dword2, e->dword3);
		}
		break;
	}
	case DEODHAI_REPLY_KEY_EVENT: {
		int code = e->dword;
		ChitralekhaProcessKey(code);
		char c = ChitralekhaKeyToASCII(code);
		ControlViewKey(c);
		break;
	}
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		ChWindow* w = ChGetWindowByHandle(control.win, e->dword2);
		if (w)
			ChWindowHandleFocus(w, e->dword, e->dword2);
		break;
	}
	case DEODHAI_REPLY_MOUSE_LEAVE:
		ChWindowHandleMouseLeave(control.win);
		ControlViewMouseLeave();
		break;
	default:
		break;
	}
	memset(e, 0, sizeof(PostEvent));
}

/**
 * @brief ControlStartPage -- page named on the command line, the launcher
 * passes "about" for the About tile
 */
static ControlPage* ControlStartPage(int argc, char* argv[]) {
	static const struct {
		const char* name;
		int index;
	} names[] = { { "wifi", 0 }, { "bluetooth", 1 }, { "network", 2 }, { "sound", 3 },
				  { "time", 4 }, { "power", 5 },	 { "about", 6 },	 { "appearance", 7 } };
	for (int a = 0; a < argc; a++) {
		if (!argv[a])
			continue;
		for (size_t n = 0; n < sizeof(names) / sizeof(names[0]); n++)
			if (strcmp(argv[a], names[n].name) == 0)
				return control.pages[names[n].index];
	}
	return control.pages[0];
}

/**
 * @brief main -- main entry
 */
int main(int argc, char* argv[]) {
	memset(&control, 0, sizeof(control));
	control.app = ChitralekhaStartApp(argc, argv);
	ControlSettingsLoad();

	int sw, sh;
	ControlScreenSize(&sw, &sh);
	int w = CONTROL_WIN_WIDTH;
	int h = CONTROL_WIN_HEIGHT;
	if (w > sw - 20)
		w = sw - 20;
	if (h > sh - 40)
		h = sh - 40;
	if (w < 420)
		w = 420;
	if (h < 280)
		h = 280;
	int x = (sw - w) / 2;
	int y = (sh - h) / 2;
	if (x < 0)
		x = 0;
	if (y < 0)
		y = 0;

	control.win = ChCreateWindow(control.app, WINDOW_FLAG_MOVABLE | WINDOW_FLAG_NON_RESIZABLE, (char*)"Controls",
								 x, y, w, h);
	control.win->color = CONTROL_COLOR_PAGE;
	ChWindowBroadcastIcon(control.app, (char*)"/icons/gear.bmp");

	int sidebarW = CONTROL_SIDEBAR_WIDTH;
	if (sidebarW > w / 3)
		sidebarW = w / 3;

	control.pages[0] = ControlWifiPage();
	control.pages[1] = ControlBluetoothPage();
	control.pages[2] = ControlNetworkPage();
	control.pages[3] = ControlSoundPage();
	control.pages[4] = ControlTimePage();
	control.pages[5] = ControlPowerPage();
	control.pages[6] = ControlAboutPage();
	control.pages[7] = ControlAppearancePage();
	control.pageCount = 8;

	ControlBuildSidebar(sidebarW, h - CONTROL_TITLEBAR - 1);
	control.view = ControlCreateView(sidebarW, CONTROL_TITLEBAR, w - sidebarW - 1, h - CONTROL_TITLEBAR - 1);
	ChWindowAddWidget(control.win, (ChWidget*)control.sidebar);
	ChWindowAddWidget(control.win, control.view);

	ControlWorkerStart();

	ControlPage* first = ControlStartPage(argc, argv);
	ControlSidebarMarkPage(first);
	ControlSelectPage(first);
	ChWindowPaint(control.win);

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	uint64_t lastTick = 0;

	setjmp(control.win->jump);
	while (1) {
		int err = _KeFileIoControl(control.app->postboxfd, POSTBOX_GET_EVENT, &e);
		ControlHandleMessage(&e);
		if (err != POSTBOX_NO_EVENT)
			continue;
		uint64_t now = ControlNowMs();
		if (control.animating) {
			ControlViewStep(now);
			_KeProcessSleep(10);
			continue;
		}
		ControlPage* page = control.current;
		if (page && page->Tick && (page->flags & CONTROL_PAGE_TICKS)) {
			if (now - lastTick >= CONTROL_TICK_MS) {
				lastTick = now;
				page->Tick(page, now);
			}
			_KeProcessSleep(30);
			continue;
		}
		_KePauseThread();
	}
}
