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
 * ctrltime.cpp -- Date & Time page: the clock, time zone, 12/24 hour
 * format, network time at startup and setting the clock by hand.
 *
 * The kernel wall clock is UTC (_KeGetWalltime / _KeSetWalltime). The time
 * zone is an offset in seconds kept in time.zone; time.ntp tells Init
 * whether to start ntpd at boot.
 */

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <sys/_ketime.h>
#include <sys/ctrlsettings.h>

#define TIME_DEFAULT_ZONE 19800

typedef struct _time_zone_ {
	int offset;
	const char* name;
} TimeZone;

static const TimeZone timeZones[] = {
	{ -43200, "UTC-12:00 Baker Island" },
	{ -36000, "UTC-10:00 Hawaii" },
	{ -28800, "UTC-08:00 Pacific Time" },
	{ -25200, "UTC-07:00 Mountain Time" },
	{ -21600, "UTC-06:00 Central Time" },
	{ -18000, "UTC-05:00 Eastern Time" },
	{ -10800, "UTC-03:00 Buenos Aires, Sao Paulo" },
	{ 0, "UTC+00:00 London, Lisbon" },
	{ 3600, "UTC+01:00 Berlin, Paris, Lagos" },
	{ 7200, "UTC+02:00 Cairo, Athens" },
	{ 10800, "UTC+03:00 Moscow, Nairobi" },
	{ 14400, "UTC+04:00 Dubai" },
	{ 18000, "UTC+05:00 Karachi, Tashkent" },
	{ 19800, "UTC+05:30 India, Sri Lanka" },
	{ 20700, "UTC+05:45 Kathmandu" },
	{ 21600, "UTC+06:00 Dhaka" },
	{ 25200, "UTC+07:00 Bangkok, Jakarta" },
	{ 28800, "UTC+08:00 Beijing, Singapore" },
	{ 32400, "UTC+09:00 Tokyo, Seoul" },
	{ 34200, "UTC+09:30 Adelaide" },
	{ 36000, "UTC+10:00 Sydney" },
	{ 43200, "UTC+12:00 Auckland" },
};
#define TIME_ZONE_COUNT ((int)(sizeof(timeZones) / sizeof(timeZones[0])))

static const char* timeMonths[12] = { "January", "February", "March",	  "April",	 "May",		 "June",
									  "July",	 "August",	 "September", "October", "November", "December" };
static const char* timeDays[7] = { "Thursday", "Friday", "Saturday", "Sunday", "Monday", "Tuesday", "Wednesday" };

static ControlPage timePage;
static int timeZoneIndex;
static bool time24Hour = true;
static bool timeNtp = true;
static char timeMessage[96];
static int64_t timeShownSecond = -1;

static ChButton* timeZonePrev;
static ChButton* timeZoneNext;
static ChOnOffButton* time24Switch;
static ChOnOffButton* timeNtpSwitch;
static ControlField* timeDateField;
static ControlField* timeClockField;
static ChButton* timeSetButton;

/**
 * @brief ControlTimeCivil -- days since 1970-01-01 to year, month, day
 */
static void ControlTimeCivil(int64_t days, int* year, int* month, int* day) {
	days += 719468;
	int64_t era = (days >= 0 ? days : days - 146096) / 146097;
	int64_t doe = days - era * 146097;
	int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int64_t y = yoe + era * 400;
	int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	int64_t mp = (5 * doy + 2) / 153;
	int64_t d = doy - (153 * mp + 2) / 5 + 1;
	int64_t m = mp < 10 ? mp + 3 : mp - 9;
	*year = (int)(y + (m <= 2));
	*month = (int)m;
	*day = (int)d;
}

/**
 * @brief ControlTimeDays -- year, month, day to days since 1970-01-01
 */
static int64_t ControlTimeDays(int year, int month, int day) {
	year -= month <= 2;
	int64_t era = (year >= 0 ? year : year - 399) / 400;
	int64_t yoe = year - era * 400;
	int64_t doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
	int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

/**
 * @brief ControlTimeLocal -- local seconds since the epoch
 */
static int64_t ControlTimeLocal() {
	int64_t sec = 0, nsec = 0;
	_KeGetWalltime(&sec, &nsec);
	return sec + timeZones[timeZoneIndex].offset;
}

/**
 * @brief ControlFormatClock -- local time of day as text
 */
void ControlFormatClock(char* out, int cap, bool withSeconds) {
	int64_t local = ControlTimeLocal();
	int64_t daySec = local % 86400;
	if (daySec < 0)
		daySec += 86400;
	int h = (int)(daySec / 3600), m = (int)(daySec / 60 % 60), s = (int)(daySec % 60);
	if (time24Hour) {
		if (withSeconds)
			snprintf(out, cap, "%02d:%02d:%02d", h, m, s);
		else
			snprintf(out, cap, "%02d:%02d", h, m);
		return;
	}
	const char* half = h < 12 ? "AM" : "PM";
	int h12 = h % 12 == 0 ? 12 : h % 12;
	if (withSeconds)
		snprintf(out, cap, "%d:%02d:%02d %s", h12, m, s, half);
	else
		snprintf(out, cap, "%d:%02d %s", h12, m, half);
}

/**
 * @brief ControlTimeFormatDate -- "Monday, 30 November 2026"
 */
static void ControlTimeFormatDate(char* out, int cap) {
	int64_t local = ControlTimeLocal();
	int64_t days = local / 86400;
	if (local < 0 && local % 86400)
		days--;
	int y, mo, d;
	ControlTimeCivil(days, &y, &mo, &d);
	int wd = (int)(((days % 7) + 7) % 7);
	snprintf(out, cap, "%s, %d %s %d", timeDays[wd], d, timeMonths[mo - 1], y);
}

/**
 * @brief ControlTimeFillFields -- put the current local date and time in the fields
 */
static void ControlTimeFillFields() {
	int64_t local = ControlTimeLocal();
	int64_t days = local / 86400;
	int64_t daySec = local % 86400;
	if (daySec < 0) {
		daySec += 86400;
		days--;
	}
	int y, mo, d;
	ControlTimeCivil(days, &y, &mo, &d);
	char text[24];
	snprintf(text, sizeof(text), "%04d-%02d-%02d", y, mo, d);
	ControlFieldSetText(timeDateField, text);
	snprintf(text, sizeof(text), "%02d:%02d", (int)(daySec / 3600), (int)(daySec / 60 % 60));
	ControlFieldSetText(timeClockField, text);
}

/**
 * @brief ControlTimeReadNumber -- parse digits, advance the cursor
 */
static bool ControlTimeReadNumber(const char** p, int* out) {
	if (**p < '0' || **p > '9')
		return false;
	int v = 0;
	while (**p >= '0' && **p <= '9')
		v = v * 10 + (*(*p)++ - '0');
	*out = v;
	return true;
}

/**
 * @brief ControlTimePaint -- everything on the page except the widgets
 */
static int ControlTimePaint(ControlPage* page, ChCanvas* canv) {
	int x = ControlCardX();
	int w = ControlCardW(page);
	int right = x + w - 16;
	int y = ControlDrawPageHeader(canv, page);
	char clock[24], date[48];

	/* clock card */
	ControlFormatClock(clock, sizeof(clock), true);
	ControlTimeFormatDate(date, sizeof(date));
	ControlDrawCard(canv, x, y, w, 104);
	ControlDrawText(canv, clock, x + 20, y + 50, 36, CONTROL_COLOR_TEXT);
	ControlDrawText(canv, date, x + 20, y + 76, CONTROL_FONT_BODY, CONTROL_COLOR_TEXT_DIM);
	ControlDrawText(canv, timeZones[timeZoneIndex].name, x + 20, y + 94, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
	y += 104 + 20;

	/* settings */
	y = ControlDrawSection(canv, "Settings", y);
	ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT * 3);
	ControlDrawRowLabel(canv, y, "Time zone", timeZones[timeZoneIndex].name);
	timeZoneNext->base.x = right - timeZoneNext->base.w;
	timeZoneNext->base.y = y + (CONTROL_ROW_HEIGHT - timeZoneNext->base.h) / 2;
	timeZonePrev->base.x = timeZoneNext->base.x - 6 - timeZonePrev->base.w;
	timeZonePrev->base.y = timeZoneNext->base.y;
	ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT);
	ControlDrawRowLabel(canv, y + CONTROL_ROW_HEIGHT, "24-hour clock", time24Hour ? "13:00" : "1:00 PM");
	time24Switch->wid.x = right - time24Switch->wid.w;
	time24Switch->wid.y = y + CONTROL_ROW_HEIGHT + (CONTROL_ROW_HEIGHT - time24Switch->wid.h) / 2;
	ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT * 2);
	ControlDrawRowLabel(canv, y + CONTROL_ROW_HEIGHT * 2, "Set time automatically",
						timeNtp ? "From internet time servers when Xeneva starts" : "Off");
	timeNtpSwitch->wid.x = right - timeNtpSwitch->wid.w;
	timeNtpSwitch->wid.y = y + CONTROL_ROW_HEIGHT * 2 + (CONTROL_ROW_HEIGHT - timeNtpSwitch->wid.h) / 2;
	y += CONTROL_ROW_HEIGHT * 3 + 20;

	/* manual setting, while automatic time is off */
	bool manual = !timeNtp;
	ControlPageShowChild(page, (ChWidget*)timeDateField, manual);
	ControlPageShowChild(page, (ChWidget*)timeClockField, manual);
	ControlPageShowChild(page, (ChWidget*)timeSetButton, manual);
	if (manual) {
		y = ControlDrawSection(canv, "Set date and time", y);
		ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT * 2);
		ControlDrawText(canv, "Date", x + 16, y + 29, CONTROL_FONT_BODY, CONTROL_COLOR_TEXT);
		ControlDrawText(canv, "Time", x + 16, y + CONTROL_ROW_HEIGHT + 29, CONTROL_FONT_BODY, CONTROL_COLOR_TEXT);
		int fx = x + 90;
		timeDateField->base.x = fx;
		timeDateField->base.y = y + 8;
		timeDateField->base.w = 150;
		timeClockField->base.x = fx;
		timeClockField->base.y = y + CONTROL_ROW_HEIGHT + 8;
		timeClockField->base.w = 150;
		ControlDrawText(canv, "YYYY-MM-DD", fx + 162, y + 29, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
		ControlDrawText(canv, "HH:MM, 24-hour", fx + 162, y + CONTROL_ROW_HEIGHT + 29, CONTROL_FONT_SMALL,
						CONTROL_COLOR_TEXT_DIM);
		ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT);
		timeSetButton->base.x = right - timeSetButton->base.w;
		timeSetButton->base.y = y + CONTROL_ROW_HEIGHT + (CONTROL_ROW_HEIGHT - timeSetButton->base.h) / 2;
		y += CONTROL_ROW_HEIGHT * 2 + 16;
	}

	if (timeMessage[0]) {
		ControlDrawText(canv, timeMessage, x + 4, y + 14, CONTROL_FONT_SMALL + 1, CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	const char* status = ControlSaveStatus();
	if (status[0]) {
		ControlDrawText(canv, status, x + 4, y + 14, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	return y + CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlTimeZoneStep -- move through the time zone list
 */
static void ControlTimeZoneStep(int step) {
	timeZoneIndex = (timeZoneIndex + step + TIME_ZONE_COUNT) % TIME_ZONE_COUNT;
	ControlSettingsSetInt(CONTROL_KEY_TIME_ZONE, timeZones[timeZoneIndex].offset);
	ControlSaveSettings();
	if (!control.focusedField)
		ControlTimeFillFields();
	ControlPageRender(&timePage);
}

/**
 * @brief ControlTimeZonePrevAction -- previous time zone
 */
static void ControlTimeZonePrevAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	ControlTimeZoneStep(-1);
}

/**
 * @brief ControlTimeZoneNextAction -- next time zone
 */
static void ControlTimeZoneNextAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	ControlTimeZoneStep(1);
}

/**
 * @brief ControlTime24Action -- 24-hour clock switch
 */
static void ControlTime24Action(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	time24Hour = ChOnOffGetValue(time24Switch) != 0;
	ControlSettingsSetInt(CONTROL_KEY_TIME_24H, time24Hour ? 1 : 0);
	ControlSaveSettings();
	ControlPageRender(&timePage);
}

/**
 * @brief ControlTimeNtpAction -- automatic time switch
 */
static void ControlTimeNtpAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	timeNtp = ChOnOffGetValue(timeNtpSwitch) != 0;
	ControlSettingsSetInt(CONTROL_KEY_TIME_NTP, timeNtp ? 1 : 0);
	ControlSaveSettings();
	if (!timeNtp)
		ControlTimeFillFields();
	snprintf(timeMessage, sizeof(timeMessage), "%s",
			 timeNtp ? "Network time is used from the next start" : "Network time stops from the next start");
	ControlPageRender(&timePage);
}

/**
 * @brief ControlTimeSetAction -- Set button, the fields hold local time
 */
static void ControlTimeSetAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	int y, mo, d, h, mi;
	const char* p = timeDateField->text;
	bool ok = ControlTimeReadNumber(&p, &y) && *p++ == '-' && ControlTimeReadNumber(&p, &mo) && *p++ == '-' &&
			  ControlTimeReadNumber(&p, &d) && *p == 0;
	ok = ok && y >= 1970 && y <= 2200 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31;
	if (!ok) {
		snprintf(timeMessage, sizeof(timeMessage), "The date is not valid, the format is YYYY-MM-DD");
		ControlPageRender(&timePage);
		return;
	}
	p = timeClockField->text;
	ok = ControlTimeReadNumber(&p, &h) && *p++ == ':' && ControlTimeReadNumber(&p, &mi) && *p == 0;
	ok = ok && h >= 0 && h < 24 && mi >= 0 && mi < 60;
	if (!ok) {
		snprintf(timeMessage, sizeof(timeMessage), "The time is not valid, the format is HH:MM");
		ControlPageRender(&timePage);
		return;
	}
	int64_t local = ControlTimeDays(y, mo, d) * 86400 + h * 3600 + mi * 60;
	_KeSetWalltime(local - timeZones[timeZoneIndex].offset, 0);
	snprintf(timeMessage, sizeof(timeMessage), "Clock set");
	ControlPageRender(&timePage);
}

/**
 * @brief ControlTimeTick -- redraw once a second for the clock
 */
static void ControlTimeTick(ControlPage* page, uint64_t now) {
	(void)now;
	int64_t sec = 0, nsec = 0;
	_KeGetWalltime(&sec, &nsec);
	if (sec == timeShownSecond)
		return;
	timeShownSecond = sec;
	ControlPageRefresh(page);
}

/**
 * @brief ControlTimeBuild -- create the page widgets
 */
static void ControlTimeBuild(ControlPage* page) {
	timeZonePrev = ControlCreateButton("<", 0, 0, 32, 30, false);
	timeZonePrev->base.ChActionHandler = ControlTimeZonePrevAction;
	ControlPageAdd(page, (ChWidget*)timeZonePrev);
	timeZoneNext = ControlCreateButton(">", 0, 0, 32, 30, false);
	timeZoneNext->base.ChActionHandler = ControlTimeZoneNextAction;
	ControlPageAdd(page, (ChWidget*)timeZoneNext);
	time24Switch = ControlCreateSwitch(0, 0, true);
	time24Switch->wid.ChActionHandler = ControlTime24Action;
	ControlPageAdd(page, (ChWidget*)time24Switch);
	timeNtpSwitch = ControlCreateSwitch(0, 0, true);
	timeNtpSwitch->wid.ChActionHandler = ControlTimeNtpAction;
	ControlPageAdd(page, (ChWidget*)timeNtpSwitch);
	timeDateField = ControlCreateField(0, 0, 150, "2026-01-31", false);
	ControlPageAdd(page, (ChWidget*)timeDateField);
	timeClockField = ControlCreateField(0, 0, 150, "13:45", false);
	ControlPageAdd(page, (ChWidget*)timeClockField);
	timeSetButton = ControlCreateButton("Set", 0, 0, 96, 30, true);
	timeSetButton->base.ChActionHandler = ControlTimeSetAction;
	ControlPageAdd(page, (ChWidget*)timeSetButton);
}

/**
 * @brief ControlTimeEnter -- read the saved settings
 */
static void ControlTimeEnter(ControlPage* page) {
	(void)page;
	int offset = ControlSettingsGetInt(CONTROL_KEY_TIME_ZONE, TIME_DEFAULT_ZONE);
	timeZoneIndex = 0;
	for (int i = 0; i < TIME_ZONE_COUNT; i++)
		if (timeZones[i].offset == offset)
			timeZoneIndex = i;
	time24Hour = ControlSettingsGetInt(CONTROL_KEY_TIME_24H, 1) != 0;
	timeNtp = ControlSettingsGetInt(CONTROL_KEY_TIME_NTP, 1) != 0;
	ControlSwitchSet(time24Switch, time24Hour);
	ControlSwitchSet(timeNtpSwitch, timeNtp);
	ControlTimeFillFields();
	timeMessage[0] = 0;
	timeShownSecond = -1;
}

/**
 * @brief ControlTimePage -- the Date & Time page
 */
ControlPage* ControlTimePage() {
	ControlPageInit(&timePage);
	timePage.title = "Date & Time";
	timePage.subtitle = "Clock, time zone and time format";
	timePage.flags = CONTROL_PAGE_TICKS;
	timePage.Build = ControlTimeBuild;
	timePage.Paint = ControlTimePaint;
	timePage.Enter = ControlTimeEnter;
	timePage.Tick = ControlTimeTick;
	return &timePage;
}
