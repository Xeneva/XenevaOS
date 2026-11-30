/**
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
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

/*
 * ctrlpower.cpp -- Power page: restart and shut down.
 *
 * Only root may power the machine down, so the request goes to Init over
 * its pipe (/pipe/init, ControlInitRequest), the same way the launcher does it.
 */

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <sys/_kefile.h>

#define POWER_REQUEST_DOWN	 "init.request.powerdown"
#define POWER_REQUEST_REBOOT "init.request.reboot"

#define POWER_ASK_NONE	   0
#define POWER_ASK_RESTART  1
#define POWER_ASK_SHUTDOWN 2

static ControlPage powerPage;
static int powerAsk;
static char powerMessage[96];

static ChButton* powerRestartButton;
static ChButton* powerShutdownButton;
static ChButton* powerConfirmButton;
static ChButton* powerCancelButton;

/**
 * @brief ControlPowerPaint -- everything on the page except the widgets
 */
static int ControlPowerPaint(ControlPage* page, ChCanvas* canv) {
	int x = ControlCardX();
	int w = ControlCardW(page);
	int right = x + w - 16;
	int y = ControlDrawPageHeader(canv, page);

	ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT * 2);
	ControlDrawRowLabel(canv, y, "Restart", "Close every application and start Xeneva again");
	powerRestartButton->base.x = right - powerRestartButton->base.w;
	powerRestartButton->base.y = y + (CONTROL_ROW_HEIGHT - powerRestartButton->base.h) / 2;
	ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT);
	ControlDrawRowLabel(canv, y + CONTROL_ROW_HEIGHT, "Shut down", "Close every application and turn the device off");
	powerShutdownButton->base.x = right - powerShutdownButton->base.w;
	powerShutdownButton->base.y = y + CONTROL_ROW_HEIGHT + (CONTROL_ROW_HEIGHT - powerShutdownButton->base.h) / 2;
	y += CONTROL_ROW_HEIGHT * 2 + 20;

	bool asking = powerAsk != POWER_ASK_NONE;
	ControlPageShowChild(page, (ChWidget*)powerConfirmButton, asking);
	ControlPageShowChild(page, (ChWidget*)powerCancelButton, asking);
	if (asking) {
		const char* q = powerAsk == POWER_ASK_RESTART ? "Restart now?" : "Shut down now?";
		ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT);
		ControlFillRect(canv, x + 1, y + 8, 3, CONTROL_ROW_HEIGHT - 16, CONTROL_COLOR_DANGER);
		ControlDrawRowLabel(canv, y, q, "Unsaved work in open applications is lost");
		ControlButtonSetText(powerConfirmButton, powerAsk == POWER_ASK_RESTART ? "Restart" : "Shut down");
		powerCancelButton->base.x = right - powerCancelButton->base.w;
		powerCancelButton->base.y = y + (CONTROL_ROW_HEIGHT - powerCancelButton->base.h) / 2;
		powerConfirmButton->base.x = powerCancelButton->base.x - 8 - powerConfirmButton->base.w;
		powerConfirmButton->base.y = powerCancelButton->base.y;
		y += CONTROL_ROW_HEIGHT + 16;
	}
	if (powerMessage[0]) {
		ControlDrawText(canv, powerMessage, x + 4, y + 14, CONTROL_FONT_SMALL + 1, CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	return y + CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlPowerRestartAction -- Restart button asks for confirmation
 */
static void ControlPowerRestartAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	powerAsk = POWER_ASK_RESTART;
	powerMessage[0] = 0;
	ControlPageRender(&powerPage);
}

/**
 * @brief ControlPowerShutdownAction -- Shut down button asks for confirmation
 */
static void ControlPowerShutdownAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	powerAsk = POWER_ASK_SHUTDOWN;
	powerMessage[0] = 0;
	ControlPageRender(&powerPage);
}

/**
 * @brief ControlPowerConfirmAction -- send the confirmed request
 */
static void ControlPowerConfirmAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	const char* what = powerAsk == POWER_ASK_RESTART ? POWER_REQUEST_REBOOT : POWER_REQUEST_DOWN;
	if (ControlInitRequest(what))
		snprintf(powerMessage, sizeof(powerMessage), "%s", powerAsk == POWER_ASK_RESTART ? "Restarting" : "Shutting down");
	else
		snprintf(powerMessage, sizeof(powerMessage), "Init did not accept the request");
	powerAsk = POWER_ASK_NONE;
	ControlPageRender(&powerPage);
}

/**
 * @brief ControlPowerCancelAction -- keep running
 */
static void ControlPowerCancelAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	powerAsk = POWER_ASK_NONE;
	ControlPageRender(&powerPage);
}

/**
 * @brief ControlPowerBuild -- create the page widgets
 */
static void ControlPowerBuild(ControlPage* page) {
	powerRestartButton = ControlCreateButton("Restart", 0, 0, 104, 30, false);
	powerRestartButton->base.ChActionHandler = ControlPowerRestartAction;
	ControlPageAdd(page, (ChWidget*)powerRestartButton);
	powerShutdownButton = ControlCreateButton("Shut down", 0, 0, 104, 30, false);
	powerShutdownButton->base.ChActionHandler = ControlPowerShutdownAction;
	ControlPageAdd(page, (ChWidget*)powerShutdownButton);
	powerConfirmButton = ControlCreateButton("Shut down", 0, 0, 104, 30, true);
	powerConfirmButton->base.ChActionHandler = ControlPowerConfirmAction;
	ControlPageAdd(page, (ChWidget*)powerConfirmButton);
	powerCancelButton = ControlCreateButton("Cancel", 0, 0, 90, 30, false);
	powerCancelButton->base.ChActionHandler = ControlPowerCancelAction;
	ControlPageAdd(page, (ChWidget*)powerCancelButton);
}

/**
 * @brief ControlPowerEnter -- start without a pending question
 */
static void ControlPowerEnter(ControlPage* page) {
	(void)page;
	powerAsk = POWER_ASK_NONE;
	powerMessage[0] = 0;
}

/**
 * @brief ControlPowerPage -- the Power page
 */
ControlPage* ControlPowerPage() {
	ControlPageInit(&powerPage);
	powerPage.title = "Power";
	powerPage.subtitle = "Restart or turn off this device";
	powerPage.Build = ControlPowerBuild;
	powerPage.Paint = ControlPowerPaint;
	powerPage.Enter = ControlPowerEnter;
	return &powerPage;
}
