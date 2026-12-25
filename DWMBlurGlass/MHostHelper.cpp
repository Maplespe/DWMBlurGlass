/**
 * FileName: MHostHelper.cpp
 *
 * Copyright (C) 2024 Maplespe
 *
 * This file is part of MToolBox and DWMBlurGlass.
 * DWMBlurGlass is free software: you can redistribute it and/or modify it under the terms of the
 * GNU Lesser General Public License as published by the Free Software Foundation, either version 3
 * of the License, or any later version.
 *
 * DWMBlurGlass is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 * without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License along with Foobar.
 * If not, see <https://www.gnu.org/licenses/lgpl-3.0.html>.
*/
#include "MHostHelper.h"
#include "Helper/SymbolResolver.h"
#include "Helper/Helper.h"
#include "UIManager.h"
#include "Common.h"
#include "../DWMBlurGlassExt/Common/DefFunctionList.h"
#include <TlHelp32.h>
#include "Helper/wil.h"
#include <unordered_set>

#pragma data_seg(".DWMBlurGlassShared")

DWORD64 g_hookFunOffsetList[MDWMBlurGlassExt::g_hookFunList.size()] = { 0 };

size_t g_dwmcoreFunCount = 0;
size_t g_udwmFunCount = 0;

HWND g_hostMsgWnd = nullptr;

#pragma data_seg()
#pragma comment(linker,"/SECTION:.DWMBlurGlassShared,RWS")

namespace MDWMBlurGlass
{
    SymbolResolver g_symResolver;

	std::vector<DWORD> g_proclist;
	UINT_PTR g_timerID = 0;

	extern bool OnProcessStart(DWORD id, std::wstring& err);

	void RefreshProcessList()
	{
		PROCESSENTRY32W pe{};
		HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
		if (hSnapshot == INVALID_HANDLE_VALUE)
			return;

		pe.dwSize = sizeof(PROCESSENTRY32W);
		std::vector<DWORD> list;
		if (Process32FirstW(hSnapshot, &pe))
		{
			do
			{
				std::wstring exe = pe.szExeFile;
				std::ranges::transform(exe, exe.begin(), ::tolower);
				if (exe == L"dwm.exe")
					list.push_back(pe.th32ProcessID);
			} while (Process32NextW(hSnapshot, &pe) != FALSE);
		}
		CloseHandle(hSnapshot);

		using namespace std::chrono;
		static std::unordered_map<DWORD, steady_clock::time_point> retryAfter;
		static std::unordered_set<DWORD> reportedFailures;
		std::vector<DWORD> active;
		const auto now = steady_clock::now();

		for (const auto& id : list)
		{
			// A notification window is created only after the extension finishes startup.
			if (IsWindow(FindMessageWnd(id)))
			{
				active.push_back(id);
				retryAfter.erase(id);
				reportedFailures.erase(id);
				continue;
			}

			const bool wasTracked = std::ranges::find(g_proclist, id) != g_proclist.end();
			auto retry = retryAfter.find(id);
			const bool firstAttempt = !wasTracked && retry == retryAfter.end();
			if (!firstAttempt && retry != retryAfter.end() && now < retry->second)
				continue;

			std::wstring err;
			const bool loaded = firstAttempt
				? OnProcessStart(id, err)
				: LoadDWMExtensionBase(err, id);

			if (loaded && IsWindow(FindMessageWnd(id)))
			{
				active.push_back(id);
				retryAfter.erase(id);
				reportedFailures.erase(id);
			}
			else
			{
				// DWM can exist before its internals are ready. Retry instead of
				// permanently marking this PID as initialized after one failed attempt.
				retryAfter[id] = now + 5s;
				if (reportedFailures.insert(id).second)
				{
					if (err.empty())
						err = L"The DWMBlurGlass extension did not finish initializing.";
					MessageBoxW(nullptr, err.c_str(), L"DWMBlurGlass Error", MB_ICONERROR);
				}
			}
		}

		for (auto iter = retryAfter.begin(); iter != retryAfter.end();)
		{
			if (std::ranges::find(list, iter->first) == list.end())
			{
				reportedFailures.erase(iter->first);
				iter = retryAfter.erase(iter);
			}
			else
				++iter;
		}
		g_proclist = std::move(active);
	}

	bool IsEnableTransparency()
	{
		HKEY hKey = nullptr;
		DWORD dwValue = 1;
		if (RegOpenKeyExW(HKEY_CURRENT_USER, LR"(SOFTWARE\Microsoft\Windows\CurrentVersion\themes\personalize)", 0, KEY_READ, &hKey) == ERROR_SUCCESS)
		{
			DWORD dwType = REG_DWORD;
			DWORD dwDataSize = sizeof(DWORD);

			RegQueryValueExW(hKey, L"EnableTransparency", nullptr, &dwType, (LPBYTE)&dwValue, &dwDataSize);

			RegCloseKey(hKey);
		}
		return dwValue;
	}

	HWND FindMessageWnd(DWORD pid)
	{
		if (!pid)
			return nullptr;

		HWND hwnd = nullptr;
		do
		{
			hwnd = FindWindowExW(HWND_MESSAGE, hwnd, DWMBlurGlassNotifyClassName, nullptr);
			if (hwnd != nullptr)
			{
				DWORD ProcessId = NULL;
				GetWindowThreadProcessId(hwnd, &ProcessId);
				if (ProcessId == pid)
					return hwnd;
			}
		} while (hwnd != nullptr);
		return nullptr;
	}

	void ParsingSymbol(PSYMBOL_INFO symInfo, std::string& funName, std::string& fullName, DWORD64& offset)
	{
		std::string_view functionName{ symInfo->Name, symInfo->NameLen };

		fullName = functionName;

		CHAR fullyUnDecoratedFunctionName[MAX_PATH + 1]{};
		UnDecorateSymbolName(
			functionName.data(), fullyUnDecoratedFunctionName, MAX_PATH,
			UNDNAME_NAME_ONLY
		);

		funName = fullyUnDecoratedFunctionName;
		offset = symInfo->Address - symInfo->ModBase;
	}

	bool SymCallback_Dwmcore(PSYMBOL_INFO symInfo, ULONG symbolSize)
	{
		DWORD64 offset = 0;
		std::string funName, fullName;
		ParsingSymbol(symInfo, funName, fullName, offset);

		size_t funCount = 0;
		for (size_t i = 0; i < MDWMBlurGlassExt::g_hookFunList.size(); ++i)
		{
			auto& [type, _funName] = MDWMBlurGlassExt::g_hookFunList[i];
			if (type == dwmcore && (funName == _funName || fullName == _funName))
			{
				g_hookFunOffsetList[i] = offset;
				funCount++;
			}
		}

		return 1;
	}

	bool SymCallback_uDwm(PSYMBOL_INFO symInfo, ULONG symbolSize)
	{
		DWORD64 offset = 0;
		std::string funName, fullName;
		ParsingSymbol(symInfo, funName, fullName, offset);

		size_t funCount = 0;
		for (size_t i = 0; i < MDWMBlurGlassExt::g_hookFunList.size(); ++i)
		{
			auto& [type, _funName] = MDWMBlurGlassExt::g_hookFunList[i];
			if (type == udwm && (funName == _funName || fullName == _funName))
			{
				g_hookFunOffsetList[i] = offset;
				funCount++;
			}
		}

		return g_udwmFunCount != funCount;
	}

    bool MHostGetSymbolState()
    {
		std::wstring symPath = L"SRV*" + Utils::GetCurrentDir() + L"\\data\\symbols";
		auto callback = [](PSYMBOL_INFO, ULONG) { return false; };
        HRESULT hr = g_symResolver.Walk(L"dwmcore.dll", "*!*", symPath, callback);
		if (FAILED(hr))
			return false;
		hr = g_symResolver.Walk(L"uDwm.dll", "*!*", symPath, callback);
        return SUCCEEDED(hr);
    }

	bool MHostDownloadSymbol()
	{
		auto callback = [](PSYMBOL_INFO, ULONG) { return false; };
		HRESULT hr = g_symResolver.Walk(L"dwmcore.dll", "*!*", callback);
		if (FAILED(hr))
			return false;
		hr = g_symResolver.Walk(L"uDwm.dll", "*!*", callback);
		return SUCCEEDED(hr);
	}

	bool OnProcessStart(DWORD id, std::wstring& err)
	{
		// Track restart frequency per DWM session, not the host process session.
		using namespace std::chrono;
		struct sessionData
		{
			steady_clock::duration times = steady_clock::now().time_since_epoch();
			bool init = true;
		};
		static std::unordered_map<DWORD, sessionData> sessionList;

		DWORD sessionId = 0;
		if (!ProcessIdToSessionId(id, &sessionId))
		{
			err = L"Could not determine the DWM process session.";
			return false;
		}

		if (auto iter = sessionList.find(sessionId); iter != sessionList.end())
		{
			bool retry = false;
			// DWM should not restart this frequently; it may be crashing repeatedly.
			if (!iter->second.init && steady_clock::now().time_since_epoch() - iter->second.times < 10s)
			{
				KillTimer(g_hostMsgWnd, g_timerID);
				auto ret = MessageBoxW(nullptr, L"The DWM process appears to have restarted unexpectedly. Retry loading DWMBlurGlass?",
					L"DWMBlurGlass Error", MB_ICONERROR | MB_RETRYCANCEL);

				iter->second.times = steady_clock::now().time_since_epoch();
				if (ret != IDRETRY)
					return false;
				retry = true;
			}
			iter->second.times = steady_clock::now().time_since_epoch();
			if (!retry)
				iter->second.init = false;
		}
		else
			sessionList.insert(std::make_pair(sessionId, sessionData()));

		return LoadDWMExtensionBase(err, id);
	}

	LRESULT CALLBACK MsgWndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
	{
		if(message == WM_APP + 20 && MClientNotifyType::Shutdown == (MClientNotifyType)wParam)
		{
			for (auto& id : g_proclist)
			{
				HWND msgwnd = FindMessageWnd(id);
				if (IsWindow(msgwnd))
					SendMessageW(msgwnd, WM_APP + 20, (WPARAM)MHostNotifyType::Shutdown, 0);

				std::wstring err;
				UnInject(id, Utils::GetCurrentDir() + L"\\DWMBlurGlassExt.dll", err);
			}
		}
		else if(message == WM_APP + 20 && MClientNotifyType::QueryTransparency == (MClientNotifyType)wParam)
		{
			MHostNotify(MHostNotifyType::EnableTransparency, IsEnableTransparency());
		}
		return DefWindowProcW(hWnd, message, wParam, lParam);
	}

	void MHostStartProcess()
	{
		WNDCLASSEXW wx = {};
		wx.cbSize = sizeof(WNDCLASSEX);
		wx.lpfnWndProc = MsgWndProc;
		wx.hInstance = GetModuleHandleW(nullptr);
		wx.lpszClassName = DWMBlurGlassHostNotifyClassName;
		if (!RegisterClassExW(&wx))
			return;

		g_hostMsgWnd = CreateWindowExW(0, wx.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);

		g_timerID = SetTimer(g_hostMsgWnd, 1000, 500, [](HWND, UINT, UINT_PTR, DWORD)
		{
			RefreshProcessList();
		});

		MSG msg;
		while (GetMessageW(&msg, nullptr, 0, 0))
		{
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}

		KillTimer(g_hostMsgWnd, g_timerID);
		UnregisterClassW(wx.lpszClassName, wx.hInstance);
	}

	void RunMHostProcess()
	{
		STARTUPINFO startupInfo = { 0 };
		PROCESS_INFORMATION processInformation = { nullptr };

		wchar_t param[] = { L" runhost" };
		if (CreateProcessW((Utils::GetCurrentDir() + L"\\DWMBlurGlass.exe").c_str(), param, nullptr,
			nullptr, FALSE, NULL, nullptr, nullptr, &startupInfo, &processInformation))
		{
			CloseHandle(processInformation.hProcess);
			CloseHandle(processInformation.hThread);
		}
	}

	void StopMHostProcess()
	{
		SendMessageW(g_hostMsgWnd, WM_APP + 20, (WPARAM)1, 0);

		if (auto pid = GetProcessId(L"dwmblurglass.exe"))
		{
			HANDLE hProcess = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
			if (!hProcess)
				return;
			TerminateProcess(hProcess, 0);
			CloseHandle(hProcess);
		}
	}

	bool LoadSymbolOffset()
	{
		g_dwmcoreFunCount = g_udwmFunCount = 0;
		for (auto& list : MDWMBlurGlassExt::g_hookFunList)
		{
			if (list.first == dwmcore)
				g_dwmcoreFunCount++;
			else if (list.first == udwm)
				g_udwmFunCount++;
		}

		std::wstring symPath = L"SRV*" + Utils::GetCurrentDir() + L"\\data\\symbols";
		HRESULT hr = g_symResolver.Walk(L"dwmcore.dll", "*!*", symPath, SymCallback_Dwmcore);
		if (FAILED(hr))
			return false;
		hr = g_symResolver.Walk(L"uDwm.dll", "*!*", symPath, SymCallback_uDwm);
		return SUCCEEDED(hr);
	}

	bool LoadDWMExtensionBase(std::wstring& err, DWORD pid)
	{
		if(!LoadSymbolOffset())
		{
			err = GetBaseLanguageString(L"symloadfail");
			return false;
		}
		const bool ret = Inject(pid, Utils::GetCurrentDir() + L"\\DWMBlurGlassExt.dll", err);
		if (!ret)
			return false;

		// Inject() only confirms that LoadLibrary returned. DllMain starts the
		// extension initialization asynchronously, so wait for its per-process
		// notification window before treating this DWM instance as initialized.
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
		while (std::chrono::steady_clock::now() < deadline)
		{
			if (IsWindow(FindMessageWnd(pid)))
				break;
			Sleep(100);
		}
		if (!IsWindow(FindMessageWnd(pid)))
		{
			err = L"DWMBlurGlass was injected, but its initialization did not complete within 15 seconds.";
			std::wstring unloadError;
			UnInject(pid, Utils::GetCurrentDir() + L"\\DWMBlurGlassExt.dll", unloadError);
			return false;
		}
		if(ret)
		{
			auto enumproc = [](HWND hWnd, LPARAM _pid) -> BOOL
			{
				DWORD dwPid = 0;
				GetWindowThreadProcessId(hWnd, &dwPid);
				if(_pid == dwPid)
				{
					PostMessageW(hWnd, WM_THEMECHANGED, 0, 0);
					return FALSE;
				}
				return TRUE;
			};
			EnumWindows(enumproc, pid);

			//PostMessageW(FindWindowW(L"Dwm", nullptr), WM_THEMECHANGED, 0, 0);
		}
		return ret;
	}

	void MHostNotify(MHostNotifyType type, LPARAM lParam)
	{
		DWORD hostSessionId = 0;
		if (!ProcessIdToSessionId(GetCurrentProcessId(), &hostSessionId))
			return;

		for (const auto& id : g_proclist)
		{
			DWORD dwmSessionId = 0;
			if (!ProcessIdToSessionId(id, &dwmSessionId) || dwmSessionId != hostSessionId)
				continue;

			HWND msgwnd = FindMessageWnd(id);
			if (IsWindow(msgwnd))
				SendMessageW(msgwnd, WM_APP + 20, (WPARAM)type, lParam);
		}
	}
}

extern "C" __declspec(dllexport) DWORD64 __stdcall GetModuleOffset(size_t index)
{
	using namespace MDWMBlurGlass;
	if (index < sizeof g_hookFunOffsetList)
		return g_hookFunOffsetList[index];
	return 0;
}