/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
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

#ifndef __GX_VERSION_H__
#define __GX_VERSION_H__

/*
 * Edit these and rebuild ("make" in GetXeneva/): every string the
 * installer shows comes from here -- window title, welcome page, the
 * install summary and the files it leaves behind. package.sh also reads
 * XENEVA_VERSION to name the package folder.
 */

#define XENEVA_NAME		"Xeneva"
#define XENEVA_VERSION	"v2.0"
#define XENEVA_CODENAME "Saikia"
#define XENEVA_TAGLINE	"The Operating System project"

/* the installer itself */
#define GETXENEVA_NAME	  "Get Xeneva"
#define GETXENEVA_VERSION "1.0"

#define XENEVA_COPYRIGHT "Copyright (C) Xeneva Private Limited"
#define XENEVA_WEBSITE	 "https://github.com/manaskamal/XenevaOS"

#endif
