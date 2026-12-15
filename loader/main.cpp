// StartGlass.exe
// Single-file Windows 10 fullscreen Start background / tile opacity customizer.
// Embeds StartGlassTap.dll (RCDATA IDR_TAP), extracts it to the Start host package temp folder,
// caches the background image there, and injects the DLL through XAML Diagnostics.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <sddl.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <shlobj.h>

#include <cstdio>
#include <string>
#include <vector>

#include "resource.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "psapi.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

const GUID kTapClsid = { 0x7a0d4e2c, 0x9b3f, 0x4d61, { 0x8e, 0x52, 0x3f, 0x1c, 0x6a, 0x9b, 0x0d, 0x77 } };
const wchar_t* const kRegPath = L"Software\\StartGlass";
const wchar_t* const kHostExe = L"StartMenuExperienceHost.exe";
const wchar_t* const kBgCacheName = L"\\startglass-bg.img";
const wchar_t* const kTapDllName = L"\\StartGlassTap.dll";
const wchar_t* const kConfigName = L"\\startglass-config.dat";
constexpr DWORD kConfigMagic = 0x534C4753; // 'SGLS'
const wchar_t* const kRunKeyPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* const kRunValueName = L"StartGlass";
const wchar_t* const kInjectMutexName = L"Local\\StartGlassInject";
const wchar_t* const kWatchMutexName = L"Local\\StartGlassWatcher";
const wchar_t* const kWatchStopEventName = L"Local\\StartGlassWatcherStop";

struct RuntimeConfig
{
    DWORD magic;
    DWORD overlay;
    DWORD tile;
    DWORD group;
};

enum ControlId : int
{
    IDC_EDIT_IMAGE = 1001,
    IDC_BTN_BROWSE = 1002,
    IDC_SLIDER_OVERLAY = 1010,
    IDC_SLIDER_TILE = 1011,
    IDC_SLIDER_GROUP = 1012,
    IDC_VAL_OVERLAY = 1020,
    IDC_VAL_TILE = 1021,
    IDC_VAL_GROUP = 1022,
    IDC_BTN_APPLY = 1030,
    IDC_STATIC_STATUS = 1040,
};

// ---------------------------------------------------------------------------
// Registry helpers
// ---------------------------------------------------------------------------

DWORD RegReadDword(const wchar_t* name, DWORD fallback)
{
    DWORD value = fallback;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegPath, name, RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS)
        return fallback;
    return value > 100 ? 100 : value;
}

std::wstring RegReadString(const wchar_t* name)
{
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kRegPath, name, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS || size == 0)
        return L"";
    std::wstring buffer(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, kRegPath, name, RRF_RT_REG_SZ, nullptr, &buffer[0], &size) != ERROR_SUCCESS)
        return L"";
    buffer.resize(wcslen(buffer.c_str()));
    return buffer;
}

bool RegWriteDword(const wchar_t* name, DWORD value)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    LSTATUS status = RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

bool RegWriteString(const wchar_t* name, const std::wstring& value)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return false;
    LSTATUS status = RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
        static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

// ---------------------------------------------------------------------------
// Filesystem / process / injection helpers
// ---------------------------------------------------------------------------

std::wstring PackageTempDir()
{
    wchar_t localAppData[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) == 0)
        return L"";
    std::wstring base = localAppData;
    base += L"\\Packages\\Microsoft.Windows.StartMenuExperienceHost_cw5n1h2txyewy";
    CreateDirectoryW(base.c_str(), nullptr);
    base += L"\\AC";
    CreateDirectoryW(base.c_str(), nullptr);
    base += L"\\Temp";
    CreateDirectoryW(base.c_str(), nullptr);
    return base;
}

void GrantReadToAppPackages(const std::wstring& path)
{
    // Allow AppContainer processes (the Start host) to read the file.
    const wchar_t* sddl = L"D:AI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;BU)(A;OICI;0x1200a9;;;AC)(A;OICI;0x1200a9;;;S-1-15-2-2)";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr))
    {
        SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, sd);
        LocalFree(sd);
    }
}

DWORD FindProcessId(const wchar_t* exeName)
{
    DWORD pid = 0;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return 0;
    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry))
    {
        do
        {
            if (_wcsicmp(entry.szExeFile, exeName) == 0)
            {
                pid = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return pid;
}

void KillStartHost()
{
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        DWORD pid = FindProcessId(kHostExe);
        if (!pid)
            break;
        HANDLE process = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (!process)
            break;
        TerminateProcess(process, 1);
        WaitForSingleObject(process, 3000);
        CloseHandle(process);
        Sleep(200);
    }
}

bool ExtractTapDll(const std::wstring& destPath)
{
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_TAP), RT_RCDATA);
    if (!resource)
        return false;
    DWORD size = SizeofResource(nullptr, resource);
    HGLOBAL loaded = LoadResource(nullptr, resource);
    if (!loaded || size == 0)
        return false;
    const void* data = LockResource(loaded);
    if (!data)
        return false;
    HANDLE file = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    BOOL ok = WriteFile(file, data, size, &written, nullptr);
    CloseHandle(file);
    if (!ok || written != size)
        return false;
    GrantReadToAppPackages(destPath);
    return true;
}

bool SyncBackgroundImage(std::wstring& error)
{
    std::wstring source = RegReadString(L"BackgroundImage");
    std::wstring dir = PackageTempDir();
    if (dir.empty())
    {
        error = L"找不到本地应用数据目录";
        return false;
    }
    std::wstring dest = dir + kBgCacheName;
    if (source.empty())
    {
        DeleteFileW(dest.c_str());
        return true;
    }
    if (GetFileAttributesW(source.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        error = L"找不到背景图片：" + source;
        return false;
    }
    if (!CopyFileW(source.c_str(), dest.c_str(), FALSE))
    {
        error = L"复制背景图片失败，错误码 " + std::to_wstring(GetLastError());
        return false;
    }
    GrantReadToAppPackages(dest);
    return true;
}

bool WriteRuntimeConfig(const std::wstring& dir, std::wstring& error)
{
    // The Start host is an AppContainer process and cannot read HKCU\Software\StartGlass,
    // so mirror the numeric settings into a binary file inside its package temp folder.
    RuntimeConfig config = {};
    config.magic = kConfigMagic;
    config.overlay = RegReadDword(L"BackgroundOpacity", 0);
    config.tile = RegReadDword(L"TileOpacity", 100);
    config.group = RegReadDword(L"GroupPlateOpacity", 100);

    std::wstring path = dir + kConfigName;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        error = L"写入运行配置失败，错误码 " + std::to_wstring(GetLastError());
        return false;
    }
    DWORD written = 0;
    BOOL ok = WriteFile(file, &config, sizeof(config), &written, nullptr);
    CloseHandle(file);
    if (!ok || written != sizeof(config))
    {
        error = L"写入运行配置失败，错误码 " + std::to_wstring(GetLastError());
        return false;
    }
    GrantReadToAppPackages(path);
    return true;
}

struct MutexGuard
{
    HANDLE handle = nullptr;
    explicit MutexGuard(const wchar_t* name)
    {
        handle = CreateMutexW(nullptr, FALSE, name);
        if (handle)
            WaitForSingleObject(handle, INFINITE);
    }
    ~MutexGuard()
    {
        if (handle)
        {
            ReleaseMutex(handle);
            CloseHandle(handle);
        }
    }
};

bool TryInject(const std::wstring& dllPath, DWORD pid, std::wstring& error)
{
    HMODULE xaml = LoadLibraryExW(L"Windows.UI.Xaml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!xaml)
    {
        error = L"加载 Windows.UI.Xaml.dll 失败";
        return false;
    }
    using InitializeXamlDiagnosticsExFn = HRESULT(WINAPI*)(LPCWSTR endPointName, DWORD pid, LPCWSTR dllXamlDiagnostics,
        LPCWSTR tapDllName, CLSID tapClsid, LPCWSTR initializationData);
    auto initialize = reinterpret_cast<InitializeXamlDiagnosticsExFn>(GetProcAddress(xaml, "InitializeXamlDiagnosticsEx"));
    if (!initialize)
    {
        error = L"找不到 InitializeXamlDiagnosticsEx";
        return false;
    }
    HRESULT hr = initialize(L"VisualDiagConnection1", pid, nullptr, dllPath.c_str(), kTapClsid, L"");
    if (FAILED(hr))
    {
        wchar_t buffer[64] = {};
        swprintf_s(buffer, L"0x%08X", static_cast<unsigned int>(hr));
        error = std::wstring(L"注入失败，HRESULT ") + buffer;
        return false;
    }
    return true;
}

bool IsTapLoaded(DWORD pid)
{
    bool loaded = false;
    HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (process)
    {
        HMODULE modules[1024] = {};
        DWORD needed = 0;
        if (EnumProcessModules(process, modules, sizeof(modules), &needed))
        {
            const DWORD count = needed / sizeof(HMODULE) < 1024 ? needed / sizeof(HMODULE) : 1024;
            for (DWORD i = 0; i < count; ++i)
            {
                wchar_t moduleName[MAX_PATH] = {};
                if (GetModuleBaseNameW(process, modules[i], moduleName, MAX_PATH) &&
                    _wcsicmp(moduleName, L"StartGlassTap.dll") == 0)
                {
                    loaded = true;
                    break;
                }
            }
        }
        CloseHandle(process);
    }
    return loaded;
}

bool InjectIntoStartHost(const std::wstring& dllPath, std::wstring& error)
{
    MutexGuard injectLock(kInjectMutexName);
    KillStartHost();
    Sleep(500);

    // Open the Start menu once via Ctrl+Esc so a fresh host process is started.
    keybd_event(VK_CONTROL, 0, 0, 0);
    keybd_event(VK_ESCAPE, 0, 0, 0);
    keybd_event(VK_ESCAPE, 0, KEYEVENTF_KEYUP, 0);
    keybd_event(VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);

    DWORD pid = 0;
    for (int i = 0; i < 60; ++i)
    {
        Sleep(150);
        pid = FindProcessId(kHostExe);
        if (pid)
            break;
    }
    if (!pid)
    {
        error = L"无法启动开始菜单宿主进程";
        return false;
    }
    Sleep(1500);

    // Close the Start menu again; the host process stays alive.
    keybd_event(VK_ESCAPE, 0, 0, 0);
    keybd_event(VK_ESCAPE, 0, KEYEVENTF_KEYUP, 0);
    Sleep(800);

    return TryInject(dllPath, pid, error);
}

bool ApplyEverything(std::wstring& error)
{
    KillStartHost();
    Sleep(300);

    std::wstring dir = PackageTempDir();
    if (dir.empty())
    {
        error = L"找不到本地应用数据目录";
        return false;
    }
    std::wstring dllPath = dir + kTapDllName;
    if (!ExtractTapDll(dllPath))
    {
        error = L"释放 StartGlassTap.dll 失败，错误码 " + std::to_wstring(GetLastError());
        return false;
    }
    if (!SyncBackgroundImage(error))
        return false;
    if (!WriteRuntimeConfig(dir, error))
        return false;
    return InjectIntoStartHost(dllPath, error);
}

// ---------------------------------------------------------------------------
// Background watcher (auto-start at sign-in) and auto-start installation
// ---------------------------------------------------------------------------

std::wstring AutoStartDir();
const wchar_t* const kStartupApprovedPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
const wchar_t* const kStartupLinkName = L"StartGlass.lnk";

void WatchLog(const std::wstring& text, bool resetFile = false)
{
    std::wstring dir = AutoStartDir();
    if (dir.empty())
        return;
    std::wstring path = dir + L"\\watcher.log";
    HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, resetFile ? CREATE_ALWAYS : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return;
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t stamp[32] = {};
    swprintf_s(stamp, L"%04u-%02u-%02u %02u:%02u:%02u ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring line = std::wstring(stamp) + text + L"\r\n";
    int len = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
    if (len > 0)
    {
        std::string utf8(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()), utf8.data(), len, nullptr, nullptr);
        DWORD written = 0;
        WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    }
    CloseHandle(file);
}

bool EnsureWatcherFiles(std::wstring& dllPath)
{
    std::wstring dir = PackageTempDir();
    if (dir.empty())
        return false;
    dllPath = dir + kTapDllName;
    if (!ExtractTapDll(dllPath))
    {
        // The DLL may be loaded by the running host; use the existing copy if present.
        if (GetFileAttributesW(dllPath.c_str()) == INVALID_FILE_ATTRIBUTES)
            return false;
    }
    std::wstring error;
    SyncBackgroundImage(error);
    WriteRuntimeConfig(dir, error);
    return true;
}

int RunWatcher()
{
    SetLastError(0);
    HANDLE watchMutex = CreateMutexW(nullptr, TRUE, kWatchMutexName);
    if (watchMutex && GetLastError() == ERROR_ALREADY_EXISTS)
    {
        WatchLog(L"already running; exit");
        CloseHandle(watchMutex);
        return 0;
    }
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, kWatchStopEventName);
    const DWORD autoStart = RegReadDword(L"AutoStart", 0);
    WatchLog(L"start pid=" + std::to_wstring(GetCurrentProcessId()) + L" autostart=" + std::to_wstring(autoStart) +
        L" event=" + (stopEvent ? L"ok" : L"null"), true);
    if (autoStart != 1)
    {
        WatchLog(L"exit: autostart disabled");
        if (stopEvent) CloseHandle(stopEvent);
        if (watchMutex) { ReleaseMutex(watchMutex); CloseHandle(watchMutex); }
        return 0;
    }

    std::wstring dllPath;
    bool filesOk = EnsureWatcherFiles(dllPath);
    WatchLog(std::wstring(L"files ") + (filesOk ? L"ok" : L"failed") + L" dll=" + dllPath);

    DWORD trackedPid = 0;
    bool injected = false;
    ULONGLONG lastSync = 0;
    std::wstring lastImage = RegReadString(L"BackgroundImage");
    DWORD lastOverlay = RegReadDword(L"BackgroundOpacity", 0);
    DWORD lastTile = RegReadDword(L"TileOpacity", 100);
    DWORD lastGroup = RegReadDword(L"GroupPlateOpacity", 100);
    std::wstring lastInjectError;

    for (;;)
    {
        if (stopEvent && WaitForSingleObject(stopEvent, 0) == WAIT_OBJECT_0)
        {
            WatchLog(L"exit: stop event");
            break;
        }
        if (RegReadDword(L"AutoStart", 0) != 1)
        {
            WatchLog(L"exit: autostart disabled");
            break;
        }

        ULONGLONG now = GetTickCount64();
        if (now - lastSync > 1500)
        {
            lastSync = now;
            std::wstring image = RegReadString(L"BackgroundImage");
            DWORD overlay = RegReadDword(L"BackgroundOpacity", 0);
            DWORD tile = RegReadDword(L"TileOpacity", 100);
            DWORD group = RegReadDword(L"GroupPlateOpacity", 100);
            if (image != lastImage || overlay != lastOverlay || tile != lastTile || group != lastGroup)
            {
                lastImage = image;
                lastOverlay = overlay;
                lastTile = tile;
                lastGroup = group;
                EnsureWatcherFiles(dllPath);
                WatchLog(L"config changed; files refreshed");
            }
        }

        DWORD pid = FindProcessId(kHostExe);
        if (!pid)
        {
            trackedPid = 0;
            injected = false;
            Sleep(120);
            continue;
        }
        if (pid != trackedPid)
        {
            trackedPid = pid;
            injected = false;
            lastInjectError.clear();
            WatchLog(L"host detected pid=" + std::to_wstring(pid));
            EnsureWatcherFiles(dllPath);
        }

        if (!injected)
        {
            if (IsTapLoaded(pid))
            {
                injected = true;
                WatchLog(L"tap already loaded pid=" + std::to_wstring(pid));
            }
            else
            {
                MutexGuard injectLock(kInjectMutexName);
                bool loadedNow = IsTapLoaded(pid);
                std::wstring error;
                if (!loadedNow)
                {
                    if (TryInject(dllPath, pid, error))
                        loadedNow = true;
                }
                if (loadedNow)
                {
                    injected = true;
                    WatchLog(L"injected ok pid=" + std::to_wstring(pid));
                }
                else if (error != lastInjectError)
                {
                    lastInjectError = error;
                    WatchLog(L"inject retry pid=" + std::to_wstring(pid) + L" " + error);
                }
            }
            if (!injected)
                Sleep(60);
        }
        else
        {
            Sleep(300);
        }
    }

    if (stopEvent)
        CloseHandle(stopEvent);
    if (watchMutex)
    {
        ReleaseMutex(watchMutex);
        CloseHandle(watchMutex);
    }
    return 0;
}

std::wstring SelfExePath()
{
    wchar_t buffer[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    return buffer;
}

std::wstring AutoStartDir()
{
    wchar_t localAppData[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH) == 0)
        return L"";
    return std::wstring(localAppData) + L"\\StartGlass";
}

std::wstring StartupShortcutPath()
{
    wchar_t appData[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"APPDATA", appData, MAX_PATH) == 0)
        return L"";
    return std::wstring(appData) + L"\\Microsoft\\Windows\\Start Menu\\Programs\\Startup\\" + kStartupLinkName;
}

bool CreateStartupShortcut(const std::wstring& target, std::wstring& error)
{
    std::wstring lnkPath = StartupShortcutPath();
    if (lnkPath.empty())
        return true;
    size_t slash = lnkPath.find_last_of(L'\\');
    if (slash != std::wstring::npos)
        CreateDirectoryW(lnkPath.substr(0, slash).c_str(), nullptr);

    HRESULT initHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IShellLinkW* link = nullptr;
    bool ok = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))))
    {
        link->SetPath(target.c_str());
        link->SetArguments(L"--watch");
        link->SetWorkingDirectory(AutoStartDir().c_str());
        link->SetDescription(L"StartGlass background watcher");
        IPersistFile* file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))))
        {
            ok = SUCCEEDED(file->Save(lnkPath.c_str(), TRUE));
            file->Release();
        }
        link->Release();
    }
    if (SUCCEEDED(initHr))
        CoUninitialize();
    if (!ok)
        error = L"无法创建启动文件夹快捷方式";
    return ok;
}

bool InstallAutoStart(std::wstring& error)
{
    std::wstring dir = AutoStartDir();
    if (dir.empty())
    {
        error = L"找不到本地应用数据目录";
        return false;
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring target = dir + L"\\StartGlass.exe";

    // Stop any previous watcher instance before replacing its executable.
    HANDLE stopEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, kWatchStopEventName);
    if (stopEvent)
    {
        SetEvent(stopEvent);
        CloseHandle(stopEvent);
        Sleep(400);
    }

    std::wstring self = SelfExePath();
    if (_wcsicmp(self.c_str(), target.c_str()) != 0)
    {
        if (!CopyFileW(self.c_str(), target.c_str(), FALSE))
        {
            error = L"复制 StartGlass.exe 失败，错误码 " + std::to_wstring(GetLastError());
            return false;
        }
    }

    std::wstring command = L"\"" + target + L"\" --watch";
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
    {
        error = L"无法写入开机启动项";
        return false;
    }
    LSTATUS status = RegSetValueExW(key, kRunValueName, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(command.c_str()), static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    if (status != ERROR_SUCCESS)
    {
        error = L"无法写入开机启动项";
        return false;
    }

    // Make sure Windows does not leave the Run entry disabled in Startup Apps.
    HKEY approved = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kStartupApprovedPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &approved, nullptr) == ERROR_SUCCESS)
    {
        const BYTE enabled[12] = { 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        RegSetValueExW(approved, kRunValueName, 0, REG_BINARY, enabled, sizeof(enabled));
        RegCloseKey(approved);
    }

    if (!CreateStartupShortcut(target, error))
        return false;

    if (!RegWriteDword(L"AutoStart", 1))
    {
        error = L"无法保存自动启动设置";
        return false;
    }

    HANDLE resetEvent = CreateEventW(nullptr, TRUE, FALSE, kWatchStopEventName);
    if (resetEvent)
    {
        ResetEvent(resetEvent);
        CloseHandle(resetEvent);
    }

    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::wstring mutableCommand = command;
    if (!CreateProcessW(target.c_str(), mutableCommand.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
    {
        error = L"启动后台守护进程失败，错误码 " + std::to_wstring(GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void RemoveAutoStart()
{
    RegWriteDword(L"AutoStart", 0);
    HANDLE stopEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE, kWatchStopEventName);
    if (stopEvent)
    {
        SetEvent(stopEvent);
        CloseHandle(stopEvent);
    }
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS)
    {
        RegDeleteValueW(key, kRunValueName);
        RegCloseKey(key);
    }
    std::wstring lnkPath = StartupShortcutPath();
    if (!lnkPath.empty())
        DeleteFileW(lnkPath.c_str());
    HKEY approved = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kStartupApprovedPath, 0, KEY_SET_VALUE, &approved) == ERROR_SUCCESS)
    {
        RegDeleteValueW(approved, kRunValueName);
        RegCloseKey(approved);
    }
}

void RestartStartHostClean()
{
    KillStartHost();
    Sleep(400);
    keybd_event(VK_CONTROL, 0, 0, 0);
    keybd_event(VK_ESCAPE, 0, 0, 0);
    keybd_event(VK_ESCAPE, 0, KEYEVENTF_KEYUP, 0);
    keybd_event(VK_CONTROL, 0, KEYEVENTF_KEYUP, 0);
    DWORD pid = 0;
    for (int i = 0; i < 60; ++i)
    {
        Sleep(150);
        pid = FindProcessId(kHostExe);
        if (pid)
            break;
    }
    if (pid)
    {
        Sleep(1200);
        keybd_event(VK_ESCAPE, 0, 0, 0);
        keybd_event(VK_ESCAPE, 0, KEYEVENTF_KEYUP, 0);
        Sleep(500);
    }
}

bool ResetEverything(std::wstring& error)
{
    // Remove auto-start registration and stop the background watcher.
    RemoveAutoStart();
    Sleep(700);

    std::wstring autoDir = AutoStartDir();
    if (!autoDir.empty())
    {
        DeleteFileW((autoDir + L"\\StartGlass.exe").c_str());
        DeleteFileW((autoDir + L"\\watcher.log").c_str());
        RemoveDirectoryW(autoDir.c_str());
    }

    // Stop the Start host so the injected DLL is unloaded and its files can be deleted.
    KillStartHost();
    Sleep(400);

    std::wstring dir = PackageTempDir();
    if (!dir.empty())
    {
        DeleteFileW((dir + kTapDllName).c_str());
        DeleteFileW((dir + L"\\startglass-bg.img").c_str());
        DeleteFileW((dir + L"\\startglass-config.dat").c_str());
        DeleteFileW((dir + L"\\startglass-debug.log").c_str());
        DeleteFileW((dir + L"\\startglass.log").c_str());
    }

    LONG status = RegDeleteTreeW(HKEY_CURRENT_USER, kRegPath);
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND && status != ERROR_PATH_NOT_FOUND)
    {
        error = L"删除注册表配置失败，错误码 " + std::to_wstring(status);
        return false;
    }

    // Restart the Start host without injection so the default Start screen is active immediately.
    RestartStartHostClean();
    return true;
}

// ---------------------------------------------------------------------------
// Console output for CLI mode
// ---------------------------------------------------------------------------

void ConsolePrint(const std::wstring& text)
{
    static bool initialized = false;
    if (!initialized)
    {
        initialized = true;
        if (AttachConsole(ATTACH_PARENT_PROCESS))
        {
            FILE* dummy = nullptr;
            freopen_s(&dummy, "CONOUT$", "w", stdout);
            freopen_s(&dummy, "CONOUT$", "w", stderr);
        }
    }
    wprintf(L"%ls\n", text.c_str());
    fflush(stdout);
}

// ---------------------------------------------------------------------------
// GUI
// ---------------------------------------------------------------------------

struct GuiState
{
    HINSTANCE instance = nullptr;
    HWND hwndOwnerPlaceholder = nullptr;
    HFONT font = nullptr;
    HWND lblImage = nullptr;
    HWND lblOverlay = nullptr;
    HWND lblTile = nullptr;
    HWND lblGroup = nullptr;
    HWND editImage = nullptr;
    HWND btnBrowse = nullptr;
    HWND btnLang = nullptr;
    HWND sliderOverlay = nullptr;
    HWND sliderTile = nullptr;
    HWND sliderGroup = nullptr;
    HWND valOverlay = nullptr;
    HWND valTile = nullptr;
    HWND valGroup = nullptr;
    HWND btnApply = nullptr;
    HWND btnReset = nullptr;
    HWND chkAuto = nullptr;
    HWND status = nullptr;
    bool chinese = false;
    std::wstring dllPath;
};

GuiState g_ui;

const wchar_t* Tr(const wchar_t* en, const wchar_t* zh)
{
    return g_ui.chinese ? zh : en;
}

void ApplyLanguage(HWND hwnd)
{
    SetWindowTextW(hwnd, Tr(L"StartGlass - Start Screen Background & Opacity", L"StartGlass — 开始屏幕背景与透明度"));
    SetWindowTextW(g_ui.lblImage, Tr(L"Background image:", L"背景图片："));
    SetWindowTextW(g_ui.lblOverlay, Tr(L"Overlay between background and icons (0 = none, 100 = solid gray):",
        L"背景与图标之间的遮罩浓度（0 = 无遮罩，100 = 纯灰）："));
    SetWindowTextW(g_ui.lblTile, Tr(L"Tile background opacity (0 = fully transparent, 100 = default):",
        L"磁贴背景不透明度（0 = 完全透明，100 = 原样）："));
    SetWindowTextW(g_ui.lblGroup, Tr(L"Group/folder plate opacity (0 = fully transparent, 100 = default):",
        L"分组/文件夹底板不透明度（0 = 完全透明，100 = 原样）："));
    SetWindowTextW(g_ui.btnBrowse, Tr(L"Browse...", L"浏览..."));
    SetWindowTextW(g_ui.btnApply, Tr(L"Apply && Inject", L"应用并注入"));
    SetWindowTextW(g_ui.btnLang, Tr(L"中文", L"English"));
    SetWindowTextW(g_ui.btnReset, Tr(L"Reset", L"重置"));
    SetWindowTextW(g_ui.chkAuto, Tr(L"Apply automatically at sign-in (background watcher)", L"开机自动应用（后台自动注入）"));
    SetWindowTextW(g_ui.status, Tr(L"Tip: run this program again after each reboot; click \"Apply & Inject\" after changing values.",
        L"提示：每次重启电脑后需要重新运行本程序；修改数值后需点“应用并注入”。"));
}

HWND MakeControl(DWORD exStyle, const wchar_t* className, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id)
{
    HWND control = CreateWindowExW(exStyle, className, text, style | WS_CHILD | WS_VISIBLE, x, y, w, h,
        g_ui.hwndOwnerPlaceholder ? g_ui.hwndOwnerPlaceholder : nullptr, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), g_ui.instance, nullptr);
    if (control && g_ui.font)
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(g_ui.font), TRUE);
    return control;
}

void UpdateValueLabel(HWND slider, HWND label)
{
    int pos = static_cast<int>(SendMessageW(slider, TBM_GETPOS, 0, 0));
    SetWindowTextW(label, std::to_wstring(pos).c_str());
}

void OnBrowse()
{
    wchar_t file[MAX_PATH] = {};
    GetWindowTextW(g_ui.editImage, file, MAX_PATH);
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_ui.hwndOwnerPlaceholder;
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = g_ui.chinese
        ? L"图片文件 (*.jpg;*.jpeg;*.png;*.bmp;*.gif)\0*.jpg;*.jpeg;*.png;*.bmp;*.gif\0所有文件 (*.*)\0*.*\0\0"
        : L"Image files (*.jpg;*.jpeg;*.png;*.bmp;*.gif)\0*.jpg;*.jpeg;*.png;*.bmp;*.gif\0All files (*.*)\0*.*\0\0";
    ofn.nFilterIndex = 1;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (GetOpenFileNameW(&ofn))
        SetWindowTextW(g_ui.editImage, file);
}

void OnApply()
{
    wchar_t image[MAX_PATH] = {};
    GetWindowTextW(g_ui.editImage, image, MAX_PATH);
    std::wstring imagePath = image;
    // Trim spaces.
    while (!imagePath.empty() && (imagePath.front() == L' ' || imagePath.front() == L'\t'))
        imagePath.erase(imagePath.begin());
    while (!imagePath.empty() && (imagePath.back() == L' ' || imagePath.back() == L'\t'))
        imagePath.pop_back();

    if (!imagePath.empty() && GetFileAttributesW(imagePath.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        MessageBoxW(g_ui.hwndOwnerPlaceholder, Tr(L"Background image not found. Please check the path.", L"找不到所选的背景图片，请检查路径。"), L"StartGlass", MB_ICONWARNING);
        return;
    }

    int overlay = static_cast<int>(SendMessageW(g_ui.sliderOverlay, TBM_GETPOS, 0, 0));
    int tile = static_cast<int>(SendMessageW(g_ui.sliderTile, TBM_GETPOS, 0, 0));
    int group = static_cast<int>(SendMessageW(g_ui.sliderGroup, TBM_GETPOS, 0, 0));

    if (!RegWriteString(L"BackgroundImage", imagePath) ||
        !RegWriteDword(L"BackgroundOpacity", static_cast<DWORD>(overlay)) ||
        !RegWriteDword(L"TileOpacity", static_cast<DWORD>(tile)) ||
        !RegWriteDword(L"GroupPlateOpacity", static_cast<DWORD>(group)))
    {
        MessageBoxW(g_ui.hwndOwnerPlaceholder, Tr(L"Failed to write settings to the registry.", L"写入注册表配置失败。"), L"StartGlass", MB_ICONERROR);
        return;
    }

    SetWindowTextW(g_ui.status, Tr(L"Applying and injecting, please wait...", L"正在应用并注入，请稍候..."));
    UpdateWindow(g_ui.status);
    EnableWindow(g_ui.btnApply, FALSE);

    std::wstring error;
    bool ok = ApplyEverything(error);
    EnableWindow(g_ui.btnApply, TRUE);
    if (ok)
        SetWindowTextW(g_ui.status, Tr(L"Applied and injected. Press the Win key to view the Start screen.",
            L"已应用并注入。请按 Win 键查看开始屏幕效果。"));
    else
        SetWindowTextW(g_ui.status, (std::wstring(Tr(L"Failed: ", L"失败：")) + error).c_str());
}

void OnReset()
{
    if (MessageBoxW(g_ui.hwndOwnerPlaceholder,
            Tr(L"Reset all StartGlass settings and restore the default Start screen?",
                L"确定要重置所有 StartGlass 设置并恢复默认开始屏幕吗？"),
            L"StartGlass", MB_ICONQUESTION | MB_YESNO) != IDYES)
        return;

    SetWindowTextW(g_ui.status, Tr(L"Resetting, please wait...", L"正在重置，请稍候..."));
    UpdateWindow(g_ui.status);
    EnableWindow(g_ui.btnApply, FALSE);
    EnableWindow(g_ui.btnReset, FALSE);

    std::wstring error;
    bool ok = ResetEverything(error);
    EnableWindow(g_ui.btnApply, TRUE);
    EnableWindow(g_ui.btnReset, TRUE);
    if (!ok)
    {
        SetWindowTextW(g_ui.status, (std::wstring(Tr(L"Failed: ", L"失败：")) + error).c_str());
        return;
    }

    SetWindowTextW(g_ui.editImage, L"");
    struct SliderInit { HWND slider; HWND label; DWORD value; };
    SliderInit sliders[] = {
        { g_ui.sliderOverlay, g_ui.valOverlay, 0 },
        { g_ui.sliderTile, g_ui.valTile, 100 },
        { g_ui.sliderGroup, g_ui.valGroup, 100 },
    };
    for (auto& s : sliders)
    {
        SendMessageW(s.slider, TBM_SETPOS, TRUE, static_cast<LPARAM>(s.value));
        UpdateValueLabel(s.slider, s.label);
    }
    SendMessageW(g_ui.chkAuto, BM_SETCHECK, BST_UNCHECKED, 0);
    SetWindowTextW(g_ui.status, Tr(L"Reset complete. All StartGlass settings were removed and the Start screen is back to default.",
        L"已重置：所有 StartGlass 设置已清除，开始屏幕已恢复默认。"));
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_CREATE:
    {
        g_ui.hwndOwnerPlaceholder = hwnd;
        NONCLIENTMETRICSW metrics = {};
        metrics.cbSize = sizeof(metrics);
        if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
            g_ui.font = CreateFontIndirectW(&metrics.lfMessageFont);

        const DWORD editStyle = WS_TABSTOP | ES_AUTOHSCROLL;
        const DWORD buttonStyle = WS_TABSTOP | BS_PUSHBUTTON;
        const DWORD sliderStyle = WS_TABSTOP | TBS_HORZ | TBS_AUTOTICKS;

        g_ui.lblImage = MakeControl(0, L"Static", L"Background image:", 0, 16, 22, 84, 22, 0);
        g_ui.editImage = MakeControl(WS_EX_CLIENTEDGE, L"Edit", L"", editStyle, 104, 18, 380, 26, IDC_EDIT_IMAGE);
        g_ui.btnBrowse = MakeControl(0, L"Button", L"Browse...", buttonStyle, 494, 17, 104, 28, IDC_BTN_BROWSE);

        g_ui.lblOverlay = MakeControl(0, L"Static", L"", 0, 16, 68, 380, 22, 0);
        g_ui.sliderOverlay = MakeControl(0, TRACKBAR_CLASSW, L"", sliderStyle, 396, 60, 170, 34, IDC_SLIDER_OVERLAY);
        g_ui.valOverlay = MakeControl(0, L"Static", L"0", 0, 574, 68, 36, 22, IDC_VAL_OVERLAY);

        g_ui.lblTile = MakeControl(0, L"Static", L"", 0, 16, 120, 380, 22, 0);
        g_ui.sliderTile = MakeControl(0, TRACKBAR_CLASSW, L"", sliderStyle, 396, 112, 170, 34, IDC_SLIDER_TILE);
        g_ui.valTile = MakeControl(0, L"Static", L"100", 0, 574, 120, 36, 22, IDC_VAL_TILE);

        g_ui.lblGroup = MakeControl(0, L"Static", L"", 0, 16, 172, 380, 22, 0);
        g_ui.sliderGroup = MakeControl(0, TRACKBAR_CLASSW, L"", sliderStyle, 396, 164, 170, 34, IDC_SLIDER_GROUP);
        g_ui.valGroup = MakeControl(0, L"Static", L"100", 0, 574, 172, 36, 22, IDC_VAL_GROUP);

        g_ui.btnApply = MakeControl(0, L"Button", L"Apply && Inject", buttonStyle, 16, 232, 140, 34, IDC_BTN_APPLY);
        g_ui.status = MakeControl(0, L"Static", L"", 0, 172, 236, 376, 36, IDC_STATIC_STATUS);
        g_ui.btnLang = MakeControl(0, L"Button", L"中文", buttonStyle, 558, 232, 86, 34, IDC_BTN_LANG);
        g_ui.btnReset = MakeControl(0, L"Button", L"Reset", buttonStyle, 552, 272, 92, 30, IDC_BTN_RESET);
        g_ui.chkAuto = MakeControl(0, L"Button", L"", WS_TABSTOP | BS_AUTOCHECKBOX, 16, 278, 460, 24, IDC_CHK_AUTO);
        if (RegReadDword(L"AutoStart", 0) == 1)
            SendMessageW(g_ui.chkAuto, BM_SETCHECK, BST_CHECKED, 0);

        ApplyLanguage(hwnd);

        // Load current configuration.
        std::wstring image = RegReadString(L"BackgroundImage");
        SetWindowTextW(g_ui.editImage, image.c_str());
        struct SliderInit { HWND slider; HWND label; DWORD value; };
        SliderInit sliders[] = {
            { g_ui.sliderOverlay, g_ui.valOverlay, RegReadDword(L"BackgroundOpacity", 0) },
            { g_ui.sliderTile, g_ui.valTile, RegReadDword(L"TileOpacity", 100) },
            { g_ui.sliderGroup, g_ui.valGroup, RegReadDword(L"GroupPlateOpacity", 100) },
        };
        for (auto& s : sliders)
        {
            SendMessageW(s.slider, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
            SendMessageW(s.slider, TBM_SETTICFREQ, 10, 0);
            SendMessageW(s.slider, TBM_SETPOS, TRUE, static_cast<LPARAM>(s.value));
            UpdateValueLabel(s.slider, s.label);
        }
        return 0;
    }
    case WM_HSCROLL:
    {
        HWND slider = reinterpret_cast<HWND>(lParam);
        if (slider == g_ui.sliderOverlay) UpdateValueLabel(g_ui.sliderOverlay, g_ui.valOverlay);
        else if (slider == g_ui.sliderTile) UpdateValueLabel(g_ui.sliderTile, g_ui.valTile);
        else if (slider == g_ui.sliderGroup) UpdateValueLabel(g_ui.sliderGroup, g_ui.valGroup);
        return 0;
    }
    case WM_COMMAND:
        switch (LOWORD(wParam))
        {
        case IDC_BTN_BROWSE: OnBrowse(); return 0;
        case IDC_BTN_APPLY: OnApply(); return 0;
        case IDC_BTN_RESET: OnReset(); return 0;
        case IDC_BTN_LANG:
            g_ui.chinese = !g_ui.chinese;
            RegWriteString(L"Language", g_ui.chinese ? L"zh" : L"en");
            ApplyLanguage(hwnd);
            return 0;
        case IDC_CHK_AUTO:
            if (HIWORD(wParam) == BN_CLICKED)
            {
                bool enable = SendMessageW(g_ui.chkAuto, BM_GETCHECK, 0, 0) == BST_CHECKED;
                if (enable)
                {
                    std::wstring error;
                    if (!InstallAutoStart(error))
                    {
                        SendMessageW(g_ui.chkAuto, BM_SETCHECK, BST_UNCHECKED, 0);
                        MessageBoxW(hwnd, (std::wstring(Tr(L"Failed to enable auto-start: ", L"开启开机自动应用失败：")) + error).c_str(),
                            L"StartGlass", MB_ICONERROR);
                    }
                    else
                    {
                        SetWindowTextW(g_ui.status, Tr(L"Auto-start enabled: StartGlass will apply automatically at sign-in.",
                            L"已开启开机自动应用：登录后会自动注入并应用设置。"));
                    }
                }
                else
                {
                    RemoveAutoStart();
                    SetWindowTextW(g_ui.status, Tr(L"Auto-start disabled.", L"已关闭开机自动应用。"));
                }
            }
            return 0;
        }
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode(reinterpret_cast<HDC>(wParam), TRANSPARENT);
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
    case WM_DESTROY:
        if (g_ui.font)
            DeleteObject(g_ui.font);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

bool RunGui(HINSTANCE instance)
{
    g_ui.instance = instance;
    // Interface defaults to English; the language button toggles and saves Chinese.
    std::wstring language = RegReadString(L"Language");
    g_ui.chinese = (language == L"zh" || language == L"zh-CN" || language == L"chinese");
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    HICON icon = reinterpret_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
        GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    HICON iconSmall = reinterpret_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.hIcon = icon;
    wc.hIconSm = iconSmall;
    wc.lpszClassName = L"StartGlassMainWindow";
    if (!RegisterClassExW(&wc))
        return false;

    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT rect = { 0, 0, 660, 316 };
    AdjustWindowRect(&rect, style, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"StartGlass", style,
        CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr, instance, nullptr);
    if (!hwnd)
        return false;
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (icon)
        DestroyIcon(icon);
    if (iconSmall)
        DestroyIcon(iconSmall);
    return true;
}

// ---------------------------------------------------------------------------
// CLI
// ---------------------------------------------------------------------------

bool ParsePercent(const wchar_t* text, DWORD& out)
{
    if (!text || !*text)
        return false;
    wchar_t* end = nullptr;
    unsigned long value = wcstoul(text, &end, 10);
    if (end == text || *end != L'\0')
        return false;
    if (value > 100)
        value = 100;
    out = static_cast<DWORD>(value);
    return true;
}

} // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    if (argv)
    {
        for (int i = 1; i < argc; ++i)
            args.push_back(argv[i]);
        LocalFree(argv);
    }

    for (const auto& arg : args)
    {
        if (arg == L"--watch")
            return RunWatcher();
    }
    bool forceGui = false;
    bool cliMode = false;
    bool chineseCli = false;
    for (size_t i = 0; i + 1 < args.size(); ++i)
    {
        if (args[i] == L"--lang" || args[i] == L"-l")
        {
            const std::wstring& value = args[i + 1];
            chineseCli = (value == L"zh" || value == L"zh-CN" || value == L"zh-cn" || value == L"中文");
        }
    }
    auto Cli = [chineseCli](const wchar_t* en, const wchar_t* zh) -> const wchar_t*
    {
        return chineseCli ? zh : en;
    };

    std::wstring image;
    bool hasImage = false;
    DWORD overlay = 0, tile = 100, group = 100;
    bool hasOverlay = false, hasTile = false, hasGroup = false;
    bool hasAuto = false, hasNoAuto = false, hasReset = false;
    std::wstring parseError;

    for (size_t i = 0; i < args.size(); ++i)
    {
        const std::wstring& arg = args[i];
        auto next = [&](const wchar_t* name) -> const wchar_t*
        {
            if (i + 1 >= args.size())
            {
                parseError = std::wstring(Cli(L"Option ", L"参数 ")) + name + Cli(L" requires a value", L" 缺少取值");
                return nullptr;
            }
            return args[++i].c_str();
        };
        if (arg == L"--gui")
        {
            forceGui = true;
        }
        else if (arg == L"--auto")
        {
            hasAuto = true;
            cliMode = true;
        }
        else if (arg == L"--no-auto")
        {
            hasNoAuto = true;
            cliMode = true;
        }
        else if (arg == L"--reset")
        {
            hasReset = true;
            cliMode = true;
        }
        else if (arg == L"--lang" || arg == L"-l")
        {
            const wchar_t* value = next(L"--lang");
            if (!value) break;
        }
        else if (arg == L"--image" || arg == L"-i")
        {
            const wchar_t* value = next(L"--image");
            if (!value) break;
            image = value;
            hasImage = true;
            cliMode = true;
        }
        else if (arg == L"--overlay" || arg == L"--opacity" || arg == L"-o")
        {
            const wchar_t* value = next(L"--overlay");
            if (!value) break;
            if (!ParsePercent(value, overlay))
            {
                parseError = Cli(L"Invalid overlay value (expected 0-100)", L"无效的遮罩浓度数值（应为 0-100）");
                break;
            }
            hasOverlay = true;
            cliMode = true;
        }
        else if (arg == L"--tile")
        {
            const wchar_t* value = next(L"--tile");
            if (!value) break;
            if (!ParsePercent(value, tile))
            {
                parseError = Cli(L"Invalid tile opacity value (expected 0-100)", L"无效的磁贴透明度数值（应为 0-100）");
                break;
            }
            hasTile = true;
            cliMode = true;
        }
        else if (arg == L"--group")
        {
            const wchar_t* value = next(L"--group");
            if (!value) break;
            if (!ParsePercent(value, group))
            {
                parseError = Cli(L"Invalid group plate opacity value (expected 0-100)", L"无效的分组底板透明度数值（应为 0-100）");
                break;
            }
            hasGroup = true;
            cliMode = true;
        }
        else if (arg == L"--help" || arg == L"-h" || arg == L"/?")
        {
            cliMode = true;
        }
    }

    if (forceGui || (!cliMode && parseError.empty()))
        return RunGui(instance) ? 0 : 1;

    if (!parseError.empty())
    {
        ConsolePrint(L"StartGlass: " + parseError);
        return 1;
    }

    bool hasAnyApply = hasImage || hasOverlay || hasTile || hasGroup;
    if (!hasAnyApply && !hasAuto && !hasNoAuto && !hasReset)
    {
        ConsolePrint(Cli(L"StartGlass - Start Screen Background & Opacity Tool", L"StartGlass - 开始屏幕背景与透明度工具"));
        ConsolePrint(Cli(L"Usage: StartGlass.exe [--lang en|zh] [--image <path>] [--overlay <0-100>] [--tile <0-100>] [--group <0-100>] [--auto|--no-auto] [--reset]",
            L"用法：StartGlass.exe [--lang en|zh] [--image <图片路径>] [--overlay <0-100>] [--tile <0-100>] [--group <0-100>] [--auto|--no-auto] [--reset]"));
        ConsolePrint(Cli(L"Run without arguments to open the graphical interface (English by default).",
            L"不带参数运行会打开图形界面（默认英文）。"));
        ConsolePrint(Cli(L"--auto installs a background watcher that applies the settings automatically after every sign-in.",
            L"--auto 安装后台守护，登录后自动注入并应用当前设置。"));
        ConsolePrint(Cli(L"--reset removes all StartGlass settings, files and injection and restores the default Start screen.",
            L"--reset 清除所有 StartGlass 设置、文件和注入，恢复默认开始屏幕。"));
        return 0;
    }

    if (hasReset)
    {
        std::wstring resetError;
        if (!ResetEverything(resetError))
        {
            ConsolePrint(std::wstring(Cli(L"StartGlass: reset failed - ", L"StartGlass: 重置失败 - ")) + resetError);
            return 1;
        }
        ConsolePrint(Cli(L"StartGlass: reset complete. All settings were removed and the Start screen is back to default.",
            L"StartGlass: 已重置，所有设置已清除，开始屏幕已恢复默认。"));
        return 0;
    }

    if (hasImage && !RegWriteString(L"BackgroundImage", image))
    {
        ConsolePrint(Cli(L"StartGlass: failed to write registry", L"StartGlass: 写入注册表失败"));
        return 1;
    }
    if (hasOverlay && !RegWriteDword(L"BackgroundOpacity", overlay)) { ConsolePrint(Cli(L"StartGlass: failed to write registry", L"StartGlass: 写入注册表失败")); return 1; }
    if (hasTile && !RegWriteDword(L"TileOpacity", tile)) { ConsolePrint(Cli(L"StartGlass: failed to write registry", L"StartGlass: 写入注册表失败")); return 1; }
    if (hasGroup && !RegWriteDword(L"GroupPlateOpacity", group)) { ConsolePrint(Cli(L"StartGlass: failed to write registry", L"StartGlass: 写入注册表失败")); return 1; }

    std::wstring error;
    if (hasAnyApply && !ApplyEverything(error))
    {
        ConsolePrint(std::wstring(Cli(L"StartGlass: failed - ", L"StartGlass: 失败 - ")) + error);
        return 1;
    }
    if (hasAnyApply)
    {
        ConsolePrint(Cli(L"StartGlass: applied and injected. Press the Win key to view the Start screen.",
            L"StartGlass: 已应用并注入。请按 Win 键查看开始屏幕效果。"));
    }
    if (hasAuto)
    {
        if (!InstallAutoStart(error))
        {
            ConsolePrint(std::wstring(Cli(L"StartGlass: failed to enable auto-start - ", L"StartGlass: 开启自动应用失败 - ")) + error);
            return 1;
        }
        ConsolePrint(Cli(L"StartGlass: auto-start enabled.", L"StartGlass: 已开启开机自动应用。"));
    }
    if (hasNoAuto)
    {
        RemoveAutoStart();
        ConsolePrint(Cli(L"StartGlass: auto-start disabled.", L"StartGlass: 已关闭开机自动应用。"));
    }
    return 0;
}
