/**
* @file displays.cpp
*
* BSD 2-Clause License
*
* Copyright (c) 2022-2023, Manas Kamal Choudhury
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
 * Known displays. To add one: boot with it attached, copy the "[edid]:"
 * lines from the serial log (manufacturer, product, name, and the hex
 * dump), fill in the match fields and the modes that look right on it.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include "displays.h"

/*
 * Waveshare 3.5inch HDMI LCD: 480x320 glass behind a scaler. Like the
 * Waveshare 5"/7" panels it asks for 1920x1080 in its EDID and shrinks
 * whatever arrives onto the glass, so 1080p ends up at a quarter size and
 * text is unreadable. The Pi drives it with a 480x320 CVT mode (about
 * 11 MHz), below what the i.MX8MP's Samsung PHY can make (22.25 MHz is its
 * lowest table entry), so take the smallest standard mode instead:
 * 640x480@60 (CEA VIC 1), which the scaler shrinks by only 3/4.
 *
 * Its EDID ids are not known yet: until they are filled in from a boot
 * log, select it with --display=waveshare35.
 */
static const hdmi_video_mode waveshare35_modes[] = {
	{"640x480@60", 25175000, 640, 656, 752, 800, 480, 490, 492, 525, 0, 0, 0, 1, HDMI_ASPECT_4_3},
};

static const hdmi_display_profile known_displays[] = {
	{
		"waveshare35",
		"Waveshare 3.5inch HDMI LCD (480x320, scaler)",
		0, 0, 0,
		waveshare35_modes, (int)(sizeof(waveshare35_modes) / sizeof(waveshare35_modes[0])),
		HDMI_SINK_FROM_EDID,
	},
};

#define N_KNOWN (int)(sizeof(known_displays) / sizeof(known_displays[0]))

static bool str_eq(const char* a, const char* b) {
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

const hdmi_display_profile* hdmi_display_lookup(const edid_info* e) {
#ifdef HDMI_DISPLAY_PROFILE
	static const char selected[] = HDMI_DISPLAY_PROFILE;
	if (selected[0] && !str_eq(selected, "auto")) {
		for (int i = 0; i < N_KNOWN; i++)
			if (str_eq(known_displays[i].id, selected)) {
				UARTDebugOut("[display]: %s (selected at build time) \r\n", known_displays[i].description);
				return &known_displays[i];
			}
		UARTDebugOut("[display]: no profile \"%s\", matching by EDID \r\n", selected);
	}
#endif
	if (!e || !e->valid)
		return 0;
	for (int i = 0; i < N_KNOWN; i++) {
		const hdmi_display_profile* p = &known_displays[i];
		if (!p->pnp && !p->product && !p->name)
			continue;
		if (p->pnp && !str_eq(p->pnp, e->pnp))
			continue;
		if (p->product && p->product != e->product)
			continue;
		if (p->name && !str_eq(p->name, e->name))
			continue;
		UARTDebugOut("[display]: %s (EDID match) \r\n", p->description);
		return p;
	}
	return 0;
}
