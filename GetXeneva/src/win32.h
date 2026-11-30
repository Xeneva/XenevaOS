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

/*
 * win32.h -- the slice of the Windows API Get Xeneva calls, declared here
 * so the Windows build needs neither the Windows SDK nor MinGW (import
 * libraries come from the .def files in ../win32/). Names, types and layouts follow
 * the SDK for x64.
 */

#ifndef __GX_WIN32_H__
#define __GX_WIN32_H__

#include <stdint.h>
#include <stddef.h>

#define WINAPI
#define DECL __declspec(dllimport)

typedef int BOOL;
typedef unsigned char BYTE;
typedef unsigned short WORD;
typedef uint32_t DWORD;
typedef int32_t LONG;
typedef unsigned int UINT;
typedef uint64_t WPARAM;
typedef int64_t LPARAM;
typedef int64_t LRESULT;
typedef uint64_t ULONG_PTR;
typedef void* HANDLE;
typedef HANDLE HWND, HINSTANCE, HMODULE, HDC, HICON, HCURSOR, HBRUSH, HMENU;
typedef wchar_t WCHAR;
typedef const WCHAR* LPCWSTR;
typedef WCHAR* LPWSTR;
typedef unsigned short ATOM;
typedef LRESULT (*WNDPROC)(HWND, UINT, WPARAM, LPARAM);
typedef DWORD (*LPTHREAD_START_ROUTINE)(void*);

typedef union {
	struct {
		DWORD LowPart;
		LONG HighPart;
	} u;
	int64_t QuadPart;
} LARGE_INTEGER;

typedef struct { LONG x, y; } POINT;
typedef struct { LONG left, top, right, bottom; } RECT;

typedef struct {
	UINT cbSize, style;
	WNDPROC lpfnWndProc;
	int cbClsExtra, cbWndExtra;
	HINSTANCE hInstance;
	HICON hIcon;
	HCURSOR hCursor;
	HBRUSH hbrBackground;
	LPCWSTR lpszMenuName, lpszClassName;
	HICON hIconSm;
} WNDCLASSEXW;

typedef struct {
	HWND hwnd;
	UINT message;
	WPARAM wParam;
	LPARAM lParam;
	DWORD time;
	POINT pt;
	DWORD lPrivate;
} MSG;

typedef struct {
	HDC hdc;
	BOOL fErase;
	RECT rcPaint;
	BOOL fRestore, fIncUpdate;
	BYTE rgbReserved[32];
} PAINTSTRUCT;

typedef struct {
	DWORD biSize;
	LONG biWidth, biHeight;
	WORD biPlanes, biBitCount;
	DWORD biCompression, biSizeImage;
	LONG biXPelsPerMeter, biYPelsPerMeter;
	DWORD biClrUsed, biClrImportant;
} BITMAPINFOHEADER;

typedef struct {
	BITMAPINFOHEADER bmiHeader;
	DWORD bmiColors[1];
} BITMAPINFO;

typedef struct {
	DWORD cb;
	LPWSTR lpReserved, lpDesktop, lpTitle;
	DWORD dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
	WORD wShowWindow, cbReserved2;
	BYTE* lpReserved2;
	HANDLE hStdInput, hStdOutput, hStdError;
} STARTUPINFOW;

typedef struct {
	HANDLE hProcess, hThread;
	DWORD dwProcessId, dwThreadId;
} PROCESS_INFORMATION;

typedef struct {
	DWORD dwFileAttributes;
	DWORD ftCreationTime[2], ftLastAccessTime[2], ftLastWriteTime[2];
	DWORD nFileSizeHigh, nFileSizeLow;
} WIN32_FILE_ATTRIBUTE_DATA;

/* storage IOCTL structures */
typedef struct {
	int PropertyId; /* StorageDeviceProperty = 0 */
	int QueryType;	/* PropertyStandardQuery = 0 */
	BYTE AdditionalParameters[1];
} STORAGE_PROPERTY_QUERY;

typedef struct {
	DWORD Version, Size;
	BYTE DeviceType, DeviceTypeModifier, RemovableMedia, CommandQueueing;
	DWORD VendorIdOffset, ProductIdOffset, ProductRevisionOffset, SerialNumberOffset;
	int BusType;
	DWORD RawPropertiesLength;
	BYTE RawDeviceProperties[1];
} STORAGE_DEVICE_DESCRIPTOR;

typedef struct {
	DWORD DeviceType, DeviceNumber, PartitionNumber;
} STORAGE_DEVICE_NUMBER;

typedef struct {
	DWORD DiskNumber;
	LARGE_INTEGER StartingOffset, ExtentLength;
} DISK_EXTENT;

typedef struct {
	DWORD NumberOfDiskExtents;
	DISK_EXTENT Extents[1];
} VOLUME_DISK_EXTENTS;

typedef struct {
	LARGE_INTEGER Length;
} GET_LENGTH_INFORMATION;

#define BusTypeUsb 7
#define BusTypeSata 11
#define BusTypeSd 12
#define BusTypeMmc 13
#define BusTypeNvme 17

#define IOCTL_STORAGE_QUERY_PROPERTY		 0x002D1400
#define IOCTL_STORAGE_GET_DEVICE_NUMBER		 0x002D1080
#define IOCTL_DISK_GET_LENGTH_INFO			 0x0007405C
#define IOCTL_DISK_UPDATE_PROPERTIES		 0x00070140
#define IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS 0x00560000
#define FSCTL_LOCK_VOLUME					 0x00090018
#define FSCTL_DISMOUNT_VOLUME				 0x00090020

#define GENERIC_READ		  0x80000000u
#define GENERIC_WRITE		  0x40000000u
#define FILE_SHARE_READ		  1
#define FILE_SHARE_WRITE	  2
#define CREATE_ALWAYS		  2
#define OPEN_EXISTING		  3
#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_FLAG_NO_BUFFERING	 0x20000000u
#define FILE_FLAG_WRITE_THROUGH	 0x80000000u
#define INVALID_HANDLE_VALUE  ((HANDLE)(intptr_t)-1)
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define ERROR_ALREADY_EXISTS  183
#define MEM_COMMIT			  0x1000
#define MEM_RESERVE			  0x2000
#define MEM_RELEASE			  0x8000
#define PAGE_READWRITE		  4
#define CP_UTF8				  65001
#define CREATE_NO_WINDOW	  0x08000000
#define FORMAT_MESSAGE_FROM_SYSTEM	  0x1000
#define FORMAT_MESSAGE_IGNORE_INSERTS 0x200

#define WS_CAPTION		0x00C00000
#define WS_SYSMENU		0x00080000
#define WS_MINIMIZEBOX	0x00020000
#define CW_USEDEFAULT	((int)0x80000000)
#define CS_HREDRAW		2
#define CS_VREDRAW		1
#define SW_SHOW			5
#define PM_REMOVE		1
#define QS_ALLINPUT		0x04FF
#define WAIT_TIMEOUT	258
#define DIB_RGB_COLORS	0
#define BI_RGB			0
#define HTCLIENT		1
#define MB_ICONERROR	0x10
#define IDC_ARROW		((LPCWSTR)(uintptr_t)32512)
#define IDC_HAND		((LPCWSTR)(uintptr_t)32649)

#define WM_DESTROY		0x0002
#define WM_PAINT		0x000F
#define WM_CLOSE		0x0010
#define WM_QUIT			0x0012
#define WM_ERASEBKGND	0x0014
#define WM_SETCURSOR	0x0020
#define WM_KEYDOWN		0x0100
#define WM_CHAR			0x0102
#define WM_MOUSEMOVE	0x0200
#define WM_LBUTTONDOWN	0x0201
#define WM_LBUTTONUP	0x0202
#define WM_MOUSEWHEEL	0x020A

#define VK_BACK	  0x08
#define VK_TAB	  0x09
#define VK_RETURN 0x0D
#define VK_ESCAPE 0x1B
#define VK_END	  0x23
#define VK_HOME	  0x24
#define VK_LEFT	  0x25
#define VK_UP	  0x26
#define VK_RIGHT  0x27
#define VK_DOWN	  0x28
#define VK_DELETE 0x2E

/* kernel32 */
DECL HMODULE GetModuleHandleW(LPCWSTR);
DECL DWORD GetModuleFileNameW(HMODULE, LPWSTR, DWORD);
DECL void ExitProcess(UINT);
DECL HANDLE CreateFileW(LPCWSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
DECL BOOL ReadFile(HANDLE, void*, DWORD, DWORD*, void*);
DECL BOOL WriteFile(HANDLE, const void*, DWORD, DWORD*, void*);
DECL BOOL CloseHandle(HANDLE);
DECL BOOL DeviceIoControl(HANDLE, DWORD, void*, DWORD, void*, DWORD, DWORD*, void*);
DECL BOOL GetFileAttributesExW(LPCWSTR, int, void*);
DECL HANDLE CreateThread(void*, size_t, LPTHREAD_START_ROUTINE, void*, DWORD, DWORD*);
DECL void Sleep(DWORD);
DECL uint64_t GetTickCount64(void);
DECL int MultiByteToWideChar(UINT, DWORD, const char*, int, LPWSTR, int);
DECL int WideCharToMultiByte(UINT, DWORD, LPCWSTR, int, char*, int, const char*, BOOL*);
DECL BOOL CreateDirectoryW(LPCWSTR, void*);
DECL DWORD GetLastError(void);
DECL HANDLE FindFirstVolumeW(LPWSTR, DWORD);
DECL BOOL FindNextVolumeW(HANDLE, LPWSTR, DWORD);
DECL BOOL FindVolumeClose(HANDLE);
DECL DWORD GetEnvironmentVariableW(LPCWSTR, LPWSTR, DWORD);
DECL BOOL CreateProcessW(LPCWSTR, LPWSTR, void*, void*, BOOL, DWORD, void*, LPCWSTR, STARTUPINFOW*, PROCESS_INFORMATION*);
DECL BOOL FlushFileBuffers(HANDLE);
DECL DWORD SearchPathW(LPCWSTR, LPCWSTR, LPCWSTR, DWORD, LPWSTR, LPWSTR*);
DECL void* VirtualAlloc(void*, size_t, DWORD, DWORD);
DECL BOOL VirtualFree(void*, size_t, DWORD);
DECL DWORD FormatMessageW(DWORD, const void*, DWORD, DWORD, LPWSTR, DWORD, void*);

/* user32 */
DECL ATOM RegisterClassExW(const WNDCLASSEXW*);
DECL HWND CreateWindowExW(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, void*);
DECL LRESULT DefWindowProcW(HWND, UINT, WPARAM, LPARAM);
DECL BOOL ShowWindow(HWND, int);
DECL BOOL UpdateWindow(HWND);
DECL BOOL PeekMessageW(MSG*, HWND, UINT, UINT, UINT);
DECL BOOL TranslateMessage(const MSG*);
DECL LRESULT DispatchMessageW(const MSG*);
DECL void PostQuitMessage(int);
DECL HDC BeginPaint(HWND, PAINTSTRUCT*);
DECL BOOL EndPaint(HWND, const PAINTSTRUCT*);
DECL HCURSOR LoadCursorW(HINSTANCE, LPCWSTR);
DECL HICON LoadIconW(HINSTANCE, LPCWSTR);
DECL HCURSOR SetCursor(HCURSOR);
DECL BOOL AdjustWindowRectEx(RECT*, DWORD, BOOL, DWORD);
DECL DWORD MsgWaitForMultipleObjects(DWORD, const HANDLE*, BOOL, DWORD, DWORD);
DECL HDC GetDC(HWND);
DECL int ReleaseDC(HWND, HDC);
DECL HWND SetCapture(HWND);
DECL BOOL ReleaseCapture(void);
DECL int MessageBoxW(HWND, LPCWSTR, LPCWSTR, UINT);

/* gdi32 */
DECL int SetDIBitsToDevice(HDC, int, int, DWORD, DWORD, int, int, UINT, UINT, const void*, const BITMAPINFO*, UINT);

#endif
