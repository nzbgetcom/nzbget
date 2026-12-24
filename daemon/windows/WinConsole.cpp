/*
 *  This file is part of nzbget. See <https://nzbget.com>.
 *
 *  Copyright (C) 2014-2019 Andrey Prygunkov <hugbug@users.sourceforge.net>
 *  Copyright (C) 2026 Denis <denis@nzbget.com>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */


#include "nzbget.h"
#include <format>
#include "Log.h"
#include "Options.h"
#include "WorkState.h"
#include "FeedCoordinator.h"
#include "StatMeter.h"
#include "WinConsole.h"
#include "WinService.h"
#include "FileSystem.h"
#include "Util.h"
#include "resource.h"

extern char* (*g_Arguments)[];
extern int g_ArgumentCount;
extern void ExitProc();
extern void Reload();
extern WinConsole* g_WinConsole;

char SERVICE_ARG[] = "-s";

namespace
{
constexpr size_t MAX_SPEEDS = 64; // one per second, more than the widest icon has columns
constexpr int64_t MIN_TOP_SPEED = 1024 * 1024; // so that the first bytes of a download do not fill the icon

// Real size of a tray icon in pixels. Windows tells a program like this one always 16 and enlarges its icons, which
// makes them blurry. So the thread asks as a program that knows the scaling. The functions exist since Windows 10.
int TrayIconSize()
{
	using SetContextFunc = HANDLE(WINAPI*)(HANDLE);
	using GetDpiFunc = UINT(WINAPI*)();
	using GetMetricsFunc = int(WINAPI*)(int, UINT);
	const HMODULE user32 = GetModuleHandle("user32.dll");
	const auto setContext = reinterpret_cast<SetContextFunc>(GetProcAddress(user32, "SetThreadDpiAwarenessContext"));
	const auto getDpi = reinterpret_cast<GetDpiFunc>(GetProcAddress(user32, "GetDpiForSystem"));
	const auto getMetrics = reinterpret_cast<GetMetricsFunc>(GetProcAddress(user32, "GetSystemMetricsForDpi"));

	int size = GetSystemMetrics(SM_CXSMICON);
	if (setContext && getDpi && getMetrics)
	{
		const HANDLE SYSTEM_AWARE = reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-2)); // DPI_AWARENESS_CONTEXT_SYSTEM_AWARE
		if (const HANDLE previous = setContext(SYSTEM_AWARE))
		{
			size = getMetrics(SM_CXSMICON, getDpi());
			setContext(previous);
		}
	}
	return std::clamp(size, 16, 64);
}

HICON CreateIconFromPixels(const SpeedIcon::Pixels& pixels, int size)
{
	BITMAPINFO info{};
	info.bmiHeader.biSize = sizeof(info.bmiHeader);
	info.bmiHeader.biWidth = size;
	info.bmiHeader.biHeight = -size; // the first line is the top one
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;

	void* bits = nullptr;
	const HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
	// Not used because the pixels have their own transparency, but an icon needs one. Each line has an even number of bytes.
	const std::vector<BYTE> maskBits(static_cast<size_t>((size + 15) / 16) * 2 * size, 0);
	const HBITMAP mask = CreateBitmap(size, size, 1, 1, maskBits.data());

	HICON icon = nullptr;
	if (color && mask)
	{
		memcpy(bits, pixels.data(), pixels.size() * sizeof(pixels[0]));
		ICONINFO iconInfo{};
		iconInfo.fIcon = TRUE;
		iconInfo.hbmColor = color;
		iconInfo.hbmMask = mask;
		icon = CreateIconIndirect(&iconInfo);
	}
	if (color) DeleteObject(color);
	if (mask) DeleteObject(mask);
	return icon;
}
}

#define UM_TRAYICON (WM_USER + 1)
#define UM_QUIT (WM_USER + 2)
#define UM_SHOWWEBUI (WM_USER + 3)
#define UM_PREFSCHANGED (WM_USER + 4)

#pragma comment(linker, \
  "\"/manifestdependency:type='Win32' "\
  "name='Microsoft.Windows.Common-Controls' version='6.0.0.0' "\
  "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

bool mayStartBrowser = true;

BOOL WINAPI WinConsole::ConsoleCtrlHandler(DWORD dwCtrlType)
{
	switch (dwCtrlType)
	{
		case CTRL_C_EVENT:
		case CTRL_BREAK_EVENT:
		case CTRL_CLOSE_EVENT:
		case CTRL_LOGOFF_EVENT:
		case CTRL_SHUTDOWN_EVENT:
			ExitProc();
			while (g_WinConsole)
			{
				Util::Sleep(20);
			}
			return TRUE;

		default:
			return FALSE;
	}
}

WinConsole::~WinConsole()
{
	if (m_initialArguments)
	{
		g_Arguments = (char*(*)[])m_initialArguments;
		g_ArgumentCount = m_initialArgumentCount;
	}
	free(m_defaultArguments);
	delete m_iconData;
	delete m_speedIconData;
}

void WinConsole::InitAppMode()
{
	SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

	m_instance = (HINSTANCE)GetModuleHandle(0);
	DWORD processId;
	GetWindowThreadProcessId(GetConsoleWindow(), &processId);

	if (GetCurrentProcessId() == processId && g_ArgumentCount == 1)
	{
		m_initialArguments = (char**)g_Arguments;
		m_initialArgumentCount = g_ArgumentCount;

		// make command line to start in server mode
		m_defaultArguments = (char**)malloc(sizeof(char*) * 3);
		m_defaultArguments[0] = (*g_Arguments)[0];
		m_defaultArguments[1] = SERVICE_ARG;
		m_defaultArguments[2] = nullptr;
		g_Arguments = (char*(*)[])m_defaultArguments;
		g_ArgumentCount = 2;
		m_appMode = true;
	}
	else if (GetCurrentProcessId() == processId && g_ArgumentCount > 1)
	{
		for (int i = 1; i < g_ArgumentCount; i++)
		{
			if (!strcmp((*g_Arguments)[i], "-D"))
			{
				break;
			}
			else if (!strcmp((*g_Arguments)[i], "-app"))
			{
				m_appMode = true;
			}
			else if (!strcmp((*g_Arguments)[i], "-auto"))
			{
				m_autoParam = true;
			}
			else if (!strcmp((*g_Arguments)[i], "-A"))
			{
				m_addParam = true;
			}
		}

		if (m_appMode || m_autoParam)
		{
			m_initialArguments = (char**)g_Arguments;
			m_initialArgumentCount = g_ArgumentCount;

			// remove "-app" from command line
			int argc = g_ArgumentCount - (m_appMode ? 1 : 0) - (m_autoParam ? 1 : 0);
			m_defaultArguments = (char**)malloc(sizeof(char*) * (argc + 2));

			int p = 0;
			for (int i = 0; i < g_ArgumentCount; i++)
			{
				if (strcmp((*g_Arguments)[i], "-app") &&
					strcmp((*g_Arguments)[i], "-auto"))
				{
					m_defaultArguments[p++] = (*g_Arguments)[i];
				}
			}
			m_defaultArguments[p] = nullptr;
			g_Arguments = (char*(*)[])m_defaultArguments;
			g_ArgumentCount = p;
		}
	}

	if (m_addParam)
	{
		RunAnotherInstance();
		return;
	}

	// m_appMode indicates whether the program was started as a standalone app
	// (not from a dos box window). In that case we hide the console window,
	// show the tray icon and start in server mode

	if (m_appMode)
	{
		CreateResources();
		CheckRunning();
	}
}

void WinConsole::Run()
{
	if (!m_appMode || m_addParam)
	{
		return;
	}

	CreateTrayIcon();

	LoadPrefs();
	m_trayIcons = g_Options->GetTrayIcons();
	m_speedSettings = g_Options->GetTraySpeed();
	ApplyPrefs();

	BuildMenu();

	if (m_showWebUI && !m_autoParam && mayStartBrowser)
	{
		ShowWebUI();
	}
	mayStartBrowser = false;

	int counter = 0;
	while (!IsStopped())
	{
		MSG msg;
		if (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
		}
		else
		{
			Util::Sleep(20);
			counter += 20;
			if (counter >= 200)
			{
				UpdateTrayIcon();
				counter = 0;
			}
		}
	}

	ShowTrayIcon(m_iconData, m_iconVisible, false, false);
	ShowTrayIcon(m_speedIconData, m_speedIconVisible, false, false);
	if (m_speedIcon)
	{
		DestroyIcon(m_speedIcon);
	}
}

void WinConsole::Stop()
{
	if (m_appMode)
	{
		PostMessage(m_trayWindow, WM_QUIT, 0, 0);
	}

	Thread::Stop();
}

void WinConsole::CreateResources()
{
	m_menu = LoadMenu(m_instance, MAKEINTRESOURCE(IDR_TRAYMENU));
	m_menu = GetSubMenu(m_menu, 0);

	HDC hdc = GetDC(nullptr);
	long height = -MulDiv(8, GetDeviceCaps(hdc, LOGPIXELSY), 72);
	m_linkFont = CreateFont(height, 0, 0, 0, 0, 0, TRUE, 0, 0, 0, 0, 0, 0, "Tahoma");
	height = -MulDiv(11, GetDeviceCaps(hdc, LOGPIXELSY), 72);
	m_nameFont = CreateFont(height, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, 0, "Tahoma");
	height = -MulDiv(10, GetDeviceCaps(hdc, LOGPIXELSY), 72);
	m_titleFont = CreateFont(height, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, 0, 0, "Tahoma");
	ReleaseDC(nullptr, hdc);

	m_handCursor = LoadCursor(nullptr, IDC_HAND);
	m_aboutIcon = (HICON)LoadImage(m_instance, MAKEINTRESOURCE(IDI_MAINICON), IMAGE_ICON, 64, 64, 0);
	m_runningIcon = (HICON)LoadImage(m_instance, MAKEINTRESOURCE(IDI_MAINICON), IMAGE_ICON, 48, 48, 0);

	m_idleIcon = LoadIcon(m_instance, MAKEINTRESOURCE(IDI_TRAYICON_IDLE));
	m_workingIcon = LoadIcon(m_instance, MAKEINTRESOURCE(IDI_TRAYICON_WORKING));
	m_pausedIcon = LoadIcon(m_instance, MAKEINTRESOURCE(IDI_TRAYICON_PAUSED));
}

void WinConsole::CreateTrayIcon()
{
	m_taskbarCreatedMessage = RegisterWindowMessageA("TaskbarCreated") ;

	char className[] = "NZBGet tray window";
	WNDCLASSEX wnd;
	memset(&wnd, 0, sizeof(wnd));
	wnd.hInstance = m_instance;
	wnd.lpszClassName = className;
	wnd.lpfnWndProc = TrayWndProcStat;
	wnd.style = 0;
	wnd.cbSize = sizeof(WNDCLASSEX);
	RegisterClassEx(&wnd);

	m_trayWindow = CreateWindowEx(0, className, "NZBGet", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
		CW_USEDEFAULT, CW_USEDEFAULT, nullptr, nullptr, m_instance, nullptr);

	m_iconData = new NOTIFYICONDATA;
	memset(m_iconData, 0, sizeof(NOTIFYICONDATA));
	m_iconData->cbSize = sizeof(NOTIFYICONDATA);
	m_iconData->hWnd = m_trayWindow;
	m_iconData->uID = 100;
	m_iconData->uCallbackMessage = UM_TRAYICON;
	m_iconData->hIcon = m_workingIcon;
	strncpy(m_iconData->szTip, "NZBGet", sizeof(m_iconData->szTip));
	m_iconData->uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;

	// same window and same reactions to clicks, only another number and picture
	m_speedIconData = new NOTIFYICONDATA(*m_iconData);
	m_speedIconData->uID = 101;
}

LRESULT CALLBACK WinConsole::TrayWndProcStat(HWND hwndWin, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	return g_WinConsole->TrayWndProc(hwndWin, uMsg, wParam, lParam);
}

LRESULT WinConsole::TrayWndProc(HWND hwndWin, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	if (uMsg == m_taskbarCreatedMessage)
	{
		// the taskbar was restarted and has forgotten the icons
		m_iconVisible = false;
		m_speedIconVisible = false;
		ApplyPrefs();
		return 0;
	}

	switch (uMsg)
	{
		case UM_TRAYICON:
			if (lParam == WM_LBUTTONUP && !m_doubleClick)
			{
				g_WorkState->SetPauseDownload(!g_WorkState->GetPauseDownload());
				g_WorkState->SetPausePostProcess(g_WorkState->GetPauseDownload());
				g_WorkState->SetPauseScan(g_WorkState->GetPauseDownload());
				g_WorkState->SetResumeTime(0);
				UpdateTrayIcon();
			}
			else if (lParam == WM_LBUTTONDBLCLK && m_doubleClick)
			{
				ShowWebUI();
			}
			else if (lParam == WM_RBUTTONDOWN)
			{
				ShowMenu();
			}
			return 0;

		case UM_QUIT:
		case WM_ENDSESSION:
			ExitProc();
			return 0;

		case UM_SHOWWEBUI:
			ShowWebUI();
			return 0;

		case UM_PREFSCHANGED:
			LoadPrefs();
			ApplyPrefs();
			return 0;

		default:
			return DefWindowProc(hwndWin, uMsg, wParam, lParam);
	}
}

void WinConsole::ShowMenu()
{
	POINT curPoint;
	GetCursorPos(&curPoint);
	SetForegroundWindow(m_trayWindow);

	UINT itemId = TrackPopupMenu(m_menu, TPM_RETURNCMD | TPM_NONOTIFY, curPoint.x, curPoint.y, 0, m_trayWindow, nullptr);

	switch(itemId)
	{
		case ID_SHOWWEBUI:
			ShowWebUI();
			break;

		case ID_SHOW_DESTDIR:
			ShowInExplorer(g_Options->GetDestDir());
			break;

		case ID_SHOW_INTERDIR:
			ShowInExplorer(g_Options->GetInterDir());
			break;

		case ID_SHOW_NZBDIR:
			ShowInExplorer(g_Options->GetNzbDir());
			break;

		case ID_SHOW_CONFIGFILE:
			ShowInExplorer(g_Options->GetConfigFilename());
			break;

		case ID_SHOW_LOGFILE:
			{
				const auto logFilename = g_Log->GetLogFilename();
				ShowInExplorer(logFilename.c_str());
				break;
			}

		case ID_SHOW_SCRIPTDIR:
			{
				CString firstScriptDir = g_Options->GetScriptDir();
				// Taking the first path from the list
				if (char* p = strpbrk(firstScriptDir, ";,")) *p = '\0';
				ShowInExplorer(firstScriptDir);
				break;
			}

		case ID_INFO_HOMEPAGE:
			ShellExecute(0, "open", "https://nzbget.com", nullptr, nullptr, SW_SHOWNORMAL);
			break;

		case ID_INFO_DOWNLOADS:
			ShellExecute(0, "open", "https://nzbget.com/download/", nullptr, nullptr, SW_SHOWNORMAL);
			break;

		case ID_INFO_FORUM:
			ShellExecute(0, "open", "https://github.com/nzbgetcom/nzbget/discussions", nullptr, nullptr, SW_SHOWNORMAL);
			break;

		case ID_ABOUT:
			ShowAboutBox();
			break;

		case ID_PREFERENCES:
			ShowPrefsDialog();
			break;

		case ID_EXIT:
			ExitProc();
			break;

		case ID_TROUBLESHOOTING_RESTART:
			mayStartBrowser = true;
			Reload();
			break;

		case ID_TROUBLESHOOTING_OPENCONFIG:
			OpenConfigFileInTextEdit();
			break;

		case ID_TROUBLESHOOTING_FACTORYRESET:
			ShowFactoryResetDialog();
			break;
	}

	if (itemId >= ID_SHOW_DESTDIR + 1000 && itemId < ID_SHOW_DESTDIR + 2000)
	{
		ShowCategoryDir(itemId - (ID_SHOW_DESTDIR + 1000));
	}
}

void WinConsole::ShowWebUI()
{
	const char* iP = g_Options->GetControlIp();
	if (!strcmp(g_Options->GetControlIp(), "localhost") ||
		!strcmp(g_Options->GetControlIp(), "0.0.0.0"))
	{
		iP = "127.0.0.1";
	}

	BString<1024> url("http://%s:%i", iP, g_Options->GetControlPort());
	ShellExecute(0, "open", url, nullptr, nullptr, SW_SHOWNORMAL);
}

void WinConsole::ShowInExplorer(const char* filename)
{
	BString<1024> fileName2 = filename;
	FileSystem::NormalizePathSeparators(fileName2);

	if (!FileSystem::FileExists(fileName2) && !FileSystem::DirectoryExists(fileName2))
	{
		BString<1024> message("Directory or file %s doesn't exist (yet).", *fileName2);
		MessageBox(m_trayWindow, message, "Information", MB_ICONINFORMATION);
		return;
	}

	WString wideFilename = FileSystem::UtfPathToWidePath(fileName2);

	CoInitialize(nullptr);
	LPITEMIDLIST pidl;
	HRESULT H = SHParseDisplayName(wideFilename, nullptr, &pidl, 0, nullptr);
	H = SHOpenFolderAndSelectItems(pidl, 0, 0, 0);
}

void WinConsole::ShowAboutBox()
{
	if (m_modal)
	{
		return;
	}

	m_modal = true;
	DialogBox(m_instance, MAKEINTRESOURCE(IDD_ABOUTBOX), m_trayWindow, AboutDialogProcStat);
	m_modal = false;
}

INT_PTR CALLBACK WinConsole::AboutDialogProcStat(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	return g_WinConsole->AboutDialogProc(hwndDlg, uMsg, wParam, lParam);
}

INT_PTR WinConsole::AboutDialogProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	switch(uMsg)
	{
		case WM_INITDIALOG:
			SendDlgItemMessage(hwndDlg, IDC_ABOUT_NAME, WM_SETFONT, (WPARAM)m_nameFont, 0);
			SetDlgItemText(hwndDlg, IDC_ABOUT_VERSION, BString<100>("Version %s", Util::VersionRevision()));
			SendDlgItemMessage(hwndDlg, IDC_ABOUT_ICON, STM_SETICON, (WPARAM)m_aboutIcon, 0);
			SendDlgItemMessage(hwndDlg, IDC_ABOUT_HOMEPAGE, WM_SETFONT, (WPARAM)m_linkFont, 0);
			SendDlgItemMessage(hwndDlg, IDC_ABOUT_GPL, WM_SETFONT, (WPARAM)m_linkFont, 0);
			return FALSE;

		case WM_CLOSE:
			EndDialog(hwndDlg, 0);
			return TRUE;

		case WM_COMMAND:
			if (LOWORD(wParam) == IDOK)
			{
				EndDialog(hwndDlg, 0);
			}
			else if (LOWORD(wParam) == IDC_ABOUT_HOMEPAGE && HIWORD(wParam) == STN_CLICKED)
			{
				ShellExecute(0, "open", "https://nzbget.com", nullptr, nullptr, SW_SHOWNORMAL);
			}
			else if (LOWORD(wParam) == IDC_ABOUT_GPL && HIWORD(wParam) == STN_CLICKED)
			{
				ShellExecute(0, "open", "http://www.gnu.org/licenses/gpl-2.0.html", nullptr, nullptr, SW_SHOWNORMAL);
			}
			return TRUE;

		case WM_CTLCOLORSTATIC:
			if ((HWND)lParam == GetDlgItem(hwndDlg, IDC_ABOUT_HOMEPAGE) ||
				(HWND)lParam == GetDlgItem(hwndDlg, IDC_ABOUT_GPL))
			{
				SetTextColor((HDC)wParam, RGB(0, 0, 255));
				SetBkColor((HDC)wParam, GetSysColor(COLOR_BTNFACE));
				return (INT_PTR)GetSysColorBrush(COLOR_BTNFACE);
			}
			return FALSE;

		case WM_SETCURSOR:
			if ((HWND)wParam == GetDlgItem(hwndDlg, IDC_ABOUT_HOMEPAGE) ||
				(HWND)wParam == GetDlgItem(hwndDlg, IDC_ABOUT_GPL))
			{
				SetCursor(m_handCursor);
				SetWindowLongPtr(hwndDlg, DWLP_MSGRESULT, TRUE);
				return TRUE;
			}
			return FALSE;

		default:
			return FALSE;
	}
}

void WinConsole::ShowPrefsDialog()
{
	if (m_modal)
	{
		return;
	}

	m_modal = true;
	DialogBox(m_instance, MAKEINTRESOURCE(IDD_PREFDIALOG), m_trayWindow, PrefsDialogProcStat);
	m_modal = false;
}

INT_PTR CALLBACK WinConsole::PrefsDialogProcStat(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	return g_WinConsole->PrefsDialogProc(hwndDlg, uMsg, wParam, lParam);
}

INT_PTR WinConsole::PrefsDialogProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	switch(uMsg)
	{
		case WM_INITDIALOG:
			LoadPrefs();

			SendDlgItemMessage(hwndDlg, IDC_PREF_AUTOSTART, BM_SETCHECK, m_autostart, 0);
			SendDlgItemMessage(hwndDlg, IDC_PREF_TRAY, BM_SETCHECK, m_showTrayIcon, 0);
			SendDlgItemMessage(hwndDlg, IDC_PREF_CONSOLE, BM_SETCHECK, m_showConsole, 0);
			SendDlgItemMessage(hwndDlg, IDC_PREF_WEBUI, BM_SETCHECK, m_showWebUI, 0);
			SendDlgItemMessage(hwndDlg, IDC_PREF_TRAYPAUSE, BM_SETCHECK, !m_doubleClick, 0);
			SendDlgItemMessage(hwndDlg, IDC_PREF_TRAYWEBUI, BM_SETCHECK, m_doubleClick, 0);

			return FALSE;

		case WM_CLOSE:
			EndDialog(hwndDlg, 0);
			return TRUE;

		case WM_COMMAND:
			if (LOWORD(wParam) == IDOK)
			{
				m_autostart = SendDlgItemMessage(hwndDlg, IDC_PREF_AUTOSTART, BM_GETCHECK, 0, 0) == BST_CHECKED;
				m_showTrayIcon = SendDlgItemMessage(hwndDlg, IDC_PREF_TRAY, BM_GETCHECK, 0, 0) == BST_CHECKED;
				m_showConsole = SendDlgItemMessage(hwndDlg, IDC_PREF_CONSOLE, BM_GETCHECK, 0, 0) == BST_CHECKED;
				m_showWebUI = SendDlgItemMessage(hwndDlg, IDC_PREF_WEBUI, BM_GETCHECK, 0, 0) == BST_CHECKED;
				m_doubleClick = SendDlgItemMessage(hwndDlg, IDC_PREF_TRAYWEBUI, BM_GETCHECK, 0, 0) == BST_CHECKED;

				SavePrefs();
				if (!m_running)
				{
					ApplyPrefs();
				}

				EndDialog(hwndDlg, 0);
			}
			else if (LOWORD(wParam) == IDCANCEL)
			{
				EndDialog(hwndDlg, 0);
			}
			return TRUE;

		default:
			return FALSE;
	}
}

void WinConsole::SavePrefs()
{
	DWORD val;
	HKEY hKey;
	RegCreateKey(HKEY_CURRENT_USER, "Software\\NZBGet", &hKey);

	val = m_showTrayIcon;
	RegSetValueEx(hKey, "ShowTrayIcon", 0, REG_DWORD, (BYTE*)&val, sizeof(val));

	val = m_showConsole;
	RegSetValueEx(hKey, "ShowConsole", 0, REG_DWORD, (BYTE*)&val, sizeof(val));

	val = m_showWebUI;
	RegSetValueEx(hKey, "ShowWebUI", 0, REG_DWORD, (BYTE*)&val, sizeof(val));

	val = m_doubleClick;
	RegSetValueEx(hKey, "TrayDoubleClick", 0, REG_DWORD, (BYTE*)&val, sizeof(val));

	RegCloseKey(hKey);

	// Autostart-setting
	RegCreateKey(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", &hKey);
	if (m_autostart)
	{
		char filename[MAX_PATH + 1];
		GetModuleFileName(nullptr, filename, sizeof(filename));
		BString<1024> startCommand("\"%s\" \"%s\" -app -auto", filename, SERVICE_ARG);
		RegSetValueEx(hKey, "NZBGet", 0, REG_SZ, (BYTE*)(char*)startCommand, strlen(startCommand) + 1);
	}
	else
	{
		RegDeleteValue(hKey, "NZBGet");
	}
	RegCloseKey(hKey);
}

void WinConsole::LoadPrefs()
{
	DWORD val;
	DWORD cval;
	DWORD typ;
	HKEY hKey;

	if (RegOpenKey(HKEY_CURRENT_USER, "Software\\NZBGet", &hKey) == ERROR_SUCCESS)
	{
		if (RegQueryValueEx(hKey, "ShowTrayIcon", 0, &typ, (LPBYTE)&val, &cval) == ERROR_SUCCESS)
		{
			m_showTrayIcon = val;
		}

		if (RegQueryValueEx(hKey, "ShowConsole", 0, &typ, (LPBYTE)&val, &cval) == ERROR_SUCCESS)
		{
			m_showConsole = val;
		}

		if (RegQueryValueEx(hKey, "ShowWebUI", 0, &typ, (LPBYTE)&val, &cval) == ERROR_SUCCESS)
		{
			m_showWebUI = val;
		}

		if (RegQueryValueEx(hKey, "TrayDoubleClick", 0, &typ, (LPBYTE)&val, &cval) == ERROR_SUCCESS)
		{
			m_doubleClick = val;
		}

		RegCloseKey(hKey);
	}

	// Autostart-setting
	if (RegOpenKey(HKEY_CURRENT_USER, "Software\\Microsoft\\Windows\\CurrentVersion\\Run", &hKey) == ERROR_SUCCESS)
	{
		m_autostart = RegQueryValueEx(hKey, "NZBGet", 0, &typ, nullptr, nullptr) == ERROR_SUCCESS;
		RegCloseKey(hKey);
	}
}

void WinConsole::ApplyPrefs()
{
	ShowWindow(GetConsoleWindow(), m_showConsole ? SW_SHOW : SW_HIDE);
	g_WorkState->SetPauseFrontend(!m_showConsole);
	m_redrawSpeed = true; // its look may have changed
	UpdateTrayIcon();
}

void WinConsole::CheckRunning()
{
	HWND hTrayWindow = FindWindow("NZBGet tray window", nullptr);
	if (hTrayWindow)
	{
		ShowRunningDialog();
		ExitProcess(1);
	}

	if (IsServiceRunning())
	{
		m_runningService = true;
		ShowRunningDialog();
		ExitProcess(1);
	}
}

void WinConsole::ShowRunningDialog()
{
	ShowWindow(GetConsoleWindow(), m_showConsole ? SW_SHOW : SW_HIDE);
	HWND hTrayWindow = FindWindow("NZBGet tray window", nullptr);
	m_running = true;

	INT_PTR result = DialogBox(m_instance, MAKEINTRESOURCE(IDD_RUNNINGDIALOG), m_trayWindow, RunningDialogProcStat);

	switch (result)
	{
		case IDC_RUNNING_WEBUI:
			PostMessage(hTrayWindow, UM_SHOWWEBUI, 0, 0);
			break;

		case IDC_RUNNING_PREFS:
			ShowPrefsDialog();
			PostMessage(hTrayWindow, UM_PREFSCHANGED, 0, 0);
			break;

		case IDC_RUNNING_QUIT:
			PostMessage(hTrayWindow, UM_QUIT, 0, 0);
			break;
	}
}

INT_PTR CALLBACK WinConsole::RunningDialogProcStat(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	return g_WinConsole->RunningDialogProc(hwndDlg, uMsg, wParam, lParam);
}

INT_PTR WinConsole::RunningDialogProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	switch(uMsg)
	{
		case WM_INITDIALOG:
			SendDlgItemMessage(hwndDlg, IDC_RUNNING_ICON, STM_SETICON, (WPARAM)m_runningIcon, 0);
			SendDlgItemMessage(hwndDlg, IDC_RUNNING_TITLE, WM_SETFONT, (WPARAM)m_titleFont, 0);

			if (m_runningService)
			{
				SetDlgItemText(hwndDlg, IDC_RUNNING_TEXT, "Another instance of NZBGet is running as Windows Service. Please use Management Console to control the service.");
				ShowWindow(GetDlgItem(hwndDlg, IDC_RUNNING_WEBUI), SW_HIDE);
				ShowWindow(GetDlgItem(hwndDlg, IDC_RUNNING_PREFS), SW_HIDE);
				ShowWindow(GetDlgItem(hwndDlg, IDC_RUNNING_QUIT), SW_HIDE);
				ShowWindow(GetDlgItem(hwndDlg, IDC_RUNNING_OK), SW_SHOW);
			}

			return FALSE;

		case WM_CLOSE:
			EndDialog(hwndDlg, 0);
			return TRUE;

		case WM_COMMAND:
			EndDialog(hwndDlg, LOWORD(wParam));
			return TRUE;

		default:
			return FALSE;
	}
}

// Notes the current speed once per second and draws the icon anew, also if the state has changed. Returns whether there
// is a new icon.
bool WinConsole::UpdateSpeedIcon(SpeedIcon::State state)
{
	if (m_trayIcons == Options::tiNzbget)
	{
		return false;
	}

	const auto now = std::chrono::steady_clock::now();
	const bool nextSpeed = now - m_lastSpeed >= std::chrono::seconds(1);
	if (!nextSpeed && !m_redrawSpeed && state == m_speedState && m_speedIcon)
	{
		return false;
	}
	m_redrawSpeed = false;
	m_speedState = state;

	if (nextSpeed)
	{
		m_lastSpeed = now;
		const int64_t speed = g_WorkState->GetDownloading() ? g_StatMeter->CalcCurrentDownloadSpeed() : 0;
		m_speeds.push_back(speed);
		if (m_speeds.size() > MAX_SPEEDS)
		{
			m_speeds.erase(m_speeds.begin());
		}
		m_topSpeed = std::max({ m_topSpeed, speed, MIN_TOP_SPEED });
	}

	const int64_t limit = g_WorkState->GetSpeedLimit();
	const int size = TrayIconSize();
	const HICON icon = CreateIconFromPixels(
		SpeedIcon::Draw(m_speedSettings, size, m_speeds, limit > 0 ? limit : m_topSpeed, state), size);
	if (!icon)
	{
		return false;
	}

	// Windows makes its own copy, so the previous icon is not needed anymore once this one is set
	const HICON previous = m_speedIcon;
	m_speedIcon = icon;
	m_speedIconData->hIcon = icon;
	if (previous)
	{
		DestroyIcon(previous);
	}
	return true;
}

void WinConsole::ShowTrayIcon(NOTIFYICONDATA* iconData, bool& visible, bool show, bool changed)
{
	if (show != visible)
	{
		// adding fails if the taskbar is not ready yet, then it is tried again with the next update
		visible = Shell_NotifyIcon(show ? NIM_ADD : NIM_DELETE, iconData) ? show : false;
	}
	else if (show && changed)
	{
		Shell_NotifyIcon(NIM_MODIFY, iconData);
	}
}

void WinConsole::ShowTrayIcons(bool standardChanged, bool speedChanged)
{
	const bool speed = m_trayIcons == Options::tiSpeed || m_trayIcons == Options::tiBoth;
	ShowTrayIcon(m_iconData, m_iconVisible, m_showTrayIcon && m_trayIcons != Options::tiSpeed, standardChanged);
	ShowTrayIcon(m_speedIconData, m_speedIconVisible, m_showTrayIcon && speed, speedChanged);
}

void WinConsole::UpdateTrayIcon()
{
	if (!m_showTrayIcon)
	{
		ShowTrayIcons(false, false);
		return;
	}

	HICON hOldIcon = m_iconData->hIcon;
	bool downloading = false;

	char oldTip[200];
	strncpy(oldTip, m_iconData->szTip, sizeof(m_iconData->szTip));
	oldTip[200-1] = '\0';

	if (g_WorkState->GetPauseDownload())
	{
		m_iconData->hIcon = m_pausedIcon;
		strncpy(m_iconData->szTip, "NZBGet - paused", sizeof(m_iconData->szTip));
	}
	else if (g_WorkState->GetDownloading())
	{
		m_iconData->hIcon = m_workingIcon;
		downloading = true;
		BString<100> tip("NZBGet - downloading at %s", *Util::FormatSpeed(g_StatMeter->CalcCurrentDownloadSpeed()));
		strncpy(m_iconData->szTip, tip, sizeof(m_iconData->szTip));
	}
	else
	{
		int postJobCount = 0;
		int urlCount = 0;
		{
			GuardedDownloadQueue downloadQueue = DownloadQueue::Guard();
			for (NzbInfo* nzbInfo : downloadQueue->GetQueue())
			{
				postJobCount += nzbInfo->GetPostInfo() ? 1 : 0;
				urlCount += nzbInfo->GetKind() == NzbInfo::nkUrl ? 1 : 0;
			}
		}

		if (postJobCount > 0)
		{
			m_iconData->hIcon = m_workingIcon;
			strncpy(m_iconData->szTip, "NZBGet - post-processing", sizeof(m_iconData->szTip));
		}
		else if (urlCount > 0)
		{
			m_iconData->hIcon = m_workingIcon;
			strncpy(m_iconData->szTip, "NZBGet - fetching URLs", sizeof(m_iconData->szTip));
		}
		else if (g_FeedCoordinator->HasActiveDownloads())
		{
			m_iconData->hIcon = m_workingIcon;
			strncpy(m_iconData->szTip, "NZBGet - fetching feeds", sizeof(m_iconData->szTip));
		}
		else
		{
			m_iconData->hIcon = m_idleIcon;
			strncpy(m_iconData->szTip, "NZBGet - idle", sizeof(m_iconData->szTip));
		}
	}

	const bool tipChanged = strcmp(oldTip, m_iconData->szTip) != 0;
	const SpeedIcon::State state = m_iconData->hIcon == m_pausedIcon ? SpeedIcon::State::Paused :
		m_iconData->hIcon == m_workingIcon ? SpeedIcon::State::Working : SpeedIcon::State::Idle;
	const bool speedDrawn = UpdateSpeedIcon(state);
	const bool speedInStandardIcon = m_trayIcons == Options::tiAuto && downloading && m_speedIcon;
	if (speedInStandardIcon)
	{
		m_iconData->hIcon = m_speedIcon;
	}
	memcpy(m_speedIconData->szTip, m_iconData->szTip, sizeof(m_speedIconData->szTip));
	ShowTrayIcons(m_iconData->hIcon != hOldIcon || tipChanged || (speedInStandardIcon && speedDrawn),
		speedDrawn || tipChanged);
}

void WinConsole::BuildMenu()
{
	int index = 0;
	for (Options::Category& category : g_Options->GetCategories())
	{
		BString<1024> caption("Category %i: %s", index + 1, category.GetName());

		MENUITEMINFO item;
		ZeroMemory(&item, sizeof(MENUITEMINFO));
		item.cbSize = sizeof(MENUITEMINFO);
		item.fMask = MIIM_ID | MIIM_STRING;
		item.fType = MFT_STRING;
		item.fState = MFS_DEFAULT;
		item.wID = ID_SHOW_DESTDIR + 1000 + index;
		item.dwTypeData = caption;
		InsertMenuItem(GetSubMenu(m_menu, 1), 2 + index, TRUE, &item);

		index++;
	}

/*
BOOL DeleteMenu(

	HMENU hMenu,	// handle to menu
	UINT uPosition,	// menu item identifier or position
	UINT uFlags	// menu item flag
   );
*/
}

void WinConsole::ShowCategoryDir(int catIndex)
{
	Options::Category& category = g_Options->GetCategories()->at(catIndex);

	BString<1024> destDir = category.GetDestDir();

	if (destDir.Empty())
	{
		CString categoryDir = FileSystem::MakeValidFilename(category.GetName(), true);
		destDir.Format("%s%c%s", g_Options->GetDestDir(), PATH_SEPARATOR, *categoryDir);
	}

	ShowInExplorer(destDir);
}

void WinConsole::OpenConfigFileInTextEdit()
{
	ShellExecute(0, "open", "notepad.exe", BString<1024>("\"%s\"", g_Options->GetConfigFilename()), nullptr, SW_SHOWNORMAL);
}

// True for a junction or symbolic link: deleting such a folder would follow it outside.
static bool IsLink(const std::string& path)
{
	DWORD attributes = GetFileAttributesW(FileSystem::UtfPathToWidePath(path.c_str()));
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
}

void WinConsole::SetupFirstStart(const char* configFilename)
{
	// create new config-file from config template
	auto [mainDir, _] = FileSystem::SplitPathAndFilename(configFilename);
	FileSystem::CreateDirectory(mainDir.c_str());

	std::string confTemplateFilename = std::format("{}\\nzbget.conf.template", g_Options->GetAppDir());
	FileSystem::CopyFile(confTemplateFilename.c_str(), configFilename);

	// Downloads go to the user's Downloads folder only for the per-user config. A service
	// (session 0) has no user profile, and a shared config keeps its folders in ProgramData.
	// The path must match the one InitOptFile searches (daemon/main/Options.cpp).
	std::string baseDir = mainDir;
	std::string userConfig = std::format("{}\\NZBGet\\nzbget.conf", Util::GetKnownFolderPath(FOLDERID_LocalAppData).Str());
	if (!Util::IsSessionZero() && FileSystem::SameFilename(configFilename, userConfig.c_str()))
	{
		CString downloadsDir = Util::GetKnownFolderPath(FOLDERID_Downloads);
		if (!downloadsDir.Empty())
		{
			baseDir = std::format("{}\\NZBGet", downloadsDir.Str());
		}
	}

	std::string destDir = std::format("{}\\complete", baseDir);
	std::string interDir = std::format("{}\\intermediate", baseDir);
	std::string nzbDir = std::format("{}\\nzb", baseDir);
	std::string tempDir = std::format("{}\\tmp", baseDir);

	CharBuffer config;
	if (FileSystem::LoadFileIntoBuffer(configFilename, config, true))
	{
		std::string content = Util::ReplaceOptionValues(std::string_view(config, config.Size() - 1), {
			{"MainDir", mainDir},
			{"DestDir", destDir},
			{"InterDir", interDir},
			{"NzbDir", nzbDir},
			{"TempDir", tempDir},
		});
		FileSystem::SaveBufferIntoFile(configFilename, content.data(), (int)content.size());
	}
}

void WinConsole::ShowFactoryResetDialog()
{
	HWND hTrayWindow = FindWindow("NZBGet tray window", nullptr);
	m_running = true;

	INT_PTR result = DialogBox(m_instance, MAKEINTRESOURCE(IDD_FACTORYRESETDIALOG), m_trayWindow, FactoryResetDialogProcStat);

	switch (result)
	{
		case IDC_FACTORYRESET_RESET:
			ResetFactoryDefaults();
			break;
	}
}

INT_PTR CALLBACK WinConsole::FactoryResetDialogProcStat(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	return g_WinConsole->FactoryResetDialogProc(hwndDlg, uMsg, wParam, lParam);
}

INT_PTR WinConsole::FactoryResetDialogProc(HWND hwndDlg, UINT uMsg, WPARAM wParam, LPARAM lParam)
{
	switch(uMsg)
	{
		case WM_INITDIALOG:
			SendDlgItemMessage(hwndDlg, IDC_FACTORYRESET_ICON, STM_SETICON, (WPARAM)m_runningIcon, 0);
			SendDlgItemMessage(hwndDlg, IDC_FACTORYRESET_TITLE, WM_SETFONT, (WPARAM)m_titleFont, 0);
			return FALSE;

		case WM_CLOSE:
			EndDialog(hwndDlg, 0);
			return TRUE;

		case WM_COMMAND:
			EndDialog(hwndDlg, LOWORD(wParam));
			return TRUE;

		default:
			return FALSE;
	}
}

void WinConsole::ResetFactoryDefaults()
{
	CString errmsg;

	// Only the default NZBGet folders of the running instance are ever erased: its config and
	// the folders it actually uses. A config given with "-c" in some other folder is refused,
	// and custom paths are never touched.
	CString rootDir = Util::GetKnownFolderPath(FOLDERID_ProgramData);
	CString userDir = Util::GetKnownFolderPath(FOLDERID_LocalAppData);
	std::string userConfig = std::format("{}\\NZBGet\\nzbget.conf", userDir.Str());
	std::string sharedConfig = std::format("{}\\NZBGet\\nzbget.conf", rootDir.Str());
	std::string appConfig = std::format("{}\\nzbget.conf", g_Options->GetAppDir());
	const char* configFilename = g_Options->GetConfigFilename();
	bool resetsAppConfig = configFilename && FileSystem::SameFilename(configFilename, appConfig.c_str());
	bool resetsSharedConfig = configFilename && FileSystem::SameFilename(configFilename, sharedConfig.c_str());
	bool resetsUserConfig = !userDir.Empty() && configFilename && FileSystem::SameFilename(configFilename, userConfig.c_str());
	if (!resetsAppConfig && !resetsSharedConfig && !resetsUserConfig)
	{
		MessageBox(m_trayWindow,
			"Reset is only available for a config file in the program's folder, in ProgramData "
			"or in the user's AppData folder. Nothing was reset.",
			"NZBGet", MB_ICONINFORMATION);
		return;
	}
	if (resetsUserConfig)
	{
		rootDir = userDir.Str();
	}
	if (rootDir.Empty())
	{
		MessageBox(m_trayWindow, "Could not find the data folder of the program. Nothing was reset.",
			"NZBGet", MB_ICONERROR);
		return;
	}
	std::string dataDir = std::format("{}\\NZBGet", rootDir.Str());

	g_WorkState->SetPauseDownload(true);
	g_WorkState->SetPausePostProcess(true);

	// Erase a default folder only when the running instance uses it. Scripts are
	// user-installed extensions, not settings, so they are kept.
	std::vector<std::string> defDirs;
	auto addDefaultDir = [&defDirs](const std::string& dir, const char* usedDir)
	{
		if (usedDir && FileSystem::SameFilename(dir.c_str(), usedDir))
		{
			defDirs.push_back(dir);
		}
	};
	addDefaultDir(std::format("{}\\nzb", dataDir), g_Options->GetNzbDir());
	addDefaultDir(std::format("{}\\tmp", dataDir), g_Options->GetTempDir());
	addDefaultDir(std::format("{}\\queue", dataDir), g_Options->GetQueueDir());
	// Downloads\NZBGet is a default only for the per-user layout; elsewhere a path there is custom.
	CString downloadsDir = Util::GetKnownFolderPath(FOLDERID_Downloads);
	if (resetsUserConfig && !downloadsDir.Empty())
	{
		addDefaultDir(std::format("{}\\NZBGet\\nzb", downloadsDir.Str()), g_Options->GetNzbDir());
		addDefaultDir(std::format("{}\\NZBGet\\tmp", downloadsDir.Str()), g_Options->GetTempDir());
	}

	for (const std::string& dir : defDirs)
	{
		if (IsLink(dir))
		{
			MessageBox(m_trayWindow,
				std::format("{} is a junction or symbolic link. Please delete it manually and try again.", dir).c_str(),
				"NZBGet", MB_ICONERROR);
			return;
		}

		// try to delete the directory
		int retry = 10;
		while (retry > 0 && FileSystem::DirectoryExists(dir.c_str()) &&
			!FileSystem::DeleteDirectoryWithContent(dir.c_str(), errmsg))
		{
			Util::Sleep(200);
			retry--;
		}

		if (FileSystem::DirectoryExists(dir.c_str()))
		{
			MessageBox(m_trayWindow,
				std::format("Could not delete directory {}:\n{}.\nPlease delete the directory manually and try again.", dir, errmsg.Str()).c_str(),
				"NZBGet", MB_ICONERROR);
			return;
		}
	}

	// delete the config of the running instance only
	std::string configFile = resetsAppConfig ? appConfig : std::format("{}\\nzbget.conf", dataDir);
	FileSystem::DeleteFile(configFile.c_str());
	errmsg = FileSystem::GetLastErrorMessage();

	if (FileSystem::FileExists(configFile.c_str()))
	{
		MessageBox(m_trayWindow,
			std::format("Could not delete file {}:\n{}.\nPlease delete the file manually and try again.", configFile, errmsg.Str()).c_str(),
			"NZBGet", MB_ICONERROR);
		return;
	}

	// log files belong to the data directory layout only
	if (!resetsAppConfig)
	{
		DirBrowser dir(dataDir.c_str());
		while (const char* filename = dir.Next())
		{
			if (Util::MatchFileExt(filename, ".log", ","))
			{
				FileSystem::DeleteFile(std::format("{}\\{}", dataDir, filename).c_str());
				// ignore errors
			}
		}
	}

	// Recreated in place: otherwise the reload would create a per-user config.
	if (resetsSharedConfig)
	{
		SetupFirstStart(sharedConfig.c_str());
		if (!FileSystem::FileExists(sharedConfig.c_str()))
		{
			MessageBox(m_trayWindow,
				std::format("Could not create config file {}. A new config will be created in your user folder.", sharedConfig).c_str(),
				"NZBGet", MB_ICONWARNING);
		}
	}

	MessageBox(m_trayWindow, "The program has been reset to factory defaults.",
		"NZBGet", MB_ICONINFORMATION);

	mayStartBrowser = true;
	Reload();
}

void WinConsole::RunAnotherInstance()
{
	ShowWindow(GetConsoleWindow(), SW_HIDE);
	if (!(FindWindow("NZBGet tray window", nullptr) || IsServiceRunning()))
	{
		ShellExecute(0, "open", (*g_Arguments)[0], nullptr, nullptr, SW_SHOWNORMAL);
	}
}
