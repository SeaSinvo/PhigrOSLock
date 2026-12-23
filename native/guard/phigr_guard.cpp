// phigr_guard.cpp — 开机常驻黑幕守卫（方案 1）
// 模式 1（无参数）：由计划任务在开机时以 SYSTEM 身份（session 0）启动，等待 session 1 的 winlogon.exe，
//   复制其 SYSTEM 令牌，把自己以 --guard 参数重新拉起在 WinSta0\Winlogon 桌面上（session 1）。
// 模式 2（--guard）：运行在 Winlogon 桌面上，常驻监视当前输入桌面：
//   - 输入桌面变成 Winlogon 且还没有宿主窗口（PhigrOSCefHostWnd）可见时：显示全屏置顶纯黑窗口（不抢焦点）；
//     每 20ms 重新置顶，确保盖住随后加载的 LogonUI 原生登录界面（解决 LogonUI 启动前 ~0.85s 露原生）。
//   - 我们的 CEF 宿主窗口可见后：隐藏黑幕并置 released，本次锁屏不再重现（用户点 Back→BYENATIVE 走原生也不会被挡）。
//   - 输入桌面离开 Winlogon（登录/解锁）后：released 复位；下次回到 Winlogon（Win+L/注销）立即再次盖黑。
#include <windows.h>
#include <wtsapi32.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <string>
#include "../common/phigr_config.h"

static const wchar_t* kLogPath = L"C:\\ProgramData\\PhigrOSCP\\guard.log";
static const wchar_t* kCoverClass = L"PhigrOSGuardWnd";
static const wchar_t* kHostClass = L"PhigrOSCefHostWnd";

static void LogGuard(const wchar_t* fmt, ...)
{
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t line[1024];
    int n = _snwprintf(line, 1023, L"[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap; va_start(ap, fmt);
    _vsnwprintf(line + n, 1023 - n, fmt, ap);
    va_end(ap);
    wcscat_s(line, L"\r\n");
    FILE* f = nullptr;
    if (_wfopen_s(&f, kLogPath, L"a, ccs=UTF-8") == 0 && f) { fputws(line, f); fclose(f); }
}

// ------------------------------- guard 模式 ---------------------------------
// v36c：守卫只在两种情况下盖黑幕：
//   1) 开机阶段（本次开机后尚未首次离开 Winlogon）：始终遮挡，盖住 LogonUI 加载 CP 前的原生登录页空档；
//   2) 开机后每次解锁/锁屏：仅当 CP 在真正展示自定义解锁界面时置位的命名事件 Local\PhigrOS_UnlockCover 存在且置位，
//      且宿主窗口还不可见时才盖。Ctrl+Alt+Del 安全选项、UAC 提权桌面（consent.exe）没有该事件，不会被干扰。
// 两种情况都带 120s 超时兜底：宿主始终不出画面时自动撤掉黑幕，露出原生界面，避免永久黑屏进不去。
static HWND g_wnd = nullptr;
static bool g_inLock = false;
static bool g_lockArmed = false;   // 收到 WTS_SESSION_LOCK / LOGOFF 后置位：下一次解锁/登录界面立即遮挡（不等 CP 事件，消除 Win+L 漏帧）
static bool g_sessionHostSeen = false;   // 本次锁屏/登录会话里自定义宿主已经显示过：之后宿主再消失（ESC/Alt+F4/被杀/退出）绝不再盖黑幕
static const wchar_t* kUnlockEvtName = L"Local\\PhigrOS_UnlockCover";
static std::wstring GuardConfigPath()
{
    wchar_t p[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    std::wstring s = p;
    size_t a = s.find_last_of(L"\\/");
    if (a == std::wstring::npos) return L"config.ini";
    s = s.substr(0, a);                 // <root>\cef
    size_t b = s.find_last_of(L"\\/");
    if (b == std::wstring::npos) return s + L"\\config.ini";
    return s.substr(0, b) + L"\\config.ini";   // <root>\config.ini（与 install.bat 同目录）
}
static PhigrConfig LoadGuardConfig()
{
    std::wstring cp = GuardConfigPath();
    return PhigrConfig::Load(cp.c_str());
}

static const wchar_t* kBootDoneFlag = L"C:\\ProgramData\\PhigrOSCP\\boot_guard.done";
static PhigrConfig g_cfg = LoadGuardConfig();   // 每次锁屏/注销事件及启动时重读

static void ReloadGuardCfg(const wchar_t* why)
{
    g_cfg = LoadGuardConfig();
    LogGuard(L"guard: config reload (%s) ui=%d cover=%d timeout=%dms", why, (int)g_cfg.uiEnabled, (int)g_cfg.coverEnabled, g_cfg.coverTimeoutMs);
}

static void MarkBootDone(bool* bootDone, const wchar_t* why)
{
    if (*bootDone) return;
    *bootDone = true;
    FILE* f = nullptr;
    if (_wfopen_s(&f, kBootDoneFlag, L"w") == 0 && f) fclose(f);
    LogGuard(L"guard: boot phase finished (%s)", why);
}

static bool InputIsWinlogon()
{
    HDESK h = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!h) return false;
    wchar_t name[128] = {};
    DWORD need = 0;
    BOOL ok = GetUserObjectInformationW(h, UOI_NAME, name, sizeof(name), &need);
    CloseDesktop(h);
    return ok && _wcsicmp(name, L"Winlogon") == 0;
}

// 每次临时打开事件句柄：事件对象由 LogonUI 里的 CP 创建/持有，LogonUI 退出或崩溃后对象自动销毁，不会残留“永远置位”
static bool UnlockEventSet()
{
    HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, kUnlockEvtName);
    if (!h) return false;
    bool set = WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
    CloseHandle(h);
    return set;
}

// UAC 提权确认界面（consent.exe）同样跑在 Winlogon 安全桌面：识别到前景窗口属于它就不遮挡
static bool ForegroundIsConsent()
{
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (!pid) return false;
    HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hp) return false;
    wchar_t path[MAX_PATH] = {};
    DWORD len = MAX_PATH;
    bool isConsent = false;
    if (QueryFullProcessImageNameW(hp, 0, path, &len))
    {
        const wchar_t* base = wcsrchr(path, L'\\');
        base = base ? base + 1 : path;
        isConsent = _wcsicmp(base, L"consent.exe") == 0;
    }
    CloseHandle(hp);
    return isConsent;
}

static LRESULT CALLBACK GuardWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_WTSSESSION_CHANGE)
    {
        // 只对“会话锁定 / 注销回登录界面”预置遮挡；Ctrl+Alt+Del 安全选项、UAC 不产生这些会话事件，不会被干扰
        if (w == WTS_SESSION_LOCK)
        {
            ReloadGuardCfg(L"lock");
            g_lockArmed = true;
            g_sessionHostSeen = false;
            LogGuard(L"guard: session LOCK -> arm unlock cover");
        }
        else if (w == WTS_SESSION_LOGOFF)
        {
            ReloadGuardCfg(L"logoff");
            g_lockArmed = true;
            g_sessionHostSeen = false;
            LogGuard(L"guard: session LOGOFF -> arm login cover");
        }
        else if (w == WTS_SESSION_UNLOCK)
        {
            g_lockArmed = false;
            LogGuard(L"guard: session UNLOCK -> disarm");
        }
        else if (w == WTS_SESSION_LOGON)
        {
            g_lockArmed = false;
            LogGuard(L"guard: session LOGON -> disarm");
        }
        return 0;
    }
    if (m == WM_PAINT)
    {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static int GuardMain()
{
    LogGuard(L"guard: start (session=%lu tid=%lu)", (unsigned long)WTSGetActiveConsoleSessionId(), GetCurrentThreadId());
    ReloadGuardCfg(L"start");
    WNDCLASSW wc = {};
    wc.lpfnWndProc = GuardWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = kCoverClass;
    RegisterClassW(&wc);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    g_wnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kCoverClass, L"PhigrOS Guard",
                            WS_POPUP, 0, 0, sw, sh, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_wnd) { LogGuard(L"guard: CreateWindow failed err=%lu", GetLastError()); return 1; }
    LogGuard(L"guard: window created %dx%d", sw, sh);
    if (!WTSRegisterSessionNotification(g_wnd, NOTIFY_FOR_THIS_SESSION))
        LogGuard(L"guard: WTSRegisterSessionNotification failed err=%lu", GetLastError());
    else
        LogGuard(L"guard: WTSRegisterSessionNotification ok");
    MSG msg;
    ULONGLONG lastTopmost = 0;
    ULONGLONG coverStart = 0;
    bool bootDone = (GetFileAttributesW(kBootDoneFlag) != INVALID_FILE_ATTRIBUTES);  // 开机阶段跨 guard 重启保持：首次登录后写标记文件，reboot 时 launcher 删除
    bool seenWinlogon = false;
    bool timedOut = false;     // 本次遮挡是否已超过 120s 超时
    bool coverShowing = false;
    for (;;)
    {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        ULONGLONG now = GetTickCount64();
        bool inLock = InputIsWinlogon();
        if (inLock != g_inLock)
        {
            g_inLock = inLock;
            LogGuard(L"guard: input desktop -> %s", inLock ? L"Winlogon" : L"other");
        }
        if (inLock) seenWinlogon = true;
        if (!inLock && !bootDone)
        {
            MarkBootDone(&bootDone, seenWinlogon ? L"left Winlogon" : L"started outside Winlogon (post-boot)");
        }
        HWND host = FindWindowW(kHostClass, nullptr);
        bool hostVisible = host && IsWindowVisible(host);
        if (hostVisible && !bootDone)
        {
            // 首次登录界面的自定义宿主已经出来：开机阶段结束（之后点 Back→BYENATIVE 回原生不再重新遮挡）
            MarkBootDone(&bootDone, L"host visible");
        }
        if (hostVisible && !g_sessionHostSeen)
        {
            g_sessionHostSeen = true;
            LogGuard(L"guard: host visible -> session cover permanently released (until next lock)");
        }
        if (hostVisible && g_lockArmed)
        {
            // 本锁定会话的自定义界面已经出来过：解除预置（之后点 Back→BYENATIVE 回原生时不再重新遮挡）
            g_lockArmed = false;
            LogGuard(L"guard: host visible -> disarm lock cover");
        }
        bool evtSet = UnlockEventSet();
        bool consent = inLock && ForegroundIsConsent();
        bool allow = g_cfg.uiEnabled && g_cfg.coverEnabled && PhigrConfig::AllowedIsAll(g_cfg) && inLock && !hostVisible && !consent && !g_sessionHostSeen && (!bootDone || evtSet || g_lockArmed);
        if (!allow)
        {
            if (coverShowing)
            {
                ShowWindow(g_wnd, SW_HIDE);
                coverShowing = false;
                LogGuard(L"guard: cover hidden (inLock=%d bootDone=%d evt=%d armed=%d host=%d consent=%d)",
                         (int)inLock, (int)bootDone, (int)evtSet, (int)g_lockArmed, (int)hostVisible, (int)consent);
            }
            coverStart = 0;
            timedOut = false;
        }
        else
        {
            if (coverStart == 0)
            {
                coverStart = now;
                if (bootDone) LogGuard(L"guard: unlock cover armed (evt=%d armed=%d, host not ready)", (int)evtSet, (int)g_lockArmed);
            }
            if (!timedOut && now - coverStart > (ULONGLONG)g_cfg.coverTimeoutMs)
            {
                timedOut = true;
                if (coverShowing) { ShowWindow(g_wnd, SW_HIDE); coverShowing = false; }
                LogGuard(L"guard: cover timeout %dms (host never appeared) -> reveal native UI", g_cfg.coverTimeoutMs);
            }
            if (!timedOut)
            {
                if (!coverShowing)
                {
                    ShowWindow(g_wnd, SW_SHOWNOACTIVATE);
                    UpdateWindow(g_wnd);
                    coverShowing = true;
                    LogGuard(L"guard: cover shown (boot=%d evt=%d armed=%d)", (int)!bootDone, (int)evtSet, (int)g_lockArmed);
                }
                if (now - lastTopmost >= 10)
                {
                    SetWindowPos(g_wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    lastTopmost = now;
                }
            }
        }
        Sleep(20);
    }
    return 0;
}
// ------------------------------ 启动器模式 ----------------------------------
static bool EnablePriv(const wchar_t* name)
{
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    LUID luid = {}; bool ok = false;
    if (LookupPrivilegeValueW(nullptr, name, &luid))
    {
        TOKEN_PRIVILEGES tp = {};
        tp.PrivilegeCount = 1; tp.Privileges[0].Luid = luid; tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(tok);
    return ok;
}

static DWORD FindWinlogonPid(DWORD* outSid)
{
    DWORD activeSid = WTSGetActiveConsoleSessionId();
    DWORD firstPid = 0, firstSid = 0, activePid = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe = {}; pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
    {
        do {
            if (_wcsicmp(pe.szExeFile, L"winlogon.exe") != 0) continue;
            DWORD sid = 0; if (!ProcessIdToSessionId(pe.th32ProcessID, &sid) || sid == 0) continue;
            if (!firstPid) { firstPid = pe.th32ProcessID; firstSid = sid; }
            if (sid == activeSid) { activePid = pe.th32ProcessID; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    if (activePid) { *outSid = activeSid; return activePid; }
    if (firstPid) { *outSid = firstSid; return firstPid; }
    return 0;
}

static int LauncherMain()
{
    LogGuard(L"launcher: start, waiting for winlogon...");
    DeleteFileW(kBootDoneFlag);   // 本次开机/本次服务启动：重新进入开机遮挡阶段
    EnablePriv(SE_DEBUG_NAME);
    EnablePriv(SE_ASSIGNPRIMARYTOKEN_NAME);
    EnablePriv(SE_INCREASE_QUOTA_NAME);
    EnablePriv(SE_TCB_NAME);
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    for (;;)
    {
        DWORD sid = 0;
        DWORD wlPid = FindWinlogonPid(&sid);
        if (wlPid)
        {
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, wlPid);
            HANDLE hTok = nullptr;
            if (hProc && OpenProcessToken(hProc, TOKEN_DUPLICATE | TOKEN_QUERY, &hTok))
            {
                HANDLE hDup = nullptr;
                if (DuplicateTokenEx(hTok, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &hDup))
                {
                    wchar_t cmd[MAX_PATH + 32];
                    _snwprintf(cmd, MAX_PATH + 31, L"\"%s\" --guard", exe);
                    STARTUPINFOW si = {}; si.cb = sizeof(si);
                    si.lpDesktop = (LPWSTR)L"WinSta0\\Winlogon";
                    PROCESS_INFORMATION pi = {};
                    if (CreateProcessAsUserW(hDup, exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
                    {
                        LogGuard(L"launcher: spawned guard pid=%lu in winlogon pid=%lu sid=%lu", pi.dwProcessId, wlPid, sid);
                        CloseHandle(pi.hThread);
                        WaitForSingleObject(pi.hProcess, INFINITE);
                        DWORD ec = 0; GetExitCodeProcess(pi.hProcess, &ec);
                        LogGuard(L"launcher: guard exited ec=%lu -> respawn", ec);
                        CloseHandle(pi.hProcess);
                    }
                    else
                    {
                        LogGuard(L"launcher: CreateProcessAsUser failed err=%lu (winlogon pid=%lu)", GetLastError(), wlPid);
                    }
                    CloseHandle(hDup);
                }
                else LogGuard(L"launcher: DuplicateTokenEx failed err=%lu", GetLastError());
                CloseHandle(hTok);
            }
            else LogGuard(L"launcher: open winlogon token failed err=%lu", GetLastError());
            if (hProc) CloseHandle(hProc);
        }
        Sleep(500);
    }
    return 0;
}

static SERVICE_STATUS_HANDLE g_ssh = nullptr;
static SERVICE_STATUS g_ss = {};

static void WINAPI SvcCtrlHandler(DWORD code)
{
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN)
    {
        g_ss.dwCurrentState = SERVICE_STOPPED;
        SetServiceStatus(g_ssh, &g_ss);
        ExitProcess(0);
    }
}

static void WINAPI SvcMain(DWORD, LPWSTR*)
{
    g_ssh = RegisterServiceCtrlHandlerW(L"PhigrOSGuard", SvcCtrlHandler);
    if (!g_ssh) return;
    g_ss.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ss.dwCurrentState = SERVICE_RUNNING;
    g_ss.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    g_ss.dwWin32ExitCode = 0;
    SetServiceStatus(g_ssh, &g_ss);
    LogGuard(L"service: running");
    LauncherMain();
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR cmdLine, int)
{
    CreateDirectoryW(L"C:\\ProgramData\\PhigrOSCP", nullptr);
    if (cmdLine && wcsstr(cmdLine, L"--guard")) return GuardMain();
    if (cmdLine && wcsstr(cmdLine, L"--service"))
    {
        SERVICE_TABLE_ENTRYW tbl[] = { { (LPWSTR)L"PhigrOSGuard", SvcMain }, { nullptr, nullptr } };
        StartServiceCtrlDispatcherW(tbl);
        return 0;
    }
    return LauncherMain();
}