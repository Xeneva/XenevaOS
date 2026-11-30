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
 * ctrlsettings.h -- the shared system settings store.
 *
 * Settings are "key=value" lines in one file, control.cnf. Every save goes
 * to two places:
 *
 *   /data/SETTINGS/control.cnf       the data volume when it is mounted,
 *   /<letter>/SETTINGS/control.cnf   else the first disk volume (/b../z),
 *                                    so the value survives a reboot
 *   /control.cnf                     the root file system (initrd), so any
 *                                    running program finds it at a fixed path
 *
 * Loading prefers the disk copy and falls back to the root copy, which holds
 * the defaults shipped in the image. Other settings files (wifi.cnf) use the
 * same two locations through ControlSettingsWriteFile / ReadFile.
 *
 * Keys are dotted names grouped by area: sound.volume, time.zone, ...
 */

#ifndef __CTRL_SETTINGS_H__
#define __CTRL_SETTINGS_H__

#include <stdint.h>
#include <stddef.h>
#include <_xeneva.h>

#define CONTROL_SETTINGS_FILE		 "control.cnf"
#define CONTROL_SETTINGS_DIR		 "SETTINGS"
#define CONTROL_SETTINGS_MAX_ENTRIES 128
#define CONTROL_SETTINGS_KEY_MAX	 40
#define CONTROL_SETTINGS_VALUE_MAX	 96
#define CONTROL_SETTINGS_FILE_MAX	 8192

/* ControlSettingsWriteFile / ControlSettingsSave results */
#define CONTROL_SETTINGS_SAVED_DISK	 0	/* disk copy and root copy written */
#define CONTROL_SETTINGS_SAVED_ROOT	 1	/* no disk volume: root copy only */
#define CONTROL_SETTINGS_SAVE_FAILED -1

/* well known keys */
#define CONTROL_KEY_SOUND_VOLUME "sound.volume"
#define CONTROL_KEY_SOUND_MUTE	 "sound.mute"
#define CONTROL_KEY_TIME_ZONE	 "time.zone"
#define CONTROL_KEY_TIME_24H	 "time.24hour"
#define CONTROL_KEY_TIME_NTP	 "time.ntp"
#define CONTROL_KEY_WIFI_AUTO	 "wifi.autojoin"
#define CONTROL_KEY_BT_ENABLED	 "bluetooth.enabled"
#define CONTROL_KEY_WALLPAPER	 "desktop.wallpaper"
#define CONTROL_KEY_SPACE3D		 "desktop.space3d"

#ifdef __cplusplus
XE_EXTERN {
#endif

	/**
	 * @brief ControlSettingsLoad -- read control.cnf into memory, the disk
	 * copy when there is one, else the root copy
	 * @return number of settings read, -1 when neither copy exists
	 */
	XE_LIB int ControlSettingsLoad();

	/**
	 * @brief ControlSettingsGet -- look up a setting
	 * @param key -- setting name
	 * @param def -- returned when the setting is not present
	 */
	XE_LIB const char* ControlSettingsGet(const char* key, const char* def);

	/**
	 * @brief ControlSettingsGetInt -- look up a numeric setting
	 * @param key -- setting name
	 * @param def -- returned when the setting is not present or not a number
	 */
	XE_LIB int ControlSettingsGetInt(const char* key, int def);

	/**
	 * @brief ControlSettingsSet -- change a setting in memory,
	 * ControlSettingsSave writes it out
	 * @param key -- setting name
	 * @param value -- new value
	 * @return 0 on success, -1 when the table is full or the key is too long
	 */
	XE_LIB int ControlSettingsSet(const char* key, const char* value);

	/**
	 * @brief ControlSettingsSetInt -- change a numeric setting in memory
	 * @param key -- setting name
	 * @param value -- new value
	 */
	XE_LIB int ControlSettingsSetInt(const char* key, int value);

	/**
	 * @brief ControlSettingsSave -- write every setting to the disk copy
	 * and the root copy
	 * @return CONTROL_SETTINGS_SAVED_DISK, CONTROL_SETTINGS_SAVED_ROOT or
	 * CONTROL_SETTINGS_SAVE_FAILED
	 */
	XE_LIB int ControlSettingsSave();

	/**
	 * @brief ControlSettingsStorageRoot -- the disk volume settings are
	 * kept on
	 * @param out -- receives the mount path, for example "/b"
	 * @param cap -- size of out
	 * @return 0 on success, -1 when no disk volume is mounted
	 */
	XE_LIB int ControlSettingsStorageRoot(char* out, int cap);

	/**
	 * @brief ControlSettingsWriteFile -- write a whole settings file to the
	 * disk copy and the root copy
	 * @param name -- 8.3 file name, for example "wifi.cnf"
	 * @param data -- file contents
	 * @param len -- size of data in bytes
	 * @return CONTROL_SETTINGS_SAVED_DISK, CONTROL_SETTINGS_SAVED_ROOT or
	 * CONTROL_SETTINGS_SAVE_FAILED
	 */
	XE_LIB int ControlSettingsWriteFile(const char* name, const void* data, size_t len);

	/**
	 * @brief ControlSettingsReadFile -- read a settings file, the disk copy
	 * when there is one, else the root copy. The result is NUL terminated.
	 * @param name -- 8.3 file name
	 * @param buf -- destination
	 * @param cap -- size of buf
	 * @return bytes read, -1 when neither copy exists
	 */
	XE_LIB int ControlSettingsReadFile(const char* name, char* buf, size_t cap);

	/**
	 * @brief ControlSettingsRemoveFile -- delete a settings file from the
	 * disk copy and the root copy
	 * @param name -- 8.3 file name
	 */
	XE_LIB void ControlSettingsRemoveFile(const char* name);

	/**
	 * @brief ControlSettingsSyncRoot -- copy a settings file from the disk
	 * copy to the root copy, so programs that read the root path see the
	 * saved value
	 * @param name -- 8.3 file name
	 * @return 0 when copied, -1 when there is no disk copy
	 */
	XE_LIB int ControlSettingsSyncRoot(const char* name);

#ifdef __cplusplus
}
#endif

#endif
