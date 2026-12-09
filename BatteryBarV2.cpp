// ============================================================================
//  PC Battery Bar - native C++ version (Win32 + GDI+, no other dependencies)
//
//  Same behaviour as the fixed Python version:
//    * waits for the taskbar (Shell_TrayWnd) before showing the bar
//    * re-raises (SetWindowPos TOPMOST) every 0.3 s and on every foreground change
//    * single instance (named mutex)
//    * autostart: HKCU Run key + per-user, non-elevated Task Scheduler task (15 s delay)
//    * "Exit" keeps autostart, "Remove from startup & exit" removes it
//    * everything logged to %LOCALAPPDATA%\BatteryBar\battery_bar.log (+ crash.log)
//    * left click = change colour, right click = menu
//
//  New:
//    * neon battery UI (glow outline, % on left, status text below, charger icon)
//    * reacts instantly to the "TaskbarCreated" message (explorer.exe restart)
//    * DPI aware, colours saved in HKCU\Software\BatteryBar
//    * schtasks output decoded properly (UTF-16 / OEM) so "already up to date" works
//
//  Build (MSVC, "x64 Native Tools Command Prompt"):
//    cl /nologo /O2 /EHsc /MT BatteryBar.cpp /link /SUBSYSTEM:WINDOWS /OUT:BatteryBar.exe
//  Build (MinGW-w64 / MSYS2):
//    g++ -O2 -s -static -mwindows BatteryBar.cpp -o BatteryBar.exe -lgdiplus -lgdi32 -luser32 -ladvapi32 -lcomdlg32
// ============================================================================

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define NOMINMAX

#include <windows.h>
#include <commdlg.h>
#include <algorithm>
using std::min;
using std::max;
#include <objidl.h>
#include <gdiplus.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "gdiplus.lib")
#endif

// --- App identity -----------------------------------------------------------
static const wchar_t* const APP_NAME     = L"BatteryBar";
static const wchar_t* const WND_CLASS    = L"BatteryBarWindow";
static const wchar_t* const TASK_VERSION = L"v3";   // bump to force the scheduled task to be rewritten

// ============================================================================
//  SMALL HELPERS
// ============================================================================
static std::wstring GetEnv(const wchar_t* name)
{
    DWORD n = GetEnvironmentVariableW(name, nullptr, 0);
    if (!n) return L"";
    std::wstring s(n, L'\0');
    DWORD got = GetEnvironmentVariableW(name, &s[0], n);
    s.resize(got);
    return s;
}

static std::string ToUtf8(const std::wstring& w)
{
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static std::wstring ExePath()
{
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 4);
    return std::wstring(buf, n);
}

static std::wstring DirName(const std::wstring& p)
{
    size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? L"." : p.substr(0, i);
}

static unsigned long UptimeSeconds()
{
    return (unsigned long)(GetTickCount64() / 1000ULL);
}

// ============================================================================
//  LOGGING  (%LOCALAPPDATA%\BatteryBar\battery_bar.log + crash.log)
// ============================================================================
static CRITICAL_SECTION g_logCs;
static std::wstring     g_logDir;
static std::wstring     g_logPath;
static std::map<std::wstring, ULONGLONG> g_lastLogged;

static void InitLogging()
{
    InitializeCriticalSection(&g_logCs);
    std::wstring base = GetEnv(L"LOCALAPPDATA");
    if (base.empty()) base = GetEnv(L"USERPROFILE");
    g_logDir = base.empty() ? L"." : base + L"\\" + APP_NAME;
    if (!CreateDirectoryW(g_logDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        std::wstring t = GetEnv(L"TEMP");
        g_logDir = t.empty() ? L"." : t;
    }
    g_logPath = g_logDir + L"\\battery_bar.log";
}

// keep the log small: battery_bar.log -> .1 -> .2 (like RotatingFileHandler, 200 KB)
static void RotateLogIfNeeded()
{
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(g_logPath.c_str(), GetFileExInfoStandard, &fad)) return;
    ULONGLONG size = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    if (size < 200000ULL) return;
    DeleteFileW((g_logPath + L".2").c_str());
    MoveFileExW((g_logPath + L".1").c_str(), (g_logPath + L".2").c_str(), MOVEFILE_REPLACE_EXISTING);
    MoveFileExW(g_logPath.c_str(), (g_logPath + L".1").c_str(), MOVEFILE_REPLACE_EXISTING);
}

static void LogV(const wchar_t* level, const wchar_t* fmt, va_list ap)
{
    wchar_t msg[2048];
    _vsnwprintf(msg, 2047, fmt, ap);
    msg[2047] = 0;

    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t line[2300];
    _snwprintf(line, 2299, L"%04d-%02d-%02d %02d:%02d:%02d,%03d [pid %lu] %ls %ls\r\n",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
               (unsigned long)GetCurrentProcessId(), level, msg);
    line[2299] = 0;

    EnterCriticalSection(&g_logCs);
    RotateLogIfNeeded();
    HANDLE h = CreateFileW(g_logPath.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        std::string u = ToUtf8(line);
        DWORD w = 0;
        WriteFile(h, u.data(), (DWORD)u.size(), &w, nullptr);
        CloseHandle(h);
    }
    LeaveCriticalSection(&g_logCs);
}

static void LogInfo(const wchar_t* fmt, ...)  { va_list ap; va_start(ap, fmt); LogV(L"INFO",    fmt, ap); va_end(ap); }
static void LogWarn(const wchar_t* fmt, ...)  { va_list ap; va_start(ap, fmt); LogV(L"WARNING", fmt, ap); va_end(ap); }
static void LogError(const wchar_t* fmt, ...) { va_list ap; va_start(ap, fmt); LogV(L"ERROR",   fmt, ap); va_end(ap); }

// log an error at most once a minute per tag (avoids log spam)
static void LogThrottled(const wchar_t* tag, const wchar_t* fmt, ...)
{
    ULONGLONG now = GetTickCount64();
    bool ok;
    EnterCriticalSection(&g_logCs);
    std::map<std::wstring, ULONGLONG>::iterator it = g_lastLogged.find(tag);
    ok = (it == g_lastLogged.end()) || (now - it->second > 60000ULL);
    if (ok) g_lastLogged[tag] = now;
    LeaveCriticalSection(&g_logCs);
    if (!ok) return;
    va_list ap;
    va_start(ap, fmt);
    LogV(L"ERROR", fmt, ap);
    va_end(ap);
}

// hard-crash dump (replacement for Python faulthandler)
static FILE* g_crashFile = nullptr;

static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep)
{
    if (g_crashFile && ep && ep->ExceptionRecord) {
        fprintf(g_crashFile, "Fatal exception: code=0x%08lX address=%p pid=%lu uptime=%lus\n",
                (unsigned long)ep->ExceptionRecord->ExceptionCode,
                ep->ExceptionRecord->ExceptionAddress,
                (unsigned long)GetCurrentProcessId(), UptimeSeconds());
        fflush(g_crashFile);
    }
    LogError(L"Fatal exception, see crash.log");
    return EXCEPTION_EXECUTE_HANDLER;
}

static void OnTerminate()
{
    LogError(L"std::terminate called (uncaught C++ exception)");
    ExitProcess(3);
}

static void InstallCrashHandlers()
{
    g_crashFile = _wfopen((g_logDir + L"\\crash.log").c_str(), L"a");
    SetUnhandledExceptionFilter(CrashFilter);
    std::set_terminate(OnTerminate);
}

// ============================================================================
//  SINGLE INSTANCE  (Run key + Task Scheduler never stack two bars)
// ============================================================================
static HANDLE g_mutex  = nullptr;
static HANDLE g_pidMap = nullptr;

// owner publishes its PID so a later instance can kill it if it is stuck
static void PublishOwnerPid()
{
    g_pidMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(DWORD),
                                  L"Local\\BatteryBar_OwnerPid");
    if (!g_pidMap) return;
    DWORD* p = (DWORD*)MapViewOfFile(g_pidMap, FILE_MAP_WRITE, 0, 0, sizeof(DWORD));
    if (p) { *p = GetCurrentProcessId(); UnmapViewOfFile(p); }
}

static DWORD ReadOwnerPid()
{
    HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, L"Local\\BatteryBar_OwnerPid");
    if (!m) return 0;
    DWORD pid = 0;
    DWORD* p = (DWORD*)MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(DWORD));
    if (p) { pid = *p; UnmapViewOfFile(p); }
    CloseHandle(m);
    return pid;
}

static bool OwnerLooksHealthy()
{
    HWND w = FindWindowW(WND_CLASS, nullptr);      // finds hidden windows too
    return w && !IsHungAppWindow(w);
}

// true = this process is the one instance and must run
static bool EnsureSingleInstance()
{
    g_mutex = CreateMutexW(nullptr, FALSE, L"Local\\BatteryBar_SingleInstance");
    DWORD err = GetLastError();
    if (!g_mutex) return false;
    if (err != ERROR_ALREADY_EXISTS) { PublishOwnerPid(); return true; }

    // mutex exists: only trust it if the owner has a live window (20 s grace)
    for (int i = 0; i < 40; ++i) {
        if (OwnerLooksHealthy()) return false;
        Sleep(500);
    }
    DWORD pid = ReadOwnerPid();
    LogWarn(L"Mutex owner (pid %lu) has no live window after 20 s - replacing it", (unsigned long)pid);
    if (pid && pid != GetCurrentProcessId()) {
        HANDLE ph = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
        if (ph) {
            TerminateProcess(ph, 1);
            WaitForSingleObject(ph, 5000);
            CloseHandle(ph);
        }
    }
    PublishOwnerPid();
    return true;
}

// ============================================================================
//  RUN A HIDDEN PROCESS AND CAPTURE OUTPUT  (stdin = NUL, 30 s timeout)
// ============================================================================
struct ProcResult {
    bool        started  = false;
    bool        timedOut = false;
    DWORD       exitCode = (DWORD)-1;
    std::string out;
};

static ProcResult RunProcess(const std::wstring& cmdline, DWORD timeoutMs = 30000)
{
    ProcResult r;
    SECURITY_ATTRIBUTES sa;
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = nullptr;
    sa.bInheritHandle = TRUE;

    HANDLE hRead = nullptr, hWrite = nullptr;
    if (!CreatePipe(&hRead, &hWrite, &sa, 1 << 16)) return r;
    SetHandleInformation(hRead, HANDLE_FLAG_INHERIT, 0);
    HANDLE hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    STARTUPINFOW si;
    ZeroMemory(&si, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = hNul;
    si.hStdOutput = hWrite;
    si.hStdError = hWrite;

    PROCESS_INFORMATION pi;
    ZeroMemory(&pi, sizeof(pi));
    std::vector<wchar_t> cmd(cmdline.begin(), cmdline.end());
    cmd.push_back(0);

    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                             nullptr, nullptr, &si, &pi);
    DWORD createErr = GetLastError();
    CloseHandle(hWrite);
    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
    if (!ok) {
        CloseHandle(hRead);
        LogError(L"CreateProcess failed (error %lu): %ls", (unsigned long)createErr, cmdline.c_str());
        return r;
    }
    r.started = true;

    char buf[4096];
    ULONGLONG deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        DWORD avail = 0;
        while (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail) {
            DWORD got = 0;
            if (!ReadFile(hRead, buf, min<DWORD>(avail, (DWORD)sizeof(buf)), &got, nullptr) || !got) break;
            r.out.append(buf, got);
        }
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) {
            avail = 0;
            while (PeekNamedPipe(hRead, nullptr, 0, nullptr, &avail, nullptr) && avail) {
                DWORD got = 0;
                if (!ReadFile(hRead, buf, min<DWORD>(avail, (DWORD)sizeof(buf)), &got, nullptr) || !got) break;
                r.out.append(buf, got);
            }
            break;
        }
        if (GetTickCount64() > deadline) {
            TerminateProcess(pi.hProcess, 1);
            r.timedOut = true;
            break;
        }
    }
    GetExitCodeProcess(pi.hProcess, &r.exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    CloseHandle(hRead);
    return r;
}

// schtasks may answer in UTF-16 or in the OEM/ANSI code page: handle all of them
static std::wstring DecodeOutput(const std::string& s)
{
    if (s.empty()) return L"";
    if (s.size() >= 2 && (unsigned char)s[0] == 0xFF && (unsigned char)s[1] == 0xFE) {
        std::wstring w((s.size() - 2) / 2, L'\0');
        if (!w.empty()) memcpy(&w[0], s.data() + 2, w.size() * sizeof(wchar_t));
        return w;
    }
    if (s.find('\0') != std::string::npos) {
        std::wstring w(s.size() / 2, L'\0');
        if (!w.empty()) memcpy(&w[0], s.data(), w.size() * sizeof(wchar_t));
        return w;
    }
    UINT cp = CP_UTF8;
    int n = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (n <= 0) {
        cp = CP_OEMCP;
        n = MultiByteToWideChar(cp, 0, s.data(), (int)s.size(), nullptr, 0);
    }
    if (n <= 0) return L"";
    std::wstring w(n, L'\0');
    MultiByteToWideChar(cp, cp == CP_UTF8 ? MB_ERR_INVALID_CHARS : 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

static std::wstring Trim(const std::wstring& s)
{
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::wstring XmlEscape(const std::wstring& s)
{
    std::wstring o;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c == L'&')      o += L"&amp;";
        else if (c == L'<') o += L"&lt;";
        else if (c == L'>') o += L"&gt;";
        else                o += c;
    }
    return o;
}

// ============================================================================
//  AUTOSTART
//  Layer 1: HKCU Run key   (backup, starts immediately at logon)
//  Layer 2: Task Scheduler (per-user, 15 s after logon, non-elevated)
// ============================================================================
static const wchar_t* const RUN_KEY      = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* const APPROVED_KEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

// quoted: paths with spaces are safe
static std::wstring RunKeyValue()
{
    return L"\"" + ExePath() + L"\"";
}

static void RegisterHkcu()
{
    HKEY key = nullptr;
    LONG rc = RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &key);
    if (rc != ERROR_SUCCESS) {
        LogError(L"HKCU Run registration failed (open error %ld)", rc);
        return;
    }
    std::wstring v = RunKeyValue();
    rc = RegSetValueExW(key, APP_NAME, 0, REG_SZ, (const BYTE*)v.c_str(),
                        (DWORD)((v.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    if (rc == ERROR_SUCCESS) LogInfo(L"HKCU Run entry set: %ls", v.c_str());
    else                     LogError(L"HKCU Run registration failed (set error %ld)", rc);
}

// Windows lets you disable a Run entry (Settings > Apps > Startup). Just report it.
static void CheckStartupApproved()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, APPROVED_KEY, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return;
    BYTE data[64];
    DWORD size = sizeof(data), type = 0;
    LONG rc = RegQueryValueExW(key, APP_NAME, nullptr, &type, data, &size);
    RegCloseKey(key);
    if (rc == ERROR_SUCCESS && size > 0 && (data[0] & 1))
        LogWarn(L"Windows shows the startup entry as DISABLED (Settings > Apps > Startup) - turn it back on.");
}

static std::wstring BuildTaskXml(const std::wstring& prog, const std::wstring& workdir,
                                 const std::wstring& user, const std::wstring& marker)
{
    std::wstring userXml = user.empty() ? L"" : L"<UserId>" + XmlEscape(user) + L"</UserId>";
    std::wstring x;
    x += L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\n";
    x += L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\n";
    x += L"  <RegistrationInfo>\n    <Description>" + XmlEscape(marker) + L"</Description>\n  </RegistrationInfo>\n";
    x += L"  <Triggers>\n    <LogonTrigger>\n      <Enabled>true</Enabled>\n      " + userXml +
         L"\n      <Delay>PT15S</Delay>\n    </LogonTrigger>\n  </Triggers>\n";
    x += L"  <Principals>\n    <Principal id=\"Author\">\n      " + userXml +
         L"\n      <LogonType>InteractiveToken</LogonType>\n      <RunLevel>LeastPrivilege</RunLevel>\n"
         L"    </Principal>\n  </Principals>\n";
    x += L"  <Settings>\n"
         L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\n"
         L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\n"
         L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\n"
         L"    <StartWhenAvailable>true</StartWhenAvailable>\n"
         L"    <Enabled>true</Enabled>\n"
         L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\n"
         L"    <RestartOnFailure>\n      <Interval>PT1M</Interval>\n      <Count>99</Count>\n    </RestartOnFailure>\n"
         L"  </Settings>\n";
    x += L"  <Actions Context=\"Author\">\n    <Exec>\n      <Command>" + XmlEscape(prog) +
         L"</Command>\n      <WorkingDirectory>" + XmlEscape(workdir) +
         L"</WorkingDirectory>\n    </Exec>\n  </Actions>\n</Task>";
    return x;
}

// true if the scheduled task already exists with our current definition
static bool TaskMatches(const std::wstring& marker)
{
    ProcResult r = RunProcess(std::wstring(L"schtasks /Query /TN ") + APP_NAME + L" /XML");
    if (!r.started || r.exitCode != 0) return false;
    return DecodeOutput(r.out).find(XmlEscape(marker)) != std::wstring::npos;
}

static void RegisterTaskScheduler()
{
    std::wstring prog    = ExePath();
    std::wstring workdir = DirName(prog);
    std::wstring domain  = GetEnv(L"USERDOMAIN");
    std::wstring name    = GetEnv(L"USERNAME");
    std::wstring user    = (!domain.empty() && !name.empty()) ? domain + L"\\" + name : name;
    std::wstring marker  = std::wstring(APP_NAME) + L" " + TASK_VERSION + L" | " + prog;

    if (TaskMatches(marker)) {
        LogInfo(L"Scheduled task already up to date");
        return;
    }

    std::wstring tmp = GetEnv(L"TEMP");
    if (tmp.empty()) tmp = g_logDir;
    std::wstring xmlPath = tmp + L"\\batterybar_task.xml";

    std::wstring xml = BuildTaskXml(prog, workdir, user, marker);
    HANDLE h = CreateFileW(xmlPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        LogError(L"Task Scheduler registration failed: cannot write %ls (error %lu)",
                 xmlPath.c_str(), (unsigned long)GetLastError());
        return;
    }
    WORD bom = 0xFEFF;                                   // UTF-16 LE with BOM, as schtasks expects
    DWORD w = 0;
    WriteFile(h, &bom, sizeof(bom), &w, nullptr);
    WriteFile(h, xml.data(), (DWORD)(xml.size() * sizeof(wchar_t)), &w, nullptr);
    CloseHandle(h);

    ProcResult r = RunProcess(std::wstring(L"schtasks /Create /TN ") + APP_NAME +
                              L" /XML \"" + xmlPath + L"\" /F");
    DeleteFileW(xmlPath.c_str());

    if (r.started && r.exitCode == 0)
        LogInfo(L"Scheduled task created/updated");
    else
        LogError(L"schtasks /Create failed (code %lu): %ls", (unsigned long)r.exitCode,
                 Trim(DecodeOutput(r.out)).c_str());
}

static void RegisterAll()
{
    CheckStartupApproved();
    RegisterHkcu();
    RegisterTaskScheduler();
}

static DWORD WINAPI RegisterThreadProc(LPVOID)
{
    try { RegisterAll(); }
    catch (...) { LogError(L"register_all failed (exception)"); }
    return 0;
}

// only used by "Remove from startup & exit"
static void UnregisterAll()
{
    struct Hive { HKEY h; const wchar_t* label; };
    Hive hives[2] = { { HKEY_CURRENT_USER, L"HKCU" }, { HKEY_LOCAL_MACHINE, L"HKLM" } };
    for (int i = 0; i < 2; ++i) {
        HKEY key = nullptr;
        LONG rc = RegOpenKeyExW(hives[i].h, RUN_KEY, 0, KEY_SET_VALUE, &key);
        if (rc == ERROR_FILE_NOT_FOUND) continue;
        if (rc != ERROR_SUCCESS) {
            LogWarn(L"Could not remove %ls Run entry (may need admin)", hives[i].label);
            continue;
        }
        rc = RegDeleteValueW(key, APP_NAME);
        RegCloseKey(key);
        if (rc == ERROR_SUCCESS)             LogInfo(L"%ls Run entry removed", hives[i].label);
        else if (rc != ERROR_FILE_NOT_FOUND) LogWarn(L"Could not remove %ls Run entry (may need admin)", hives[i].label);
    }
    ProcResult r = RunProcess(std::wstring(L"schtasks /Delete /TN ") + APP_NAME + L" /F");
    if (r.started && r.exitCode == 0) LogInfo(L"Scheduled task removed");
    else LogWarn(L"Could not remove scheduled task (code %lu)", (unsigned long)r.exitCode);
}

// ============================================================================
//  STATE
// ============================================================================
enum {
    ID_WAIT = 1, ID_MAINTAIN = 2, ID_BATTERY = 3, ID_RENDER = 4, ID_QUICK = 5,
    IDM_COLORS = 101, IDM_EXIT = 102, IDM_REMOVE = 103
};

static const int  TASKBAR_WAIT_SECONDS = 120;   // how long to wait for the taskbar at login before showing anyway
static const UINT MAINTAIN_MS          = 300;   // how often we re-raise / re-position the bar

// design size in "base units" (100% DPI)
static const int   BASE_W   = 290;
static const int   BASE_H   = 44;
static const float INNER_W  = 184.0f;           // width of the fill area

static HWND   g_hwnd   = nullptr;
static double g_scale  = 1.0;
static int    g_barW   = BASE_W;
static int    g_barH   = BASE_H;
static UINT   g_msgTaskbarCreated = 0;

static int  g_percent = 100;
static bool g_plugged = false;

static double g_anim = 0.0;       // animated fill width (base units)
static int    g_animDir = 1;
static double g_displayW = 0.0;
static UINT   g_renderInterval = 1000;

static bool g_shown   = false;
static int  g_waited  = 0;
static bool g_hasLast = false;
static int  g_lastX = 0, g_lastY = 0;

// theme colours (COLORREF = 0x00BBGGRR)
static COLORREF g_colCharging = RGB(60, 230, 90);
static COLORREF g_colNormal   = RGB(60, 230, 90);
static COLORREF g_colLow      = RGB(255, 51, 51);

static int S(double v) { return (int)std::lround(v * g_scale); }

// ============================================================================
//  COLOUR SETTINGS (saved in HKCU\Software\BatteryBar)
// ============================================================================
static const wchar_t* const SETTINGS_KEY = L"Software\\BatteryBar";

static void LoadColors()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, SETTINGS_KEY, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return;
    struct Item { const wchar_t* name; COLORREF* dst; };
    Item items[3] = { { L"ColorCharging", &g_colCharging }, { L"ColorNormal", &g_colNormal }, { L"ColorLow", &g_colLow } };
    for (int i = 0; i < 3; ++i) {
        DWORD v = 0, size = sizeof(v), type = 0;
        if (RegQueryValueExW(key, items[i].name, nullptr, &type, (BYTE*)&v, &size) == ERROR_SUCCESS && type == REG_DWORD)
            *items[i].dst = (COLORREF)(v & 0x00FFFFFF);
    }
    RegCloseKey(key);
}

static void SaveColors()
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, SETTINGS_KEY, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        LogWarn(L"Could not save colours");
        return;
    }
    struct Item { const wchar_t* name; COLORREF v; };
    Item items[3] = { { L"ColorCharging", g_colCharging }, { L"ColorNormal", g_colNormal }, { L"ColorLow", g_colLow } };
    for (int i = 0; i < 3; ++i) {
        DWORD v = (DWORD)items[i].v;
        RegSetValueExW(key, items[i].name, 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
    }
    RegCloseKey(key);
}

// colour slot that is currently shown (and edited by the colour picker)
static COLORREF* ActiveColorSlot()
{
    if (g_percent <= 20) return &g_colLow;
    if (g_plugged)       return &g_colCharging;
    return &g_colNormal;
}

static void PickColor()
{
    static bool busy = false;
    static COLORREF custom[16] = { 0 };
    if (busy) return;
    busy = true;
    COLORREF* slot = ActiveColorSlot();
    CHOOSECOLORW cc;
    ZeroMemory(&cc, sizeof(cc));
    cc.lStructSize  = sizeof(cc);
    cc.hwndOwner    = g_hwnd;
    cc.rgbResult    = *slot;
    cc.lpCustColors = custom;
    cc.Flags        = CC_FULLOPEN | CC_RGBINIT;
    if (ChooseColorW(&cc)) {
        *slot = cc.rgbResult;
        SaveColors();
        InvalidateRect(g_hwnd, nullptr, FALSE);
    }
    busy = false;
}

// ============================================================================
//  WINDOW PLACEMENT  (taskbar-aware, keeps the bar on top)
// ============================================================================
static HWND FindTaskbar()
{
    return FindWindowW(L"Shell_TrayWnd", nullptr);
}

// left edge of the taskbar, vertically centred in it (falls back to old formula)
static POINT TargetPosition()
{
    HWND tb = FindTaskbar();
    if (tb) {
        RECT r;
        if (GetWindowRect(tb, &r)) {
            int w = r.right - r.left, h = r.bottom - r.top;
            if (w > h && h >= g_barH && r.top > 0) {
                POINT p = { r.left + S(10), r.top + (h - g_barH) / 2 };
                return p;
            }
        } else {
            LogThrottled(L"pos", L"taskbar position lookup failed (error %lu)", (unsigned long)GetLastError());
        }
    }
    POINT p = { S(10), GetSystemMetrics(SM_CYSCREEN) - S(48) };
    return p;
}

// real SetWindowPos call: lifts the bar back above a re-created taskbar
static void RaiseTopmost()
{
    SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

// Switching apps makes Windows lift the taskbar above our topmost bar for a moment.
// React to the foreground change at once instead of waiting for the next timer tick.
static HWINEVENTHOOK g_hook = nullptr;

static void CALLBACK ForegroundEventProc(HWINEVENTHOOK, DWORD, HWND, LONG, LONG, DWORD, DWORD)
{
    if (!g_shown || !g_hwnd) return;
    RaiseTopmost();
    SetTimer(g_hwnd, ID_QUICK, 100, nullptr);       // second raise after the taskbar has settled
}

// re-place the bar if the taskbar moved / was re-created, keep it on top
static void Maintain()
{
    POINT p = TargetPosition();
    if (!g_hasLast || p.x != g_lastX || p.y != g_lastY) {
        SetWindowPos(g_hwnd, HWND_TOPMOST, p.x, p.y, g_barW, g_barH, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        g_lastX = p.x;
        g_lastY = p.y;
        g_hasLast = true;
        LogInfo(L"Bar placed at %d,%d size %dx%d", p.x, p.y, g_barW, g_barH);
    } else {
        RaiseTopmost();
    }
}

static void TryShow()
{
    HWND tb = FindTaskbar();
    if (tb || g_waited >= TASKBAR_WAIT_SECONDS) {
        KillTimer(g_hwnd, ID_WAIT);
        LogInfo(L"Showing bar (waited %ds for taskbar, taskbar found=%ls, uptime=%lus)",
                g_waited, tb ? L"True" : L"False", UptimeSeconds());
        g_shown = true;
        Maintain();
        SetTimer(g_hwnd, ID_MAINTAIN, MAINTAIN_MS, nullptr);
    }
}

// ============================================================================
//  EXIT
// ============================================================================
// close the bar for this session; autostart stays, so it is back next login
static void ExitApp()
{
    LogInfo(L"Exit chosen from menu (autostart kept)");
    DestroyWindow(g_hwnd);
}

static void RemoveStartupAndExit()
{
    LogInfo(L"'Remove from startup & exit' chosen");
    UnregisterAll();
    DestroyWindow(g_hwnd);
}

// ============================================================================
//  BATTERY LOGIC
// ============================================================================
static void CheckHardware()
{
    SYSTEM_POWER_STATUS s;
    if (!GetSystemPowerStatus(&s)) {
        LogThrottled(L"battery", L"battery read failed (error %lu)", (unsigned long)GetLastError());
        return;
    }
    bool hasBattery = !(s.BatteryFlag & 128) && s.BatteryFlag != 255 && s.BatteryLifePercent <= 100;
    if (hasBattery) {
        g_percent = s.BatteryLifePercent;
        g_plugged = (s.ACLineStatus == 1);
    }
}

static void RenderTick()
{
    double maxW = std::max(1.0, (g_percent / 100.0) * (double)INNER_W);
    if (g_plugged) {
        double step = 1.8 * (double)INNER_W / 96.0;     // same sweep timing as the old 96 px bar
        if (g_animDir == 1) {
            g_anim += step;
            if (g_anim >= maxW) { g_anim = maxW; g_animDir = -1; }
        } else {
            g_anim -= step;
            if (g_anim <= 0) { g_anim = 0; g_animDir = 1; }
        }
        g_displayW = g_anim;
    } else {
        g_displayW = maxW;
        g_anim = maxW;
    }
    InvalidateRect(g_hwnd, nullptr, FALSE);

    UINT want = g_plugged ? 40 : 1000;
    if (want != g_renderInterval) {
        g_renderInterval = want;
        SetTimer(g_hwnd, ID_RENDER, want, nullptr);
    }
}

// ============================================================================
//  DRAWING  (neon battery, GDI+, drawn in base units and scaled)
// ============================================================================
static Gdiplus::Color ToColor(COLORREF c, BYTE alpha = 255)
{
    return Gdiplus::Color(alpha, GetRValue(c), GetGValue(c), GetBValue(c));
}

static COLORREF Lighten(COLORREF c, double f)
{
    int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
    r += (int)((255 - r) * f);
    g += (int)((255 - g) * f);
    b += (int)((255 - b) * f);
    return RGB(r, g, b);
}

static void RoundRectPath(Gdiplus::GraphicsPath& p, float x, float y, float w, float h, float r)
{
    float d = r * 2.0f;
    if (d > w) d = w;
    if (d > h) d = h;
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}

static void DrawChargerIcon(Gdiplus::Graphics& g, COLORREF color)
{
    using namespace Gdiplus;
    GraphicsState st = g.Save();
    g.TranslateTransform(0.0f, -2.0f);

    SolidBrush body(ToColor(color));
    SolidBrush black(Color(255, 0, 0, 0));

    GraphicsPath bodyPath;
    RoundRectPath(bodyPath, 257.0f, 8.0f, 14.0f, 20.0f, 3.0f);
    g.FillPath(&body, &bodyPath);
    g.FillRectangle(&body, 255.0f, 28.0f, 18.0f, 3.0f);

    PointF bolt[6] = {
        PointF(265.0f, 10.5f), PointF(259.5f, 19.0f), PointF(263.0f, 19.0f),
        PointF(261.5f, 25.5f), PointF(268.0f, 16.0f), PointF(264.5f, 16.0f)
    };
    g.FillPolygon(&black, bolt, 6);

    Pen cable(ToColor(color), 2.0f);
    cable.SetStartCap(LineCapRound);
    cable.SetEndCap(LineCapRound);
    g.DrawBezier(&cable, 271.0f, 23.5f, 279.0f, 25.0f, 279.0f, 20.0f, 277.5f, 15.0f);

    g.FillRectangle(&body, 275.0f, 11.0f, 5.0f, 5.0f);
    Pen prong(ToColor(color), 1.5f);
    g.DrawLine(&prong, 276.2f, 7.5f, 276.2f, 11.0f);
    g.DrawLine(&prong, 278.8f, 7.5f, 278.8f, 11.0f);

    g.Restore(st);
}

static void DrawBar(Gdiplus::Graphics& g)
{
    using namespace Gdiplus;

    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit);
    g.Clear(Color(255, 0, 0, 0));
    g.ScaleTransform((REAL)g_scale, (REAL)g_scale);

    const bool plugged = g_plugged;
    const COLORREF fill = *ActiveColorSlot();
    const COLORREF glow = plugged ? g_colCharging : fill;

    // --- outline with neon glow -------------------------------------------
    const float bx = 52.0f, by = 7.0f, bw = 190.0f, bh = 18.0f;
    GraphicsPath outline;
    RoundRectPath(outline, bx, by, bw, bh, 5.0f);
    for (int i = 6; i >= 1; --i) {
        Pen gp(ToColor(glow, 16), 2.0f + i * 1.6f);
        gp.SetLineJoin(LineJoinRound);
        g.DrawPath(&gp, &outline);
    }
    Pen white(Color(255, 255, 255, 255), 2.0f);
    white.SetLineJoin(LineJoinRound);
    g.DrawPath(&white, &outline);

    // battery tip
    SolidBrush whiteBrush(Color(255, 255, 255, 255));
    g.FillRectangle(&whiteBrush, bx + bw + 1.0f, by + 4.0f, 4.0f, 10.0f);

    // --- fill ----------------------------------------------------------------
    float fw = (float)std::min<double>(g_displayW, (double)INNER_W);
    if (fw >= 1.0f) {
        const float fx = bx + 3.0f, fy = by + 3.0f, fh = bh - 6.0f;
        GraphicsPath fillPath;
        RoundRectPath(fillPath, fx, fy, fw, fh, 2.0f);
        LinearGradientBrush grad(PointF(0.0f, fy), PointF(0.0f, fy + fh),
                                 ToColor(Lighten(fill, 0.35)), ToColor(fill));
        g.FillPath(&grad, &fillPath);
    }

    // --- text -----------------------------------------------------------------
    FontFamily segoe(L"Segoe UI");
    const FontFamily* fam = segoe.IsAvailable() ? &segoe : FontFamily::GenericSansSerif();
    Font bigFont(fam, 13.0f, FontStyleBold, UnitPixel);
    Font smallFont(fam, 10.5f, FontStyleRegular, UnitPixel);

    StringFormat right;
    right.SetAlignment(StringAlignmentFar);
    right.SetLineAlignment(StringAlignmentCenter);
    right.SetFormatFlags(StringFormatFlagsNoWrap);

    StringFormat center;
    center.SetAlignment(StringAlignmentCenter);
    center.SetLineAlignment(StringAlignmentCenter);
    center.SetFormatFlags(StringFormatFlagsNoWrap);

    wchar_t pct[16];
    _snwprintf(pct, 15, L"%d%%", g_percent);
    pct[15] = 0;
    g.DrawString(pct, -1, &bigFont, RectF(0.0f, by, 49.0f, bh), &right, &whiteBrush);

    const wchar_t* label = plugged ? L"charging" : (g_percent <= 20 ? L"low battery" : L"on battery");
    g.DrawString(label, -1, &smallFont, RectF(bx + bw * 0.7f - 60.0f, by + bh + 1.0f, 120.0f, 16.0f),
                 &center, &whiteBrush);

    // --- charger icon (only while plugged in) -------------------------------
    if (plugged) DrawChargerIcon(g, fill);
}

static void Paint(HDC hdc)
{
    Gdiplus::Bitmap bmp(g_barW, g_barH, PixelFormat32bppPARGB);
    {
        Gdiplus::Graphics g(&bmp);
        DrawBar(g);
    }
    Gdiplus::Graphics gw(hdc);
    gw.DrawImage(&bmp, 0, 0, g_barW, g_barH);
}

// ============================================================================
//  WINDOW PROCEDURE
// ============================================================================
static void ShowRightClickMenu()
{
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_COLORS, L"Change Colors");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit Battery Bar");
    AppendMenuW(m, MF_STRING, IDM_REMOVE, L"Remove from startup & exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    int cmd = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g_hwnd, nullptr);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);

    if (cmd == IDM_COLORS)      PickColor();
    else if (cmd == IDM_EXIT)   ExitApp();
    else if (cmd == IDM_REMOVE) RemoveStartupAndExit();
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (!g_hwnd) g_hwnd = hwnd;

    // explorer.exe restarted: taskbar was re-created, re-place the bar at once
    if (g_msgTaskbarCreated && msg == g_msgTaskbarCreated) {
        LogInfo(L"TaskbarCreated received (explorer restarted)");
        g_hasLast = false;
        if (g_shown) Maintain();
        return 0;
    }

    try {
        switch (msg) {
        case WM_TIMER:
            switch (wp) {
            case ID_WAIT:     ++g_waited; TryShow(); break;
            case ID_MAINTAIN: Maintain(); break;
            case ID_BATTERY:  CheckHardware(); break;
            case ID_RENDER:   RenderTick(); break;
            case ID_QUICK:    KillTimer(hwnd, ID_QUICK); if (g_shown) RaiseTopmost(); break;
            }
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            Paint(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;

        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;               // clicking the bar never steals focus

        case WM_LBUTTONDOWN:
            PickColor();
            return 0;

        case WM_RBUTTONUP:
            ShowRightClickMenu();
            return 0;

        case WM_DISPLAYCHANGE:
            g_hasLast = false;
            if (g_shown) Maintain();
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, ID_WAIT);
            KillTimer(hwnd, ID_MAINTAIN);
            KillTimer(hwnd, ID_BATTERY);
            KillTimer(hwnd, ID_RENDER);
            KillTimer(hwnd, ID_QUICK);
            PostQuitMessage(0);
            return 0;
        }
    } catch (...) {
        LogThrottled(L"wndproc", L"exception in window procedure (msg 0x%04X)", (unsigned)msg);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ============================================================================
//  START
// ============================================================================
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int)
{
    InitLogging();
    InstallCrashHandlers();

    if (!EnsureSingleInstance()) {
        LogInfo(L"Another instance is already running - this one exits quietly");
        return 0;
    }

    LogInfo(L"Starting. exe=%ls native=True uptime=%lus", ExePath().c_str(), UptimeSeconds());
    {
        SYSTEM_POWER_STATUS s;
        if (GetSystemPowerStatus(&s) && (s.BatteryFlag & 128))
            LogWarn(L"No battery reported on this machine");
    }

    // DPI awareness (so the bar is sharp and sized right on scaled displays)
    typedef BOOL (WINAPI *SetDpiAwareFn)(void);
    SetDpiAwareFn setDpiAware = (SetDpiAwareFn)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDPIAware");
    if (setDpiAware) setDpiAware();
    HDC sdc = GetDC(nullptr);
    int dpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSX) : 96;
    if (sdc) ReleaseDC(nullptr, sdc);
    g_scale = (dpi > 0 ? dpi : 96) / 96.0;
    g_barW = S(BASE_W);
    g_barH = S(BASE_H);

    Gdiplus::GdiplusStartupInput gsi;
    ULONG_PTR gdiToken = 0;
    Gdiplus::Status gs = Gdiplus::GdiplusStartup(&gdiToken, &gsi, nullptr);
    for (int i = 0; gs != Gdiplus::Ok && i < 30; ++i) {     // early logon: graphics stack may not be ready
        LogWarn(L"GdiplusStartup failed (status %d), retry %d", (int)gs, i + 1);
        Sleep(1000);
        gs = Gdiplus::GdiplusStartup(&gdiToken, &gsi, nullptr);
    }
    if (gs != Gdiplus::Ok) {
        LogError(L"GdiplusStartup failed");
        return 1;
    }
    LogInfo(L"GDI+ ready");

    LoadColors();

    WNDCLASSW wc;
    ZeroMemory(&wc, sizeof(wc));
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInst;
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = WND_CLASS;
    if (!RegisterClassW(&wc)) {
        LogError(L"RegisterClass failed (error %lu)", (unsigned long)GetLastError());
        Gdiplus::GdiplusShutdown(gdiToken);
        return 1;
    }

    g_msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    POINT p0 = TargetPosition();
    HWND hwnd = nullptr;
    for (int i = 0; !hwnd && i < 30; ++i) {
        hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"BatteryBar",
                               WS_POPUP,                          // not visible yet: waits for the taskbar
                               p0.x, p0.y, g_barW, g_barH, nullptr, nullptr, hInst, nullptr);
        if (!hwnd) {
            LogWarn(L"CreateWindow failed (error %lu), retry %d", (unsigned long)GetLastError(), i + 1);
            Sleep(1000);
        }
    }
    if (!hwnd) {
        LogError(L"CreateWindow failed (error %lu)", (unsigned long)GetLastError());
        Gdiplus::GdiplusShutdown(gdiToken);
        return 1;
    }
    g_hwnd = hwnd;
    LogInfo(L"Window created");

    // autostart registration runs in the background so it never delays the bar
    HANDLE th = CreateThread(nullptr, 0, RegisterThreadProc, nullptr, 0, nullptr);
    if (th) CloseHandle(th);

    CheckHardware();
    SetTimer(hwnd, ID_BATTERY, 4000, nullptr);
    RenderTick();
    SetTimer(hwnd, ID_RENDER, g_renderInterval, nullptr);

    TryShow();
    if (!g_shown) SetTimer(hwnd, ID_WAIT, 1000, nullptr);

    g_hook = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr,
                             ForegroundEventProc, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (!g_hook) LogWarn(L"SetWinEventHook failed (error %lu), using timer only", (unsigned long)GetLastError());

    LogInfo(L"Message loop started");
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }

    if (g_hook) UnhookWinEvent(g_hook);
    LogInfo(L"Main loop ended");
    Gdiplus::GdiplusShutdown(gdiToken);
    return 0;
}
