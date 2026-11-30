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

#include <sys/ctrlsettings.h>
#include <sys/_kefile.h>
#include <string.h>
#include <stdio.h>

typedef struct _control_setting_ {
	char key[CONTROL_SETTINGS_KEY_MAX];
	char value[CONTROL_SETTINGS_VALUE_MAX];
} ControlSetting;

static ControlSetting ctrlEntries[CONTROL_SETTINGS_MAX_ENTRIES];
static int ctrlEntryCount;
static bool ctrlLoaded;
static char ctrlStorageRoot[8];
static char ctrlFileBuffer[CONTROL_SETTINGS_FILE_MAX];

/**
 * @brief ControlSettingsDirExists -- check that a directory can be opened
 * @param path -- directory path
 */
static bool ControlSettingsDirExists(const char* path) {
	int fd = _KeOpenDir((char*)path);
	if (fd < 0)
		return false;
	_KeCloseFile(fd);
	return true;
}

/**
 * @brief ControlSettingsProbeStorage -- find the disk volume that holds the
 * settings directory. The dedicated data volume (/data) is used when it is
 * mounted; otherwise a lettered volume that already has a settings
 * directory wins, else the directory is created on the first one.
 * @return true when a volume was found
 */
static bool ControlSettingsProbeStorage() {
	char path[24];
	char first = 0;
	if (ControlSettingsDirExists("/data")) {
		snprintf(path, sizeof(path), "/data/%s", CONTROL_SETTINGS_DIR);
		if (!ControlSettingsDirExists(path))
			_KeCreateDir(path);
		if (ControlSettingsDirExists(path)) {
			snprintf(ctrlStorageRoot, sizeof(ctrlStorageRoot), "/data");
			return true;
		}
	}
	for (char letter = 'b'; letter <= 'z'; letter++) {
		snprintf(path, sizeof(path), "/%c", letter);
		if (!ControlSettingsDirExists(path))
			continue;
		if (!first)
			first = letter;
		snprintf(path, sizeof(path), "/%c/%s", letter, CONTROL_SETTINGS_DIR);
		if (ControlSettingsDirExists(path)) {
			snprintf(ctrlStorageRoot, sizeof(ctrlStorageRoot), "/%c", letter);
			return true;
		}
	}
	if (!first)
		return false;
	snprintf(path, sizeof(path), "/%c/%s", first, CONTROL_SETTINGS_DIR);
	_KeCreateDir(path);
	if (!ControlSettingsDirExists(path))
		return false;
	snprintf(ctrlStorageRoot, sizeof(ctrlStorageRoot), "/%c", first);
	return true;
}

/**
 * @brief ControlSettingsStorageRoot -- the disk volume settings are kept on
 * @param out -- receives the mount path, for example "/b"
 * @param cap -- size of out
 * @return 0 on success, -1 when no disk volume is mounted
 */
int ControlSettingsStorageRoot(char* out, int cap) {
	if (ctrlStorageRoot[0]) {
		char path[24];
		snprintf(path, sizeof(path), "%s/%s", ctrlStorageRoot, CONTROL_SETTINGS_DIR);
		if (!ControlSettingsDirExists(path))
			ctrlStorageRoot[0] = 0;
	}
	if (!ctrlStorageRoot[0] && !ControlSettingsProbeStorage())
		return -1;
	if (out && cap > 0)
		snprintf(out, (size_t)cap, "%s", ctrlStorageRoot);
	return 0;
}

/**
 * @brief ControlSettingsDiskPath -- full path of a settings file on the
 * disk volume
 * @return true when a disk volume is available
 */
static bool ControlSettingsDiskPath(const char* name, char* out, int cap) {
	char root[8];
	if (ControlSettingsStorageRoot(root, sizeof(root)) != 0)
		return false;
	snprintf(out, (size_t)cap, "%s/%s/%s", root, CONTROL_SETTINGS_DIR, name);
	return true;
}

/**
 * @brief ControlSettingsWritePath -- replace one file with new contents
 * @return true when every byte was written
 */
static bool ControlSettingsWritePath(const char* path, const void* data, size_t len) {
	/* FAT does not truncate a file opened for writing, so the old copy goes first */
	_KeRemoveFile((char*)path);
	int fd = _KeOpenFile((char*)path, FILE_OPEN_WRITE | FILE_OPEN_CREAT);
	if (fd < 0)
		return false;
	size_t written = 0;
	if (len)
		written = _KeWriteFile(fd, (void*)data, len);
	_KeCloseFile(fd);
	return written == len;
}

/**
 * @brief ControlSettingsReadPath -- read a whole file, NUL terminated
 * @return bytes read, -1 when the file does not exist
 */
static int ControlSettingsReadPath(const char* path, char* buf, size_t cap) {
	if (!buf || cap == 0)
		return -1;
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return -1;
	XEFileStatus st;
	memset(&st, 0, sizeof(st));
	_KeFileStat(fd, &st);
	size_t want = cap - 1;
	if (st.size && st.size < want)
		want = st.size;
	size_t got = _KeReadFile(fd, buf, want);
	_KeCloseFile(fd);
	if (got > want)
		got = 0;
	buf[got] = 0;
	return (int)got;
}

/**
 * @brief ControlSettingsWriteFile -- write a whole settings file to the disk
 * copy and the root copy
 */
int ControlSettingsWriteFile(const char* name, const void* data, size_t len) {
	char path[64];
	bool disk = false;
	if (ControlSettingsDiskPath(name, path, sizeof(path)))
		disk = ControlSettingsWritePath(path, data, len);
	snprintf(path, sizeof(path), "/%s", name);
	bool root = ControlSettingsWritePath(path, data, len);
	if (disk)
		return CONTROL_SETTINGS_SAVED_DISK;
	if (root)
		return CONTROL_SETTINGS_SAVED_ROOT;
	return CONTROL_SETTINGS_SAVE_FAILED;
}

/**
 * @brief ControlSettingsReadFile -- read a settings file, the disk copy when
 * there is one, else the root copy
 */
int ControlSettingsReadFile(const char* name, char* buf, size_t cap) {
	char path[64];
	if (ControlSettingsDiskPath(name, path, sizeof(path))) {
		int got = ControlSettingsReadPath(path, buf, cap);
		if (got >= 0)
			return got;
	}
	snprintf(path, sizeof(path), "/%s", name);
	return ControlSettingsReadPath(path, buf, cap);
}

/**
 * @brief ControlSettingsRemoveFile -- delete a settings file from the disk
 * copy and the root copy
 */
void ControlSettingsRemoveFile(const char* name) {
	char path[64];
	if (ControlSettingsDiskPath(name, path, sizeof(path)))
		_KeRemoveFile(path);
	snprintf(path, sizeof(path), "/%s", name);
	_KeRemoveFile(path);
}

/**
 * @brief ControlSettingsSyncRoot -- copy a settings file from the disk copy
 * to the root copy
 */
int ControlSettingsSyncRoot(const char* name) {
	char path[64];
	if (!ControlSettingsDiskPath(name, path, sizeof(path)))
		return -1;
	int got = ControlSettingsReadPath(path, ctrlFileBuffer, sizeof(ctrlFileBuffer));
	if (got < 0)
		return -1;
	snprintf(path, sizeof(path), "/%s", name);
	return ControlSettingsWritePath(path, ctrlFileBuffer, (size_t)got) ? 0 : -1;
}

/**
 * @brief ControlSettingsFind -- index of a key in the table, -1 if absent
 */
static int ControlSettingsFind(const char* key) {
	for (int i = 0; i < ctrlEntryCount; i++) {
		if (strcmp(ctrlEntries[i].key, key) == 0)
			return i;
	}
	return -1;
}

/**
 * @brief ControlSettingsTrim -- strip spaces and tabs from both ends
 */
static char* ControlSettingsTrim(char* s) {
	while (*s == ' ' || *s == '\t')
		s++;
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t'))
		s[--n] = 0;
	return s;
}

/**
 * @brief ControlSettingsParse -- fill the table from file text
 */
static void ControlSettingsParse(char* text) {
	char* line = text;
	while (line && *line) {
		char* end = line;
		while (*end && *end != '\n' && *end != '\r')
			end++;
		char saved = *end;
		*end = 0;
		char* l = ControlSettingsTrim(line);
		char* eq = strchr(l, '=');
		if (l[0] && l[0] != '#' && eq) {
			*eq = 0;
			ControlSettingsSet(ControlSettingsTrim(l), ControlSettingsTrim(eq + 1));
		}
		if (!saved)
			break;
		line = end + 1;
	}
}

/**
 * @brief ControlSettingsLoad -- read control.cnf into memory
 */
int ControlSettingsLoad() {
	ctrlEntryCount = 0;
	ctrlLoaded = true;
	int got = ControlSettingsReadFile(CONTROL_SETTINGS_FILE, ctrlFileBuffer, sizeof(ctrlFileBuffer));
	if (got < 0)
		return -1;
	ControlSettingsParse(ctrlFileBuffer);
	return ctrlEntryCount;
}

/**
 * @brief ControlSettingsGet -- look up a setting
 */
const char* ControlSettingsGet(const char* key, const char* def) {
	if (!ctrlLoaded)
		ControlSettingsLoad();
	int i = ControlSettingsFind(key);
	if (i < 0)
		return def;
	return ctrlEntries[i].value;
}

/**
 * @brief ControlSettingsGetInt -- look up a numeric setting
 */
int ControlSettingsGetInt(const char* key, int def) {
	const char* v = ControlSettingsGet(key, NULL);
	if (!v || !v[0])
		return def;
	bool neg = false;
	if (*v == '-' || *v == '+') {
		neg = (*v == '-');
		v++;
	}
	if (*v < '0' || *v > '9')
		return def;
	int n = 0;
	while (*v >= '0' && *v <= '9')
		n = n * 10 + (*v++ - '0');
	return neg ? -n : n;
}

/**
 * @brief ControlSettingsSet -- change a setting in memory
 */
int ControlSettingsSet(const char* key, const char* value) {
	if (!ctrlLoaded)
		ControlSettingsLoad();
	if (!key || !key[0] || strlen(key) >= CONTROL_SETTINGS_KEY_MAX)
		return -1;
	if (!value)
		value = "";
	int i = ControlSettingsFind(key);
	if (i < 0) {
		if (ctrlEntryCount >= CONTROL_SETTINGS_MAX_ENTRIES)
			return -1;
		i = ctrlEntryCount++;
		snprintf(ctrlEntries[i].key, sizeof(ctrlEntries[i].key), "%s", key);
	}
	snprintf(ctrlEntries[i].value, sizeof(ctrlEntries[i].value), "%s", value);
	return 0;
}

/**
 * @brief ControlSettingsSetInt -- change a numeric setting in memory
 */
int ControlSettingsSetInt(const char* key, int value) {
	char v[16];
	snprintf(v, sizeof(v), "%d", value);
	return ControlSettingsSet(key, v);
}

/**
 * @brief ControlSettingsSave -- write every setting to the disk copy and the
 * root copy
 */
int ControlSettingsSave() {
	if (!ctrlLoaded)
		ControlSettingsLoad();
	size_t len = 0;
	len += snprintf(ctrlFileBuffer + len, sizeof(ctrlFileBuffer) - len,
					"# Xeneva system settings, written by Control\n");
	for (int i = 0; i < ctrlEntryCount && len < sizeof(ctrlFileBuffer); i++) {
		len += snprintf(ctrlFileBuffer + len, sizeof(ctrlFileBuffer) - len, "%s=%s\n",
						ctrlEntries[i].key, ctrlEntries[i].value);
	}
	if (len > sizeof(ctrlFileBuffer) - 1)
		len = sizeof(ctrlFileBuffer) - 1;
	return ControlSettingsWriteFile(CONTROL_SETTINGS_FILE, ctrlFileBuffer, len);
}
