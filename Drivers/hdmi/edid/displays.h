/**
* @file displays.h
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

#ifndef __HDMI_DISPLAYS_H__
#define __HDMI_DISPLAYS_H__

#include "edid.h"

#define HDMI_SINK_FROM_EDID -1
#define HDMI_SINK_DVI        0
#define HDMI_SINK_HDMI       1

/*
 * A display we know better than its EDID. Matching compares every field
 * that is set (pnp / product / name); a profile with none of them set is
 * only used when the build selects it by id:
 *
 *   make -C Drivers/hdmi HDMI_DISPLAY=<id>
 *   Scripts/Linux/build_imx8mp.sh --display=<id>
 *
 * A selected profile wins over EDID matching; HDMI_DISPLAY=auto (the
 * default) matches by EDID only.
 */
struct hdmi_display_profile {
	const char* id;
	const char* description;

	/* EDID match */
	const char* pnp;			/* manufacturer id, NULL: any */
	uint16_t product;			/* product code, 0: any */
	const char* name;			/* monitor name descriptor, NULL: any */

	/* modes to try, best first; when none of them can be driven the
	 * normal EDID selection takes over */
	const hdmi_video_mode* modes;
	int n_modes;

	int sink;					/* HDMI_SINK_* */
};

/**
 * hdmi_display_lookup -- the build-selected profile, else the first whose
 * EDID fields match e, else NULL
 */
const hdmi_display_profile* hdmi_display_lookup(const edid_info* e);

#endif
