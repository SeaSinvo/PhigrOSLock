// PhigrOS Credential Provider —— 设计骨架（尚未在虚拟机编译/验证）
// ---------------------------------------------------------------------------
// 目标：
//   在 LogonUI（Winlogon 安全桌面）里接管登录体验：
//     1. 全屏显示 chapter9_bg（map）界面作为锁屏
//     2. 点击中央六边形 -> 显示第九章 InputPassword 界面
//     3. 密码交给 Windows 校验（本文件 GetSerialization 走 Kerberos/Negotiate 打包）
//     4. 失败 -> 页面错误反馈；成功 -> LogonUI 完成登录，进入自定义 Shell
//   注意：本工程不是自动登录，也不保存密码。密码只在内存里存在到 GetSerialization。
//
// 真实完整实现还需要：
//   - 在 LogonUI 进程内（SYSTEM / Winlogon 桌面）创建全屏承载窗口：
//     候选 A：WebView2（需要验证 SYSTEM 下 WebView2 运行时与 Winlogon 桌面是否可用）
//     候选 B：CEF（体积大但可控）
//     候选 C：Direct2D/GDI 原生绘制（最稳但要把 HTML 动效重写成原生）
//   - 页面与 CP 之间的桥：命名管道/共享内存 + 窗口消息；页面发来密码后存入 m_password，
//     再触发 LogonUI 重新查询并调用 GetSerialization。
//   - 登录失败时，LogonUI 会调用 SetStringValue(CPFT_PASSWORD_TEXT, L"") 清空，页面需要同步显示错误态。
//   - 关机/重启/切换用户按钮需自行提供（本 CP 默认把 LogonUI 自带 UI 盖住）。
//
// 编译：先安装 VS Build Tools（MSVC + Windows SDK），再 cmake -B build -G "Visual Studio 17 2022" -A x64
// 注册（管理员）：regsvr32 /s x64\Release\PhigrOSCredentialProvider.dll
// 卸载：regsvr32 /s /u PhigrOSCredentialProvider.dll

#define SECURITY_WIN32
#include <windows.h>
#include <credentialprovider.h>
#include <shlwapi.h>
#include <wincred.h>
#include <sddl.h>
#include <ntsecapi.h>
#include <security.h>
#include <sspi.h>
#include <initguid.h>
#include <propkey.h>
#include <wrl/client.h>
#include <string>
#include <vector>
#include <new>
#include <cstdarg>
#include <ctime>
#include <cstdlib>
#include "../../common/phigr_config.h"

static HINSTANCE g_hInst = nullptr;

// v36b 便携安装：所有路径都相对 DLL 所在位置推导（DLL 位于 <安装根>\cp_probe\），不再硬编码 C:\Project。
static std::wstring GetModuleDirPath(HMODULE mod)
{
    wchar_t p[MAX_PATH] = { 0 };
    GetModuleFileNameW(mod, p, MAX_PATH);
    std::wstring s = p;
    size_t pos = s.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring() : s.substr(0, pos);
}

static std::wstring GetInstallRootPath()
{
    static std::wstring root;
    if (root.empty())
    {
        std::wstring dir = GetModuleDirPath(g_hInst);   // <root>\cp_probe
        size_t pos = dir.find_last_of(L"\\/");
        root = (pos == std::wstring::npos) ? dir : dir.substr(0, pos);   // <root>
    }
    return root;
}

// 运行配置固定放在安装根目录（与 install.bat / uninstall.bat 同目录），不移植到 ProgramData
static std::wstring GetRuntimeConfigPath()
{
    return GetInstallRootPath() + L"\\config.ini";
}
static PhigrConfig LoadRuntimeConfig()
{
    return PhigrConfig::Load(GetRuntimeConfigPath().c_str());
}

// 把任意本地路径转成 file:/// URL（UTF-8 + 百分号编码空格/中文等），保证解压到任意目录都能加载页面
static std::wstring LocalPathToFileUrl(const std::wstring& path)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string u8(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, &u8[0], n, nullptr, nullptr);
    std::string out = "file:///";
    for (unsigned char c : u8)
    {
        if (c == '\\') { out.push_back('/'); continue; }
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~' || c == '/' || c == ':')
            out.push_back((char)c);
        else
        {
            char buf[8];
            sprintf_s(buf, "%%%02X", (unsigned)c);
            out += buf;
        }
    }
    return std::wstring(out.begin(), out.end());
}

// ---------------------------------------------------------------------------
// 诊断日志：C:\ProgramData\PhigrOSCP\cp.log（UTF-8），LogonUI 里没法看控制台
static int g_cpLogLevel = 1;   // 0 debug / 1 info / 2 warn / 3 error
static int g_coverTimeoutMs = 120000;

static void LogCp(const wchar_t* fmt, ...)
{
    CreateDirectoryW(L"C:\\ProgramData\\PhigrOSCP", nullptr);
    wchar_t buf[1024];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = _snwprintf(buf, 1000, L"[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    if (n < 0) n = 0;
    va_list ap; va_start(ap, fmt);
    int m = _vsnwprintf(buf + n, 1000 - n, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m; if (n > 1000) n = 1000;
    if (g_cpLogLevel >= 2)
    {
        if (!wcsstr(buf, L"FAILED") && !wcsstr(buf, L"failed") && !wcsstr(buf, L"error") &&
            !wcsstr(buf, L"err=") && !wcsstr(buf, L"timeout") && !wcsstr(buf, L"slow"))
        {
            if (g_cpLogLevel >= 3 || !wcsstr(buf, L"timeout")) return;
        }
    }
    buf[n++] = L'\n';
    char u8[4096];
    int len = WideCharToMultiByte(CP_UTF8, 0, buf, n, u8, sizeof(u8), nullptr, nullptr);
    HANDLE h = CreateFileW(L"C:\\ProgramData\\PhigrOSCP\\cp.log", FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(h, u8, len, &w, nullptr); CloseHandle(h); }
}

// 按 debug.logKeepDays 清理过期日志（只删 *.log，不碰 config.ini 等文件；0=不清理）
static void CleanupOldLogs(int keepDays)
{
    if (keepDays <= 0) return;
    ULONGLONG nowFt = 0;
    GetSystemTimeAsFileTime((FILETIME*)&nowFt);
    ULONGLONG cutoff = (ULONGLONG)keepDays * 24ULL * 3600ULL * 10000000ULL;
    if (nowFt <= cutoff) return;
    cutoff = nowFt - cutoff;
    WIN32_FIND_DATAW fd{};
    HANDLE ff = FindFirstFileW(L"C:\\ProgramData\\PhigrOSCP\\*.log", &fd);
    if (ff == INVALID_HANDLE_VALUE) return;
    do {
        ULONGLONG ft = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
        if (ft < cutoff)
        {
            std::wstring p = L"C:\\ProgramData\\PhigrOSCP\\" + std::wstring(fd.cFileName);
            DeleteFileW(p.c_str());
        }
    } while (FindNextFileW(ff, &fd));
    FindClose(ff);
}

static void BridgeWriteLine(const std::wstring& line);
static DWORD WINAPI VerdictSendThread(LPVOID p);
static std::wstring ReadDefaultUserName();   // 定义在后面；LaunchProbe 要把它作为 --user= 传给宿主读账户头像
static std::wstring g_userName;              // SetUserArray 选中的登录用户名（定义提前，LaunchProbe 要用）
static volatile LONG g_lastAcceptTick = 0;   // 上次成功 accept 的时刻（GetTickCount）
static volatile LONG g_retryCount = 0;       // 宿主异常退出后的重拉次数（收到 host-ready 清零）
static volatile LONG g_verifyBusy = 0;       // 预校验/提交占用标记：0=空闲；非0=占用时刻（GetTickCount），8s 超时
static volatile LONG g_exitToNative = 0;     // 用户在地图页点「返回」要求退出本次自定义界面回原生：本次锁屏内不再重拉宿主（UnAdvise 复位）
static volatile LONG g_hostEverVisible = 0;  // 本次锁屏里自定义宿主窗口是否已经真正显示过（用于“显示后被关掉→1s 后自动退原生”兜底）
static volatile LONG g_pinInjectBusy = 0;    // v39 PIN 模拟键入占用标记
static HANDLE g_pinHostReadyEvt = nullptr;   // 宿主收到 PIN_PREPARE 后回 PIN_READY 的本地事件
static volatile LONG g_reportSeq = 0;        // ReportResult 调用序号（PIN 注入线程用它即时拿到原生校验结果，不用死等）
static volatile LONG g_reportStatus = -1;    // 最近一次 ReportResult 的 ntsStatus（0=成功）
static volatile LONG g_pinLastAttemptFailed = 0;   // 上次 PIN 注入是否失败：失败后原生 LogonUI 可能停在错误提示/确认态，下次先按键解除
static volatile LONG64 g_pinInjectedTick = 0;      // 本批 PIN 送入的时刻（仅用于判断 UnAdvise 是否来自刚注入的这次 PIN）
static volatile LONG g_pinUnadviseSeen = 0;        // PIN 注入后 UnAdvise 已到达（原生 PIN 校验成功信号）
static volatile LONG g_pinAwaitingLate = 0;        // 已按 250ms 先回错误，但仍在等可能迟到的 UnAdvise 成功（如 300ms）
static void SetLastLogonProviderToPin();     // v39 PIN：把 LogonUI 默认凭据提供程序设为 NGC PIN
static void SchedulePinProviderRestore();    // v39 PIN：成功登录后延迟把默认提供程序恢复为 NGC PIN

// v36c 解锁期黑幕握手：只有在 CP 真正要展示自定义解锁界面（LaunchProbe）时才置位该命名事件，
// 守卫据此判断“当前 Winlogon 桌面是锁屏/登录界面”而不是 Ctrl+Alt+Del 安全选项或 UAC 提权桌面。
static HANDLE g_unlockEvt = nullptr;
static const wchar_t* kUnlockEvtName = L"Local\\PhigrOS_UnlockCover";
static void UnlockCoverSignal(bool on)
{
    if (on)
    {
        if (!g_unlockEvt) g_unlockEvt = CreateEventW(nullptr, TRUE, FALSE, kUnlockEvtName);
        if (g_unlockEvt) { SetEvent(g_unlockEvt); LogCp(L"UnlockCover: event SET"); }
        else LogCp(L"UnlockCover: CreateEvent FAILED err=%lu", GetLastError());
    }
    else
    {
        if (g_unlockEvt) { ResetEvent(g_unlockEvt); LogCp(L"UnlockCover: event CLEAR"); }
    }
}

// 探针子进程（probe.exe，与 DLL 同目录）：在 LogonUI 的桌面（Winlogon 安全桌面）上全屏显示
static HANDLE g_hProbe = nullptr;
static DWORD  g_dwProbePid = 0;

static bool ProbeAlive()
{
    return g_hProbe && WaitForSingleObject(g_hProbe, 0) == WAIT_TIMEOUT;
}

// v36h 开机首帧黑幕：用“本次开机唯一 ID（time - uptime）”区分“开机首次 LogonUI 加载”和之后的 Win+L/CAD/注销。
// DllMain 里若发现本次开机还没盖过早期黑幕（标记文件不匹配），立刻在 LogonUI 进程内起黑幕——
// 此时 LogonUI 刚启动、原生登录页尚未画出来，比 Advise/LaunchProbe 提前约 1.5s，消除重启闪原生。
// 自定义宿主窗口可见后写标记文件；同一次开机后续任何 LogonUI/CAD 加载本 DLL 都不再起早期黑幕（不干扰 Ctrl+Alt+Del/UAC）。
static const wchar_t* kEarlyCoverFlag = L"C:\\ProgramData\\PhigrOSCP\\boot_cover.id";
static ULONGLONG CurrentBootId()
{
    ULONGLONG tickSec = GetTickCount64() / 1000ULL;
    ULONGLONG nowSec = (ULONGLONG)time(nullptr);
    return nowSec > tickSec ? nowSec - tickSec : 0;
}
static bool EarlyCoverNeeded()
{
    HANDLE h = CreateFileW(kEarlyCoverFlag, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return true;
    char buf[64] = { 0 }; DWORD n = 0;
    ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr);
    CloseHandle(h);
    ULONGLONG stored = _strtoui64(buf, nullptr, 10);
    ULONGLONG cur = CurrentBootId();
    ULONGLONG diff = stored > cur ? stored - cur : cur - stored;
    return stored == 0 || diff > 3;
}
static void MarkEarlyCoverDone()
{
    if (!EarlyCoverNeeded()) return;
    ULONGLONG cur = CurrentBootId();
    char buf[32] = { 0 };
    int len = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%llu", cur);
    if (len <= 0) return;
    HANDLE h = CreateFileW(kEarlyCoverFlag, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        DWORD w = 0; WriteFile(h, buf, (DWORD)len, &w, nullptr); CloseHandle(h);
        LogCp(L"boot cover: marked early cover done for boot id %llu", cur);
    }
}

// v35b 进程内黑幕：DLL 被 LogonUI 加载时（DllMain）直接在 LogonUI 进程里起窗口，
// 省去 CreateProcess 外部 phigr_cover.exe 的 170~300ms 启动延迟，尽量抢在 LogonUI 首帧原生界面前。
// 0=未启动 1=线程已起 2=窗口已显示 3=失败
static volatile LONG g_inprocCoverState = 0;
static ULONGLONG g_inprocCoverTick = 0;

static LRESULT CALLBACK InProcCoverWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == 1)
        {
            static bool sawHost = false;
            static ULONGLONG sawTick = 0;
            ULONGLONG now = GetTickCount64();
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            HWND host = FindWindowW(L"PhigrOSCefHostWnd", nullptr);
            if (host && IsWindowVisible(host))
            {
                if (!sawHost)
                {
                    sawHost = true;
                    sawTick = now;
                    MarkEarlyCoverDone();   // 开机首次宿主已出画面：本次开机不再需要早期黑幕（后续 CAD/Win+L 不受影响）
                    LogCp(L"InProcCover: host window visible after %llums -> release in 120ms", now - g_inprocCoverTick);
                }
                if (now - sawTick >= 120)
                {
                    LogCp(L"InProcCover: exit (host ready)");
                    DestroyWindow(hwnd);
                }
            }
            else if (now - g_inprocCoverTick > (ULONGLONG)g_coverTimeoutMs)
            {
                LogCp(L"InProcCover: timeout %dms -> exit", g_coverTimeoutMs);
                DestroyWindow(hwnd);
            }
            return 0;
        }
        break;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI InProcCoverThread(LPVOID)
{
    Sleep(5);   // 等 DllMain 返回、loader lock 释放
    ULONGLONG ageMs = 0;
    FILETIME ct = {}, et = {}, kt = {}, ut = {};
    if (GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut) && ct.dwLowDateTime | ct.dwHighDateTime)
    {
        ULARGE_INTEGER c, n;
        c.LowPart = ct.dwLowDateTime; c.HighPart = ct.dwHighDateTime;
        GetSystemTimeAsFileTime(&et);
        n.LowPart = et.dwLowDateTime; n.HighPart = et.dwHighDateTime;
        if (n.QuadPart > c.QuadPart) ageMs = (n.QuadPart - c.QuadPart) / 10000ULL;
    }
    LogCp(L"InProcCover: thread start (LogonUI age=%llums)", ageMs);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = InProcCoverWndProc;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"PhigrOSInProcCoverWnd";
    RegisterClassW(&wc);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    g_inprocCoverTick = GetTickCount64();
    HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"PhigrOS Cover",
                                WS_POPUP, 0, 0, sw, sh, nullptr, nullptr, g_hInst, nullptr);
    if (!hwnd)
    {
        LogCp(L"InProcCover: CreateWindow failed err=%lu", GetLastError());
        InterlockedExchange(&g_inprocCoverState, 3);
        return 0;
    }
    InterlockedExchange(&g_inprocCoverState, 2);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    LogCp(L"InProcCover: window shown %dx%d (LogonUI age=%llums)", sw, sh, ageMs);
    SetTimer(hwnd, 1, 40, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

static void StartInProcCoverIfLogonUI(HINSTANCE hinst)
{
    PhigrConfig cfg = LoadRuntimeConfig();
    g_cpLogLevel = PhigrConfig::LogLevelNum(cfg.logLevel);
    g_coverTimeoutMs = cfg.coverTimeoutMs;
    if (!cfg.uiEnabled || !cfg.coverEnabled || cfg.coverTimeoutMs <= 0)
    {
        LogCp(L"InProcCover: skipped by config (ui=%d cover=%d)", (int)cfg.uiEnabled, (int)cfg.coverEnabled);
        return;
    }
    if (!PhigrConfig::AllowedIsAll(cfg))
    {
        std::wstring u = !cfg.defaultUser.empty() ? cfg.defaultUser : g_userName;
        if (u.empty() || !PhigrConfig::UserAllowed(cfg, u))
        {
            LogCp(L"InProcCover: skipped (user not verified / not in allowedUsers yet)");
            return;
        }
    }
    wchar_t exePath[MAX_PATH] = { 0 };
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    const wchar_t* base = wcsrchr(exePath, L'\\');
    base = base ? base + 1 : exePath;
    if (_wcsicmp(base, L"LogonUI.exe") != 0) return;
    wchar_t dllPath[MAX_PATH] = { 0 };
    GetModuleFileNameW(hinst, dllPath, MAX_PATH);
    std::wstring exe = dllPath;
    size_t pos = exe.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return;
    if (GetFileAttributesW((exe.substr(0, pos) + L"\\probe.on").c_str()) == INVALID_FILE_ATTRIBUTES) return;
    if (InterlockedCompareExchange(&g_inprocCoverState, 1, 0) != 0) return;
    HANDLE t = CreateThread(nullptr, 0, InProcCoverThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_inprocCoverState, 3);
}

// v35 黑幕兜底：LogonUI 刚加载 CP 时立刻拉起 phigr_cover.exe（不依赖 CEF，启动即全屏纯黑置顶），
// 盖住“原生登录页首帧 → phigr_ui 宿主窗口出现”的空档；宿主窗口可见后 cover 自行退出（最长 15s 超时）。
static volatile LONG g_coverLaunched = 0;
static void LaunchCover()
{
    {
        PhigrConfig cfg = LoadRuntimeConfig();
        g_cpLogLevel = PhigrConfig::LogLevelNum(cfg.logLevel);
        g_coverTimeoutMs = cfg.coverTimeoutMs;
        if (!cfg.uiEnabled || !cfg.coverEnabled) return;
        if (!PhigrConfig::AllowedIsAll(cfg))
        {
            std::wstring u = !cfg.defaultUser.empty() ? cfg.defaultUser : g_userName;
            if (u.empty() || !PhigrConfig::UserAllowed(cfg, u)) return;
        }
    }
    if (InterlockedCompareExchange(&g_coverLaunched, 1, 0) != 0) return;
    LONG st = InterlockedCompareExchange(&g_inprocCoverState, 0, 0);
    if (st == 1 || st == 2)
    {
        LogCp(L"LaunchCover: skip external (in-process cover state=%ld)", st);
        return;
    }
    wchar_t dllPath[MAX_PATH] = { 0 };
    GetModuleFileNameW(g_hInst, dllPath, MAX_PATH);
    std::wstring exe = dllPath;
    size_t pos = exe.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return;
    std::wstring dir = exe.substr(0, pos);
    if (GetFileAttributesW((dir + L"\\probe.on").c_str()) == INVALID_FILE_ATTRIBUTES) return;   // 总开关：没有 probe.on 不拉任何 UI
    std::wstring root = GetInstallRootPath();
    std::wstring cefDir = root + L"\\cef";
    std::wstring cover = cefDir + L"\\phigr_cover.exe";
    if (GetFileAttributesW(cover.c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        LogCp(L"LaunchCover: phigr_cover.exe not found, skip");
        return;
    }
    std::wstring cmd = L"\"" + cover + L"\"";
    STARTUPINFOW si = {}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(cover.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, cefDir.c_str(), &si, &pi);
    if (ok)
    {
        LogCp(L"LaunchCover: ok pid=%lu", pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    else
    {
        LogCp(L"LaunchCover: FAILED err=%lu", GetLastError());
        InterlockedExchange(&g_coverLaunched, 0);
    }
}

static void LaunchProbe()
{
    PhigrConfig cfg = LoadRuntimeConfig();
    g_cpLogLevel = PhigrConfig::LogLevelNum(cfg.logLevel);
    g_coverTimeoutMs = cfg.coverTimeoutMs;
    CleanupOldLogs(cfg.logKeepDays);
    LogCp(L"LaunchProbe: cfg ui=%d open=%s cover=%d coverTimeout=%d fps=%d avatar=%s user=%s allowed=%s pinMode=%s",
          (int)cfg.uiEnabled, cfg.openMode.c_str(), (int)cfg.coverEnabled, cfg.coverTimeoutMs, cfg.fps,
          cfg.avatarSource.c_str(), cfg.defaultUser.c_str(), cfg.allowedUsers.c_str(), cfg.pinMode.c_str());
    if (cfg.pinMode == L"on") SetLastLogonProviderToPin();
    // 刚 accept（登录成功窗口期）绝不拉起：此时输入桌面可能已切到用户桌面，拉起来的宿主会盖在桌面上
    // 本 LogonUI 进程内一旦发生过 accept（登录成功），本次锁屏会话已结束：绝不再拉起新宿主
    DWORD la = (DWORD)InterlockedCompareExchange(&g_lastAcceptTick, 0, 0);
    if (la)
    {
        LogCp(L"LaunchProbe: skipped (already accepted %lums ago)", (DWORD)(GetTickCount() - la));
        return;
    }
    if (InterlockedCompareExchange(&g_exitToNative, 0, 0))
    {
        LogCp(L"LaunchProbe: skipped (user chose native UI this lock session)");
        return;
    }
    if (!cfg.uiEnabled)
    {
        LogCp(L"LaunchProbe: disabled by config ui.enabled=false");
        return;
    }
    std::wstring effUser = !cfg.defaultUser.empty() ? cfg.defaultUser : (g_userName.empty() ? ReadDefaultUserName() : g_userName);
    if (!PhigrConfig::UserAllowed(cfg, effUser))
    {
        LogCp(L"LaunchProbe: user %s not in login.allowedUsers -> native UI", effUser.c_str());
        return;
    }
    if (ProbeAlive())
    {
        LogCp(L"LaunchProbe: probe already alive pid=%lu, reuse", g_dwProbePid);
        return;
    }
    if (g_hProbe) { CloseHandle(g_hProbe); g_hProbe = nullptr; g_dwProbePid = 0; }
    wchar_t dllPath[MAX_PATH] = { 0 };
    GetModuleFileNameW(g_hInst, dllPath, MAX_PATH);
    std::wstring exe = dllPath;
    size_t pos = exe.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return;
    std::wstring dir = exe.substr(0, pos);
    // 探针开关：DLL 同目录存在 probe.on 才拉起探查程序（方便随时关掉做真实登录测试）
    if (GetFileAttributesW((dir + L"\\probe.on").c_str()) == INVALID_FILE_ATTRIBUTES)
    {
        LogCp(L"LaunchProbe: disabled (no probe.on)");
        return;
    }
    // v36c：进入真正的解锁/登录 UI 阶段才启动黑幕（进程内 + 通知外部守卫）；
    // 不再在 DllMain 无条件显示，避免 Ctrl+Alt+Del 安全选项界面/其它 Winlogon 桌面被盖黑。
    if (cfg.coverEnabled)
    {
        StartInProcCoverIfLogonUI(g_hInst);
        LaunchCover();       // 先盖黑幕（若进程内黑幕不可用则用外部 phigr_cover.exe）
        UnlockCoverSignal(true);
    }
    else
    {
        LogCp(L"LaunchProbe: cover disabled by config (no early cover / unlock event)");
    }

    std::wstring root = GetInstallRootPath();
    std::wstring cef = root + L"\\cef\\phigr_ui.exe";
    std::wstring wv = dir + L"\\wv\\wvprobe.exe";
    std::wstring cmd;
    if (GetFileAttributesW(cef.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        // CEF 离屏宿主（OSR + GDI 贴屏）：在 Winlogon 安全桌面承载 SaturnOS 登录界面
        exe = cef;
        wchar_t qbuf[512];
        _snwprintf_s(qbuf, _TRUNCATE,
            L"fps=%d&par=%d&pmap=%d&pbg=%d&pgrid=%d&ptitle=%d&pside=%d&aud=%d&bgm=%d&bgmv=%.3f&sfxv=%.3f&lp=%d&hidepw=%d&pinmode=%d",
            cfg.fps, cfg.parallaxEnabled ? 1 : 0, cfg.mapDepth, cfg.pBg, cfg.pGrid, cfg.pTitle, cfg.pSide,
            cfg.audioEnabled ? 1 : 0, cfg.bgmEnabled ? 1 : 0, cfg.bgmVolume, cfg.sfxVolume, cfg.passwordLowpassHz,
            cfg.hidePassword ? 1 : 0, cfg.pinMode == L"on" ? 1 : 0);
        std::wstring url = LocalPathToFileUrl(root + L"\\merged_ui\\index.html") + L"?";
        if (cfg.openMode == L"password") url += L"pw=1&";
        url += qbuf;
        cmd = L"\"" + exe + L"\" --sec=0 --url=" + url + L" --udf=C:\\ProgramData\\PhigrOSCP\\cef_udf5";
        cmd += L" --fps=" + std::to_wstring(cfg.fps);
        cmd += L" --avatar-source=" + cfg.avatarSource;
        if (!cfg.avatarPath.empty()) cmd += L" --avatar-path=\"" + cfg.avatarPath + L"\"";
        cmd += L" --log-level=" + cfg.logLevel;
        cmd += L" --log-keep-days=" + std::to_wstring(cfg.logKeepDays);
        {
            // 把登录用户名传给宿主：宿主（SYSTEM）据此读取该用户的 Windows 账户头像显示到页面中央六边形。
            // 本机 Winlogon\DefaultUserName 可能没配（单账户磁贴登录）→ 优先用 SetUserArray 选中的 g_userName
            if (!effUser.empty()) cmd += L" --user=\"" + effUser + L"\"";
        }
    }
    else if (GetFileAttributesW(wv.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        // WebView2 探针（后备）：在 Winlogon 安全桌面加载测试页
        exe = wv;
        cmd = L"\"" + exe + L"\" --sec=30 --url=" + LocalPathToFileUrl(root + L"\\cp_probe\\wv\\ui\\index.html") + L" --udf=C:\\ProgramData\\PhigrOSCP\\wv2sys3";
    }
    else
    {
        exe = dir + L"\\probe.exe";
        cmd = L"\"" + exe + L"\" --sec=15";
    }
    STARTUPINFOW si = {}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    // lpDesktop 留空：子进程继承 LogonUI 当前的窗口站/桌面（WinSta0\Winlogon）
    BOOL ok = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi);
    if (ok)
    {
        g_hProbe = pi.hProcess;
        g_dwProbePid = pi.dwProcessId;
        CloseHandle(pi.hThread);
        LogCp(L"LaunchProbe: ok pid=%lu exe=%s", g_dwProbePid, exe.c_str());
    }
    else
    {
        LogCp(L"LaunchProbe: FAILED err=%lu exe=%s", GetLastError(), exe.c_str());
    }
}

static void KillProbe()
{
    if (!g_hProbe) return;
    if (WaitForSingleObject(g_hProbe, 0) == WAIT_TIMEOUT)
    {
        TerminateProcess(g_hProbe, 0);
        LogCp(L"KillProbe: terminated pid=%lu", g_dwProbePid);
    }
    CloseHandle(g_hProbe);
    g_hProbe = nullptr; g_dwProbePid = 0;
}

static std::wstring CurrentDesktopName()
{
    HDESK hDesk = GetThreadDesktop(GetCurrentThreadId());
    wchar_t name[128] = L"?";
    DWORD need = 0;
    GetUserObjectInformationW(hDesk, UOI_NAME, name, sizeof(name), &need);
    return name;
}

static HRESULT LookupAuthPackageByName(const char* name, ULONG* pulAuthPackage)
{
    if (!pulAuthPackage) return E_POINTER;
    HANDLE hLsa = nullptr;
    NTSTATUS status = LsaConnectUntrusted(&hLsa);
    if (status < 0 || !hLsa) return HRESULT_FROM_NT(status);
    ULONG ulPackage = 0;
    LSA_STRING packageName;
    packageName.Length = static_cast<USHORT>(strlen(name));
    packageName.MaximumLength = static_cast<USHORT>(strlen(name) + 1);
    packageName.Buffer = const_cast<LPSTR>(name);
    status = LsaLookupAuthenticationPackage(hLsa, &packageName, &ulPackage);
    LsaDeregisterLogonProcess(hLsa);
    if (status < 0) return HRESULT_FROM_NT(status);
    *pulAuthPackage = ulPackage;
    return S_OK;
}

// 获取 "Negotiate" 认证包 ID（等价于旧示例里的 RetrieveNegotiateAuthPackage 辅助函数）
static HRESULT GetNegotiateAuthPackage(ULONG* pulAuthPackage)
{
    return LookupAuthPackageByName("Negotiate", pulAuthPackage);
}

// 云账户（MicrosoftAccount / AzureAD）走 CloudAP 认证包（Win11 上 MSA 密码登录由 CloudAP 插件校验）
static HRESULT GetCloudApAuthPackage(ULONG* pulAuthPackage)
{
    return LookupAuthPackageByName("CloudAP", pulAuthPackage);
}

// 云账户凭据打包：SEC_WINNT_AUTH_IDENTITY_EX2（CredPack ID_PROVIDER 模式）
// 与 Windows 自带“密码”凭据提供程序在 Win8+ 对在线身份的做法一致。
static HRESULT PackCloudIdentity(PCWSTR domain, PCWSTR user, PCWSTR pwdProtected, BYTE** prgb, DWORD* pcb)
{
    *prgb = nullptr;
    *pcb = 0;
    std::wstring full = std::wstring(domain) + L"\\" + user;
    DWORD cb = 0;
    if (!CredPackAuthenticationBufferW(CRED_PACK_ID_PROVIDER_CREDENTIALS, const_cast<LPWSTR>(full.c_str()),
                                       const_cast<LPWSTR>(pwdProtected), nullptr, &cb))
    {
        DWORD e = GetLastError();
        if (e != ERROR_INSUFFICIENT_BUFFER || cb == 0) return HRESULT_FROM_WIN32(e);
    }
    BYTE* buf = static_cast<BYTE*>(CoTaskMemAlloc(cb));
    if (!buf) return E_OUTOFMEMORY;
    if (!CredPackAuthenticationBufferW(CRED_PACK_ID_PROVIDER_CREDENTIALS, const_cast<LPWSTR>(full.c_str()),
                                       const_cast<LPWSTR>(pwdProtected), buf, &cb))
    {
        DWORD e = GetLastError();
        CoTaskMemFree(buf);
        return HRESULT_FROM_WIN32(e);
    }
    *prgb = buf;
    *pcb = cb;
    return S_OK;
}

#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "credui.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "propsys.lib")
#pragma comment(lib, "advapi32.lib")

// {B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}
static const CLSID CLSID_PhigrOSCredentialProvider =
    {0xb7a3e1c2, 0x9d4f, 0x4e6a, {0xa1, 0xb2, 0x3c, 0x4d, 0x5e, 0x6f, 0x70, 0x81}};

// 外部模块可查询的接口（供 HTML 桥接层发现/通信；骨架阶段仅占位）
// {B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7082}
static const IID IID_IPhigrOSCredentialProvider =
    {0xb7a3e1c2, 0x9d4f, 0x4e6a, {0xa1, 0xb2, 0x3c, 0x4d, 0x5e, 0x6f, 0x70, 0x82}};

static const wchar_t* kUsername = L"."; // 兜底占位（正常情况下会从 ICredentialProviderSetUserArray / Winlogon 默认用户名取到真实账户）

// 当前要登录的用户名（例如 SeaSinvo）：由 SetUserArray 或 Winlogon DefaultUserName 提供
static std::wstring ReadDefaultUserName()
{
    wchar_t buf[256] = { 0 };
    DWORD cb = sizeof(buf);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon",
                     L"DefaultUserName", RRF_RT_REG_SZ, nullptr, buf, &cb) == ERROR_SUCCESS && buf[0])
        return buf;
    return L"";
}

// ---------------------------------------------------------------------------
// 凭据序列化：KERB_INTERACTIVE_UNLOCK_LOGON（按微软 Credential Provider 官方示例的做法）
// 注意：不能用 CredPackAuthenticationBufferW —— 它返回的缓冲区 MessageType 固定为 KerbInteractiveLogon，
// 且新系统上格式是 SEC_WINNT_AUTH_IDENTITY_EX2，实测交给 LSA 会得到 0xC000006D / 子状态 0。
// 这里手工打包：KERB_INTERACTIVE_UNLOCK_LOGON 头 + 三个字符串，UNICODE_STRING.Buffer 存的是相对缓冲区起点的偏移。
static HRESULT ProtectPassword(PCWSTR pwd, CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, PWSTR* out)
{
    *out = nullptr;
    if (cpus == CPUS_CREDUI) return SHStrDupW(pwd, out);
    if (!pwd || !*pwd) return SHStrDupW(L"", out);
    DWORD cch = 0;
    BOOL ok = CredProtectW(FALSE, const_cast<PWSTR>(pwd), (DWORD)wcslen(pwd) + 1, nullptr, &cch, nullptr);
    DWORD err = ok ? 0 : GetLastError();
    if (!ok && (err != ERROR_INSUFFICIENT_BUFFER || cch == 0)) return HRESULT_FROM_WIN32(err);
    PWSTR buf = static_cast<PWSTR>(CoTaskMemAlloc(cch * sizeof(wchar_t)));
    if (!buf) return E_OUTOFMEMORY;
    if (!CredProtectW(FALSE, const_cast<PWSTR>(pwd), (DWORD)wcslen(pwd) + 1, buf, &cch, nullptr))
    {
        DWORD e = GetLastError();
        CoTaskMemFree(buf);
        return HRESULT_FROM_WIN32(e);
    }
    *out = buf;
    return S_OK;
}

static HRESULT PackKerbUnlockLogon(PCWSTR domain, PCWSTR user, PCWSTR pwd,
                                   CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus,
                                   BYTE** prgb, DWORD* pcb)
{
    KERB_INTERACTIVE_UNLOCK_LOGON kiul;
    ZeroMemory(&kiul, sizeof(kiul));
    KERB_INTERACTIVE_LOGON* pkil = &kiul.Logon;
    pkil->MessageType = (cpus == CPUS_UNLOCK_WORKSTATION) ? KerbWorkstationUnlockLogon : KerbInteractiveLogon;
    pkil->LogonDomainName.Length = static_cast<USHORT>(wcslen(domain) * sizeof(WCHAR));
    pkil->LogonDomainName.MaximumLength = pkil->LogonDomainName.Length;
    pkil->LogonDomainName.Buffer = const_cast<PWSTR>(domain);
    pkil->UserName.Length = static_cast<USHORT>(wcslen(user) * sizeof(WCHAR));
    pkil->UserName.MaximumLength = pkil->UserName.Length;
    pkil->UserName.Buffer = const_cast<PWSTR>(user);
    pkil->Password.Length = static_cast<USHORT>(wcslen(pwd) * sizeof(WCHAR));
    pkil->Password.MaximumLength = pkil->Password.Length;
    pkil->Password.Buffer = const_cast<PWSTR>(pwd);

    DWORD cb = sizeof(kiul) + pkil->LogonDomainName.Length + pkil->UserName.Length + pkil->Password.Length;
    auto* out = static_cast<KERB_INTERACTIVE_UNLOCK_LOGON*>(CoTaskMemAlloc(cb));
    if (!out) return E_OUTOFMEMORY;
    ZeroMemory(&out->LogonId, sizeof(out->LogonId));
    KERB_INTERACTIVE_LOGON* po = &out->Logon;
    po->MessageType = pkil->MessageType;
    BYTE* pb = reinterpret_cast<BYTE*>(out) + sizeof(*out);
    auto copyOne = [&](const UNICODE_STRING& src, UNICODE_STRING* dst)
    {
        dst->Length = src.Length;
        dst->MaximumLength = src.Length;
        if (src.Length) CopyMemory(pb, src.Buffer, src.Length);
        dst->Buffer = reinterpret_cast<PWSTR>(pb - reinterpret_cast<BYTE*>(out));
        pb += src.Length;
    };
    copyOne(pkil->LogonDomainName, &po->LogonDomainName);
    copyOne(pkil->UserName, &po->UserName);
    copyOne(pkil->Password, &po->Password);
    *prgb = reinterpret_cast<BYTE*>(out);
    *pcb = cb;
    return S_OK;
}

// 当前选中用户的限定名（本机账户形如 DESKTOP-N3RNUHR\SeaSinvo）
static std::wstring g_qualifiedUserName;
// 当前选中用户的 SID 字符串，以及由 SID 反查出的本地 SAM 账户名（MSA 账户在 Win11 上是
// MicrosoftAccount\email 的在线身份，但离线缓存的密码校验走本地 SAM 账户，如 34345）
static std::wstring g_userSidString;
static std::wstring g_samUserName;
static std::wstring g_samDomainName;
static volatile LONG g_forceLocalSam = 0;

// ---------------------------------------------------------------------------
class PhigrOSCredential : public ICredentialProviderCredential
{
public:
    PhigrOSCredential() : _cRef(1), _password(L"") {}
    virtual ~PhigrOSCredential() {}

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv)
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICredentialProviderCredential)
        {
            *ppv = static_cast<ICredentialProviderCredential*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&_cRef); }
    IFACEMETHODIMP_(ULONG) Release()
    {
        LONG c = InterlockedDecrement(&_cRef);
        if (c == 0) delete this;
        return c;
    }

    // 由 HTML 桥接层调用：页面输入框内容同步到 CP
    void SetPasswordFromUI(const std::wstring& pwd) { _password = pwd; }
    // 登录失败后由 LogonUI 触发清空，同时通知页面显示错误态
    void ClearPassword() { _password.clear(); }
    void SetUsername(const std::wstring& user) { _username = user; }
    void SetScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus) { _cpus = cpus; }

    IFACEMETHODIMP Advise(ICredentialProviderCredentialEvents* pcpce) { _pcpce = pcpce; return S_OK; }
    IFACEMETHODIMP UnAdvise() { _pcpce = nullptr; return S_OK; }

    void SetPendingAutoLogon(bool v) { _pendingAutoLogon = v; }
    IFACEMETHODIMP SetSelected(BOOL* pbAutoLogon) { *pbAutoLogon = _pendingAutoLogon ? TRUE : FALSE; _pendingAutoLogon = false; LogCp(L"SetSelected autoLogon=%d pwdLen=%u", (int)(*pbAutoLogon != 0), (unsigned)_password.size()); return S_OK; }
    IFACEMETHODIMP SetDeselected() { return S_OK; }

    IFACEMETHODIMP GetFieldState(DWORD dwFieldID, CREDENTIAL_PROVIDER_FIELD_STATE* pcpfs,
                                 CREDENTIAL_PROVIDER_FIELD_INTERACTIVE_STATE* pcpfis)
    {
        // 单字段密码骨架：0 = 密码框
        if (dwFieldID != 0) return E_INVALIDARG;
        *pcpfs = CPFS_DISPLAY_IN_SELECTED_TILE;
        *pcpfis = CPFIS_FOCUSED;
        return S_OK;
    }

    IFACEMETHODIMP GetStringValue(DWORD dwFieldID, PWSTR* ppwsz)
    {
        if (dwFieldID != 0 || !ppwsz) return E_INVALIDARG;
        return SHStrDupW(_password.c_str(), ppwsz);
    }

    IFACEMETHODIMP GetBitmapValue(DWORD, HBITMAP*) { return E_NOTIMPL; }
    IFACEMETHODIMP GetCheckboxValue(DWORD, BOOL*, PWSTR*) { return E_NOTIMPL; }
    IFACEMETHODIMP GetComboBoxValueCount(DWORD, DWORD*, DWORD*) { return E_NOTIMPL; }
    IFACEMETHODIMP GetComboBoxValueAt(DWORD, DWORD, PWSTR*) { return E_NOTIMPL; }
    IFACEMETHODIMP GetSubmitButtonValue(DWORD, DWORD*) { return E_NOTIMPL; }

    IFACEMETHODIMP SetStringValue(DWORD dwFieldID, PCWSTR pwz)
    {
        if (dwFieldID != 0 || !pwz) return E_INVALIDARG;
        _password = pwz;                  // LogonUI 清空密码时也会走这里
        if (_pcpce) _pcpce->SetFieldString(this, 0, pwz);
        return S_OK;
    }
    IFACEMETHODIMP SetCheckboxValue(DWORD, BOOL) { return E_NOTIMPL; }
    IFACEMETHODIMP SetComboBoxSelectedValue(DWORD, DWORD) { return E_NOTIMPL; }
    IFACEMETHODIMP CommandLinkClicked(DWORD) { return E_NOTIMPL; }

    // 关键：把 (用户, 密码) 打包交给 LogonUI/LSA 做真实 Windows 校验
    IFACEMETHODIMP GetSerialization(CREDENTIAL_PROVIDER_GET_SERIALIZATION_RESPONSE* pcpgsr,
                                    CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION* pcpcs,
                                    PWSTR* ppwszOptionalStatusText,
                                    CREDENTIAL_PROVIDER_STATUS_ICON* pcpsiOptionalStatusIcon)
    {
        *pcpgsr = CPGSR_NO_CREDENTIAL_NOT_FINISHED;
        ZeroMemory(pcpcs, sizeof(*pcpcs));
        if (ppwszOptionalStatusText) *ppwszOptionalStatusText = nullptr;
        if (pcpsiOptionalStatusIcon) *pcpsiOptionalStatusIcon = CPSI_NONE;

        // 空密码也必须提交给 Windows（无密码账户可登录）

        // 用户名 / 域名：优先用 LogonUI 给的限定名（MACHINE\用户），拆成 domain + user
        std::wstring user = !_username.empty() ? _username : g_userName;
        if (user.empty()) user = ReadDefaultUserName();
        if (user.empty()) user = kUsername;
        std::wstring domain = L".";
        if (!g_qualifiedUserName.empty())
        {
            size_t pos = g_qualifiedUserName.find_last_of(L'\\');
            if (pos != std::wstring::npos) { domain = g_qualifiedUserName.substr(0, pos); user = g_qualifiedUserName.substr(pos + 1); }
            else user = g_qualifiedUserName;
        }
        size_t up = user.find_last_of(L'\\');
        if (up != std::wstring::npos) { domain = user.substr(0, up); user = user.substr(up + 1); }

        bool isCloud = (_wcsicmp(domain.c_str(), L"MicrosoftAccount") == 0)
                    || (_wcsicmp(domain.c_str(), L"AzureAD") == 0);

        // PreVerify 已用本地 SAM 账户验证过 MSA 密码 → 用本地 SAM 域/用户名 + Kerberos 交互包（离线可用）
        bool useLocalSam = isCloud && InterlockedCompareExchange(&g_forceLocalSam, 0, 0) == 1 && !g_samUserName.empty();
        if (useLocalSam)
        {
            LogCp(L"GetSerialization: cloud account -> local SAM creds (email=%s sam=%s\\%s)", user.c_str(),
                  g_samDomainName.c_str(), g_samUserName.c_str());
            domain = g_samDomainName.empty() ? L"." : g_samDomainName;
            user = g_samUserName;
            isCloud = false;
        }

        // 1) 取认证包：云账户用 CloudAP，本地账户用 Negotiate
        ULONG ulAuthPackage = 0;
        HRESULT hr = isCloud ? GetCloudApAuthPackage(&ulAuthPackage) : GetNegotiateAuthPackage(&ulAuthPackage);
        if (FAILED(hr))
        {
            LogCp(L"GetSerialization: lookup auth package failed (%s) hr=0x%08X", isCloud ? L"CloudAP" : L"Negotiate", hr);
            if (isCloud) { hr = GetNegotiateAuthPackage(&ulAuthPackage); isCloud = false; }
            if (FAILED(hr)) { LogCp(L"GetSerialization: GetNegotiateAuthPackage failed hr=0x%08X", hr); return hr; }
        }

        // 2) 打包凭据（密码先用 CredProtect 加密，与系统自带 CP 一致）
        PWSTR pwdProtected = nullptr;
        hr = ProtectPassword(_password.c_str(), _cpus, &pwdProtected);
        if (FAILED(hr)) { LogCp(L"GetSerialization: ProtectPassword failed hr=0x%08X", hr); return hr; }
        BYTE* rgb = nullptr; DWORD cb = 0;
        if (isCloud)
        {
            // Win11 云账户：Kerberos 交互式包（MicrosoftAccount\...）在 MSA 上会返回 0xC000006D/0，
            // 改用 SEC_WINNT_AUTH_IDENTITY_EX2 + CloudAP。
            hr = PackCloudIdentity(domain.c_str(), user.c_str(), pwdProtected, &rgb, &cb);
            CoTaskMemFree(pwdProtected);
            if (FAILED(hr)) { LogCp(L"GetSerialization: PackCloudIdentity failed hr=0x%08X", hr); return hr; }
            const SEC_WINNT_AUTH_IDENTITY_EX2* ex2 = reinterpret_cast<const SEC_WINNT_AUTH_IDENTITY_EX2*>(rgb);
            LogCp(L"GetSerialization: CLOUD EX2 domain=%s user=%s cpus=%d authPkg=%lu ver=0x%X hdr=%u total=%u packLen=%u flags=0x%X cb=%lu",
                  domain.c_str(), user.c_str(), (int)_cpus, ulAuthPackage, (unsigned)ex2->Version,
                  (unsigned)ex2->cbHeaderLength, (unsigned)ex2->cbStructureLength,
                  (unsigned)ex2->PackedCredentialsLength, (unsigned)ex2->Flags, cb);
        }
        else
        {
            hr = PackKerbUnlockLogon(domain.c_str(), user.c_str(), pwdProtected, _cpus, &rgb, &cb);
            CoTaskMemFree(pwdProtected);
            if (FAILED(hr)) { LogCp(L"GetSerialization: PackKerbUnlockLogon failed hr=0x%08X", hr); return hr; }
            LogCp(L"GetSerialization: domain=%s user=%s cpus=%d msgType=%lu cb=%lu", domain.c_str(), user.c_str(),
                  (int)_cpus, (unsigned long)((KERB_INTERACTIVE_LOGON*)rgb)->MessageType, cb);
        }

        pcpcs->rgbSerialization = rgb;
        pcpcs->cbSerialization = cb;
        pcpcs->ulAuthenticationPackage = ulAuthPackage;
        pcpcs->clsidCredentialProvider = CLSID_PhigrOSCredentialProvider;
        *pcpgsr = CPGSR_RETURN_CREDENTIAL_FINISHED;
        return S_OK;
    }

    IFACEMETHODIMP ReportResult(NTSTATUS ntsStatus, NTSTATUS ntsSubstatus,
                                PWSTR* ppwszOptionalStatusText,
                                CREDENTIAL_PROVIDER_STATUS_ICON* pcpsiOptionalStatusIcon)
    {
        if (ppwszOptionalStatusText) *ppwszOptionalStatusText = nullptr;
        if (pcpsiOptionalStatusIcon) *pcpsiOptionalStatusIcon = CPSI_NONE;
        LogCp(L"ReportResult: ntsStatus=0x%08X ntsSubstatus=0x%08X", (unsigned)ntsStatus, (unsigned)ntsSubstatus);
        _pendingAutoLogon = false;
        InterlockedExchange(&g_verifyBusy, 0);   // 预校验占用释放，允许下一次 submit
        InterlockedExchange(&g_reportStatus, (LONG)ntsStatus);
        InterlockedIncrement(&g_reportSeq);      // 通知正在等待的 PIN 注入线程：原生结果已出
        // 异步写管道，最多等 600ms：避免宿主(CEF)卡住时 WriteFile 阻塞 LogonUI 线程、
        // 把"欢迎"界面拖上几分钟（14:20 实测卡了 2 分 11 秒）
        HANDLE t = CreateThread(nullptr, 0, VerdictSendThread, (LPVOID)(ntsStatus == 0 ? 1 : 0), 0, nullptr);
        if (t) { WaitForSingleObject(t, 600); CloseHandle(t); }
        if (ntsStatus == 0)
        {
            // 登录成功：留约 0.9s 让页面播正确音效 + 渐隐
            Sleep(900);
            SchedulePinProviderRestore();   // PIN 模式下确保下次锁屏默认选中 PIN（防止被写回本 CP）
        }
        return S_OK;
    }

private:
    LONG _cRef;
    CREDENTIAL_PROVIDER_USAGE_SCENARIO _cpus = CPUS_LOGON;
    bool _pendingAutoLogon = false;
    std::wstring _password;
    std::wstring _username;
    Microsoft::WRL::ComPtr<ICredentialProviderCredentialEvents> _pcpce;
};

// ---------------------------------------------------------------------------
// 与 CEF 宿主 phigr_ui.exe 的命名管道桥
//   宿主 -> CP : "PHIGR {"type":"submit","password":"..."}" / "PHIGR {"type":"event","name":"..."}"
//   CP -> 宿主 : "VERDICT wrong" / "VERDICT accept"
static CRITICAL_SECTION g_pipeWriteCs;
static bool g_pipeWriteCsInit = false;
static HANDLE g_pipeSrv = INVALID_HANDLE_VALUE;
static HWND g_bridgeWnd = nullptr;
static volatile LONG g_bridgeStarted = 0;
static PhigrOSCredential* g_activeCred = nullptr;
static ICredentialProviderEvents* g_pcpe = nullptr;
static UINT_PTR g_adviseCtx = 0;

static void UniToU8(const std::wstring& w, std::string& out)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    out.resize(n > 0 ? n : 0);
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
}
static std::wstring U8ToUni(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring out(n > 0 ? n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n);
    return out;
}

// 日志脱敏：绝不把 "password":"..." / "pin":"..." 的明文写入 cp.log（保留其余字段便于排查）
static std::wstring RedactSensitiveForLog(const std::wstring& s)
{
    std::wstring out = s;
    const wchar_t* keys[2] = { L"\"password\"", L"\"pin\"" };
    for (int ki = 0; ki < 2; ++ki)
    {
        size_t k = out.find(keys[ki], 0);
        while (k != std::wstring::npos)
        {
            size_t colon = out.find(L':', k + wcslen(keys[ki]));
            if (colon == std::wstring::npos) break;
            size_t q1 = out.find(L'"', colon + 1);
            if (q1 == std::wstring::npos) break;
            size_t i = q1 + 1;
            bool esc = false;
            for (; i < out.size(); ++i)
            {
                wchar_t c = out[i];
                if (esc) { esc = false; continue; }
                if (c == L'\\') { esc = true; continue; }
                if (c == L'"') break;
            }
            if (i >= out.size()) break;
            out = out.substr(0, q1 + 1) + L"***" + out.substr(i);
            k = out.find(keys[ki], i + 3);
        }
    }
    return out;
}

// 注意：管道句柄现在是 FILE_FLAG_OVERLAPPED（异步），读线程挂起的 ReadFile 不会再堵住这里的 WriteFile。
// （2026-12-22：宿主卡死的根因就是“同步句柄上 读线程阻塞式 ReadFile + 其他线程 WriteFile 串行互斥”。）
static void BridgeWriteLine(const std::wstring& line)
{
    if (!g_pipeWriteCsInit) return;
    EnterCriticalSection(&g_pipeWriteCs);
    if (g_pipeSrv != INVALID_HANDLE_VALUE && g_pipeSrv != nullptr)
    {
        std::string u8; UniToU8(line + L"\n", u8);
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED ov = {}; ov.hEvent = ev;
        DWORD w = 0;
        BOOL ok = WriteFile(g_pipeSrv, u8.data(), (DWORD)u8.size(), nullptr, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING)
        {
            if (WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0) ok = GetOverlappedResult(g_pipeSrv, &ov, &w, FALSE);
            else { CancelIoEx(g_pipeSrv, &ov); GetOverlappedResult(g_pipeSrv, &ov, &w, TRUE); ok = FALSE; }
        }
        else if (ok) { ok = GetOverlappedResult(g_pipeSrv, &ov, &w, TRUE); }
        CloseHandle(ev);
        std::wstring logLine = RedactSensitiveForLog(line);
        LogCp(L"Bridge: ->host %s%s", logLine.c_str(), ok ? L"" : L" (WRITE FAIL)");
    }
    else LogCp(L"Bridge: no host connected, drop %s", RedactSensitiveForLog(line).c_str());
    LeaveCriticalSection(&g_pipeWriteCs);
}

// ===================== v39 PIN 兼容实验：向隐藏的原生 LogonUI 模拟键入 =====================
// 路线：自定义界面保持置顶可见并收集 PIN；CP 通知宿主暂停抢焦点并交出前台，然后把
// 自己进程（LogonUI.exe）的普通窗口设为前台，用 SendInput 注入 PIN 字符 + 回车，让系统
// 原生 Windows Hello PIN 凭据提供程序完成真正的验证。全程不退出/不露出原生界面。
struct PinWinEnumCtx { DWORD pid; HWND best; LONG area; };

static BOOL CALLBACK EnumPinTargetWindowsProc(HWND h, LPARAM lp)
{
    PinWinEnumCtx* c = (PinWinEnumCtx*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid != c->pid || !IsWindowVisible(h)) return TRUE;
    wchar_t cls[128] = { 0 };
    GetClassNameW(h, cls, 127);
    if (wcscmp(cls, L"PhigrOSInProcCoverWnd") == 0 || wcscmp(cls, L"PhigrOSBridgeWndClass") == 0) return TRUE;
    RECT rc = {};
    if (!GetWindowRect(h, &rc)) return TRUE;
    LONG w = rc.right - rc.left, hh = rc.bottom - rc.top;
    LONG area = (w > 0 && hh > 0) ? w * hh : 0;
    LogCp(L"PinInject: cand hwnd=%p cls=%s rect=%ld,%ld %ldx%ld area=%ld", h, cls, rc.left, rc.top, w, hh, area);
    if (area > c->area)
    {
        c->area = area;
        c->best = h;
    }
    return TRUE;
}

static HWND FindLogonUIWindowForPin()
{
    PinWinEnumCtx ctx = {};
    ctx.pid = GetCurrentProcessId();
    EnumWindows(EnumPinTargetWindowsProc, (LPARAM)&ctx);
    return ctx.best;
}

static void PinSendUnicode(wchar_t ch)
{
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wScan = (WORD)ch;
    in[0].ki.dwFlags = KEYEVENTF_UNICODE;
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

static void PinSendVk(WORD vk)
{
    INPUT in[2] = {};
    in[0].type = INPUT_KEYBOARD;
    in[0].ki.wVk = vk;
    in[0].ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    in[1] = in[0];
    in[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, in, sizeof(INPUT));
}

// 一次 SendInput 批量送入：Ctrl+A 全选 + 8 个 Backspace 清空 + PIN 每个字符的 Unicode down/up。
// 不再逐字符 Sleep，原生 LogonUI 会按队列顺序处理；Windows Hello PIN 框在最后一位输入后自动提交，
// 因此默认不附带回车（回车留到 250ms 后仍未触发校验时再补发，兼容需要回车的密码框）。
static void PinSendClearAndPinBatch(const std::wstring& pin)
{
    std::vector<INPUT> v;
    v.reserve(16 + pin.size() * 2);
    auto addVk = [&](WORD vk) {
        INPUT a = {};
        a.type = INPUT_KEYBOARD;
        a.ki.wVk = vk;
        a.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        v.push_back(a);
        a.ki.dwFlags = KEYEVENTF_KEYUP;
        v.push_back(a);
    };
    // Ctrl+A
    INPUT ctrl = {}; ctrl.type = INPUT_KEYBOARD; ctrl.ki.wVk = VK_CONTROL;
    v.push_back(ctrl);
    addVk('A');
    ctrl.ki.dwFlags = KEYEVENTF_KEYUP;
    v.push_back(ctrl);
    for (int i = 0; i < 8; ++i) addVk(VK_BACK);
    for (wchar_t ch : pin)
    {
        INPUT a = {};
        a.type = INPUT_KEYBOARD;
        a.ki.wScan = (WORD)ch;
        a.ki.dwFlags = KEYEVENTF_UNICODE;
        v.push_back(a);
        a.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        v.push_back(a);
    }
    if (!v.empty()) SendInput((UINT)v.size(), v.data(), sizeof(INPUT));
}

static std::wstring WindowClassOf(HWND h)
{
    if (!h) return L"(null)";
    wchar_t cls[128] = { 0 };
    GetClassNameW(h, cls, 127);
    return cls;
}

static const wchar_t* kPinProviderClsid = L"{D6886603-9D2F-4EB2-B667-1971041FA96B}";   // Windows Hello PIN（NGC Credential Provider）

// 把 LogonUI 默认登录提供程序设为 Windows Hello PIN（NGC）。底层 LogonUI 默认选中的凭据必须是 PIN，
// 我们注入的 PIN 才会进原生 PIN 框；默认若是本 CP 自己的密码框，PIN 会被当密码打包提交（必然失败）。
// Windows 10/11 对已登录过的用户磁贴读 UserTile\<SID>；同时写根键 LastLoggedOnProvider 和 SessionData\<会话>。
static void SetLastLogonProviderToPin()
{
    const wchar_t* kLogonUi = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\LogonUI";
    {
        HKEY hk = nullptr;
        LONG r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, kLogonUi, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hk, nullptr);
        if (r == ERROR_SUCCESS)
        {
            LONG r2 = RegSetValueExW(hk, L"LastLoggedOnProvider", 0, REG_SZ,
                (const BYTE*)kPinProviderClsid, (DWORD)((wcslen(kPinProviderClsid) + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
            LogCp(L"PinProvider: root LastLoggedOnProvider -> NGC r=%ld", r2);
        }
        else LogCp(L"PinProvider: open LogonUI failed r=%ld", r);
    }
    if (!g_userSidString.empty())
    {
        HKEY hk = nullptr;
        LONG r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, (std::wstring(kLogonUi) + L"\\UserTile").c_str(), 0, nullptr, 0,
            KEY_SET_VALUE, nullptr, &hk, nullptr);
        if (r == ERROR_SUCCESS)
        {
            LONG r2 = RegSetValueExW(hk, g_userSidString.c_str(), 0, REG_SZ,
                (const BYTE*)kPinProviderClsid, (DWORD)((wcslen(kPinProviderClsid) + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
            LogCp(L"PinProvider: UserTile[%s] -> NGC r=%ld", g_userSidString.c_str(), r2);
        }
        else LogCp(L"PinProvider: open UserTile failed r=%ld", r);
    }
    {
        DWORD sid = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &sid);
        wchar_t sub[64] = { 0 };
        _snwprintf_s(sub, _TRUNCATE, L"%s\\SessionData\\%lu", kLogonUi, sid);
        HKEY hk = nullptr;
        LONG r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, sub, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &hk, nullptr);
        if (r == ERROR_SUCCESS)
        {
            LONG r2 = RegSetValueExW(hk, L"LastLoggedOnProvider", 0, REG_SZ,
                (const BYTE*)kPinProviderClsid, (DWORD)((wcslen(kPinProviderClsid) + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
            LogCp(L"PinProvider: SessionData[%lu] LastLoggedOnProvider -> NGC r=%ld", sid, r2);
        }
        else LogCp(L"PinProvider: open SessionData failed r=%ld", r);
    }
}

static DWORD WINAPI PinProviderRestoreThread(LPVOID)
{
    Sleep(3000);   // 等 LogonUI 完成本次登录并写完它自己的 LastLoggedOnProvider，再改回 NGC 供下次锁屏默认选中 PIN
    SetLastLogonProviderToPin();
    return 0;
}

// 成功登录后（无论密码还是 PIN）延迟把下次默认提供程序恢复成 NGC PIN；仅 login.pinMode=on 时调用
static void SchedulePinProviderRestore()
{
    PhigrConfig cfg = LoadRuntimeConfig();
    if (cfg.pinMode != L"on") return;
    HANDLE t = CreateThread(nullptr, 0, PinProviderRestoreThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

// v39 失败通报：原生 LogonUI 的 PIN 输错不会回调本 CP，但会写一条安全日志 4625（登录类型 2、失败帐户=当前用户），
// 本机实测注入后约 370ms 出现；正确 PIN 不产生 4625。CP 跑在 SYSTEM 的 LogonUI 进程里可直接查 Security 通道。
// 注意：若系统关闭了“审核登录失败”（部分家庭版/精简系统），查询无结果时仍回退到超时判错。
static bool EnableSecurityPrivilege()
{
    static volatile LONG s_done = 0;
    if (InterlockedCompareExchange(&s_done, 1, 0) != 0) return true;
    HANDLE hTok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &hTok)) return false;
    LUID luid = {};
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, SE_SECURITY_NAME, &luid))
    {
        TOKEN_PRIVILEGES tp = {};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        ok = AdjustTokenPrivileges(hTok, FALSE, &tp, sizeof(tp), nullptr, nullptr) && GetLastError() == ERROR_SUCCESS;
    }
    CloseHandle(hTok);
    LogCp(L"WrongEvt: enable SeSecurityPrivilege=%d", (int)ok);
    return ok;
}

// 本机 Windows SDK 缺 wevtapi.h，这里动态取 wevtapi.dll 的四个导出（避免依赖 SDK 头/导入库）
typedef HANDLE (WINAPI *PFN_EvtQuery)(HANDLE, LPCWSTR, LPCWSTR, DWORD);
typedef BOOL   (WINAPI *PFN_EvtNext)(HANDLE, DWORD, HANDLE*, DWORD, DWORD, DWORD*);
typedef BOOL   (WINAPI *PFN_EvtRender)(HANDLE, HANDLE, DWORD, DWORD, LPVOID, DWORD*, DWORD*);
typedef BOOL   (WINAPI *PFN_EvtClose)(HANDLE);
static PFN_EvtQuery  pEvtQuery = nullptr;
static PFN_EvtNext   pEvtNext = nullptr;
static PFN_EvtRender pEvtRender = nullptr;
static PFN_EvtClose  pEvtClose = nullptr;
static bool LoadEvtApi()
{
    static volatile LONG s_state = 0;   // 0=未加载 1=加载中 2=ok -1=失败
    if (InterlockedCompareExchange(&s_state, 0, 0) == 2) return true;
    if (InterlockedCompareExchange(&s_state, 0, 0) == -1) return false;
    if (InterlockedCompareExchange(&s_state, 1, 0) != 0)
    {
        for (int i = 0; i < 100 && InterlockedCompareExchange(&s_state, 0, 0) == 1; ++i) Sleep(5);
        return InterlockedCompareExchange(&s_state, 0, 0) == 2;
    }
    HMODULE h = LoadLibraryW(L"wevtapi.dll");
    bool ok = false;
    if (h)
    {
        pEvtQuery  = (PFN_EvtQuery)GetProcAddress(h, "EvtQuery");
        pEvtNext   = (PFN_EvtNext)GetProcAddress(h, "EvtNext");
        pEvtRender = (PFN_EvtRender)GetProcAddress(h, "EvtRender");
        pEvtClose  = (PFN_EvtClose)GetProcAddress(h, "EvtClose");
        ok = pEvtQuery && pEvtNext && pEvtRender && pEvtClose;
    }
    InterlockedExchange(&s_state, ok ? 2 : -1);
    return ok;
}
static const DWORD kEvtQueryChannelPath = 0x1;
static const DWORD kEvtQueryReverseDirection = 0x200;
static const DWORD kEvtRenderEventXml = 1;

static ULONGLONG FileTimeToU64(const FILETIME& ft)
{
    return ((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
}

// 在 XML 里找 <Data Name='xxx'>value</Data>（' 或 " 都兼容）
static std::wstring XmlDataValue(const std::wstring& xml, const wchar_t* name)
{
    std::wstring key = std::wstring(L"Name='") + name + L"'";
    size_t p = xml.find(key);
    if (p == std::wstring::npos)
    {
        key = std::wstring(L"Name=\"") + name + L"\"";
        p = xml.find(key);
    }
    if (p == std::wstring::npos) return L"";
    p = xml.find(L'>', p);
    if (p == std::wstring::npos) return L"";
    ++p;
    size_t e = xml.find(L'<', p);
    if (e == std::wstring::npos) return L"";
    return xml.substr(p, e - p);
}

static bool XmlEventTime(const std::wstring& xml, ULONGLONG& outFt)
{
    size_t p = xml.find(L"SystemTime=");
    if (p == std::wstring::npos) return false;
    p = xml.find_first_of(L"'\"", p);
    if (p == std::wstring::npos) return false;
    const wchar_t* s = xml.c_str() + p + 1;
    int Y = 0, M = 0, D = 0, h = 0, m = 0, sec = 0;
    if (swscanf_s(s, L"%4d-%2d-%2dT%2d:%2d:%2d", &Y, &M, &D, &h, &m, &sec) != 6) return false;
    SYSTEMTIME st = {};
    st.wYear = (WORD)Y; st.wMonth = (WORD)M; st.wDay = (WORD)D;
    st.wHour = (WORD)h; st.wMinute = (WORD)m; st.wSecond = (WORD)sec;
    FILETIME ft = {};
    if (!SystemTimeToFileTime(&st, &ft)) return false;
    ULONGLONG out = FileTimeToU64(ft);
    // 解析小数秒（如 .7581234Z），避免丢掉毫秒后靠 1s 容差误配上一次的事件
    const wchar_t* dot = s + 19;   // "YYYY-MM-DDThh:mm:ss" 共 19 字符
    if (*dot == L'.')
    {
        ++dot;
        ULONGLONG frac = 0;
        int digits = 0;
        while (digits < 7 && dot[digits] >= L'0' && dot[digits] <= L'9')
        {
            frac = frac * 10 + (ULONGLONG)(dot[digits] - L'0');
            ++digits;
        }
        while (digits < 7) { frac *= 10; ++digits; }
        out += frac;   // 1 个 100ns 单位
    }
    outFt = out;
    return true;
}

// 事件里的用户匹配：本地用户直接比名字；MSA/微软账户再兼容本地 SAM 名、去域前缀（MicrosoftAccount\email）
// 以及 4624 里的真实用户 SID（失败事件 4625 的 TargetUserSid 常为 S-1-0-0，按名字匹配）
static bool EventUserMatches(const std::wstring& xml, const std::wstring& curUser)
{
    std::wstring target = XmlDataValue(xml, L"TargetUserName");
    std::wstring sid = XmlDataValue(xml, L"TargetUserSid");
    auto eq = [](const std::wstring& a, const std::wstring& b) {
        return !a.empty() && !b.empty() && _wcsicmp(a.c_str(), b.c_str()) == 0;
    };
    auto stripDomain = [](const std::wstring& s) {
        size_t p = s.find_last_of(L'\\');
        return p == std::wstring::npos ? s : s.substr(p + 1);
    };
    if (curUser.empty() && g_userName.empty() && g_samUserName.empty()) return true;
    if (eq(target, curUser) || eq(target, g_userName) || eq(target, g_samUserName)) return true;
    std::wstring t2 = stripDomain(target);
    if (!t2.empty() &&
        (eq(t2, stripDomain(curUser)) || eq(t2, stripDomain(g_userName)) ||
         eq(t2, g_samUserName) || eq(t2, stripDomain(g_qualifiedUserName))))
        return true;
    if (!g_userSidString.empty() && eq(sid, g_userSidString)) return true;
    return false;
}

static bool SecurityLogHasCredEventSince(ULONGLONG startFt, const std::wstring& user, DWORD eventId)
{
    if (!LoadEvtApi()) return false;
    EnableSecurityPrivilege();
    wchar_t qs[96] = { 0 };
    _snwprintf_s(qs, _TRUNCATE, L"*[System[(EventID=%lu)]]", (unsigned long)eventId);
    HANDLE q = pEvtQuery(nullptr, L"Security", qs,
                         kEvtQueryChannelPath | kEvtQueryReverseDirection);
    if (!q) return false;
    bool found = false;
    HANDLE evs[16];
    DWORD got = 0;
    // 只回看近期最多 64 条 4625，足够覆盖本次注入时刻
    for (int batch = 0; batch < 4 && !found; ++batch)
    {
        if (!pEvtNext(q, 16, evs, 0, 0, &got) || got == 0) break;
        for (DWORD i = 0; i < got && !found; ++i)
        {
            DWORD used = 0, props = 0;
            pEvtRender(nullptr, evs[i], kEvtRenderEventXml, 0, nullptr, &used, &props);
            std::wstring xml;
            if (used > 0)
            {
                xml.resize(used / sizeof(wchar_t) + 2);
                if (pEvtRender(nullptr, evs[i], kEvtRenderEventXml, (DWORD)(xml.size() * sizeof(wchar_t)),
                               &xml[0], &used, &props))
                    xml.resize(wcslen(xml.c_str()));
                else
                    xml.clear();
            }
            ULONGLONG ft = 0;
            if (!xml.empty() && XmlEventTime(xml, ft))
            {
                const ULONGLONG kSlack = 500000ULL;   // 50ms 时钟容差（已解析小数秒，不再用 1s）
                if (ft + kSlack < startFt) { batch = 99; break; }   // 早于注入时刻：后面的更旧，停
                if (ft + kSlack >= startFt)
                {
                    std::wstring logonType = XmlDataValue(xml, L"LogonType");
                    if (logonType == L"2" && EventUserMatches(xml, user))
                        found = true;
                }
            }
        }
        for (DWORD i = 0; i < got; ++i) pEvtClose(evs[i]);
        if (got < 16) break;
    }
    pEvtClose(q);
    return found;
}

static DWORD WINAPI PinInjectThread(LPVOID p)
{
    std::wstring pin;
    if (p)
    {
        pin = *(std::wstring*)p;
        delete (std::wstring*)p;
    }
    if (InterlockedCompareExchange(&g_pinInjectBusy, 1, 0) != 0)
    {
        LogCp(L"PinInject: busy, ignore duplicate request");
        return 0;
    }
    if (!g_pinHostReadyEvt) g_pinHostReadyEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (g_pinHostReadyEvt) ResetEvent(g_pinHostReadyEvt);
    if (pin.empty())
    {
        LogCp(L"PinInject: empty pin -> VERDICT wrong");
        BridgeWriteLine(L"VERDICT wrong");
        InterlockedExchange(&g_pinInjectBusy, 0);
        return 0;
    }
    PhigrConfig cfgTo = LoadRuntimeConfig();
    // v39 失败判定：收到安全日志 4625（原生明确报错）立刻判错；收不到（审核关闭/事件迟到）才等满兜底超时（默认 10s）。
    int timeoutMs = cfgTo.pinWrongTimeoutMs;
    if (timeoutMs < 50) timeoutMs = 50;
    if (timeoutMs > 30000) timeoutMs = 30000;
    int iters = (timeoutMs + 24) / 25;
    if (iters < 2) iters = 2;
    int enterMs = cfgTo.pinWrongTimeoutMs; if (enterMs < 50) enterMs = 50; if (enterMs > 300) enterMs = 300;
    int enterAt = ((enterMs + 24) / 25) / 2; if (enterAt < 1) enterAt = 1;
    // 约一半（≤300ms 内取半，约 150ms）无动静则补发回车兜底；不跟着 10s 超时拖
    LogCp(L"PinInject: start len=%u (value not logged) wrongTimeout=%dms iters=%d enterAt=%d", (unsigned)pin.size(), timeoutMs, iters, enterAt);
    BridgeWriteLine(L"PIN_PREPARE");
    DWORD ack = g_pinHostReadyEvt ? WaitForSingleObject(g_pinHostReadyEvt, 1500) : WAIT_FAILED;
    LogCp(L"PinInject: host prepare ack=%s", ack == WAIT_OBJECT_0 ? L"ok" : L"timeout");
    Sleep(20);

    HWND target = FindLogonUIWindowForPin();
    LogCp(L"PinInject: target hwnd=%p cls=%s", target, WindowClassOf(target).c_str());
    BOOL fgOk = FALSE;
    if (target)
    {
        BringWindowToTop(target);
        SetWindowPos(target, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        fgOk = SetForegroundWindow(target);
        Sleep(60);
    }
    HWND fg = GetForegroundWindow();
    GUITHREADINFO gti = {};
    gti.cbSize = sizeof(gti);
    if (fg)
    {
        DWORD fgPid = 0;
        DWORD fgTid = GetWindowThreadProcessId(fg, &fgPid);
        (void)fgPid;
        GetGUIThreadInfo(fgTid, &gti);
    }
    LogCp(L"PinInject: setfg=%d fg=%p cls=%s focus=%p focusCls=%s targetFg=%d",
          (int)fgOk, fg, WindowClassOf(fg).c_str(), gti.hwndFocus, WindowClassOf(gti.hwndFocus).c_str(),
          (target && fg == target) ? 1 : 0);

    if (!target || fg != target)
    {
        // 没能把 LogonUI 提到前台 -> 不盲目注入按键（否则可能打进自定义宿主），直接回错误并恢复宿主焦点
        LogCp(L"PinInject: target not foreground -> abort");
        BridgeWriteLine(L"VERDICT wrong");
        if (g_dwProbePid) AllowSetForegroundWindow(g_dwProbePid);
        BridgeWriteLine(L"PIN_DONE");
        InterlockedExchange(&g_pinInjectBusy, 0);
        return 0;
    }

    // 上一次 PIN 失败后原生 LogonUI 可能停在“PIN incorrect / 确定”确认态：
    // 先发空格激活可能聚焦的“确定”按钮（若焦点仍在 PIN 框，只会输入一个空格，随后批量清空会删掉）。
    if (InterlockedCompareExchange(&g_pinLastAttemptFailed, 0, 0) != 0)
    {
        PinSendVk(VK_SPACE);
        Sleep(100);
        LogCp(L"PinInject: retry after previous failure -> sent dismiss key");
    }

    // 清空残留 + 整串 PIN 一次性批量 SendInput（约几毫秒，不再逐字符等待）
    InterlockedExchange(&g_pinUnadviseSeen, 0);
    InterlockedExchange(&g_pinAwaitingLate, 0);
    ULONGLONG injectFt = 0;
    GetSystemTimeAsFileTime((FILETIME*)&injectFt);
    PinSendClearAndPinBatch(pin);
    InterlockedExchange64(&g_pinInjectedTick, (LONG64)GetTickCount64());
    LogCp(L"PinInject: batch sent %u chars (cleared first)", (unsigned)pin.size());
    LONG seq0 = InterlockedCompareExchange(&g_reportSeq, 0, 0);

    // 等待原生校验结果：
    //   - 原生 PIN 框在最后一位输入后自动提交，通常 50~150ms 内 UnAdvise(g_pcpe=NULL) 即成功；
    //   - 若 250ms 后仍无任何动静（底层是需回车的密码框），补发一次回车再继续等；
    //   - 若 ReportResult 很快回来 → 立刻采用状态；最长 300ms 判错（原生 PIN 错误没有回传信号，靠超时）。
    //     正确 PIN 本机实测在 batch 送入后约 200~300ms 内触发 UnAdvise；300ms 兼顾快速反馈与慢机成功耗时。
    bool unlocked = false, reportSeen = false;
    LONG reportStatus = -1;
    bool enterSent = false;
    bool wrongEvt = false;
    bool successEvt = false;
    ULONGLONG wrongEvtTick = 0, successEvtTick = 0;
    std::wstring curUser = g_userName.empty() ? ReadDefaultUserName() : g_userName;
    for (int i = 0; i < iters; ++i)
    {
        Sleep(25);
        LONG sq = InterlockedCompareExchange(&g_reportSeq, 0, 0);
        if (sq != seq0)
        {
            reportSeen = true;
            reportStatus = InterlockedCompareExchange(&g_reportStatus, 0, 0);
            unlocked = (reportStatus == 0);
            break;
        }
        if (InterlockedCompareExchange(&g_pinUnadviseSeen, 0, 0) || !g_pcpe) { unlocked = true; break; }
        // 成功/失败通报：错误 PIN 写 4625（实测约 +370ms），正确 PIN 写 4624（实测约 +116ms，
        // 远早于 LogonUI 的 UnAdvise——重启/冷登录时 UnAdvise 会拖到欢迎页结束 10~17s 才来）。
        if (i >= 3 && (i % 2 == 0))
        {
            if (SecurityLogHasCredEventSince(injectFt, curUser, 4624))
            {
                unlocked = true;
                successEvt = true;
                successEvtTick = GetTickCount64() - g_pinInjectedTick;
                break;
            }
            if (SecurityLogHasCredEventSince(injectFt, curUser, 4625))
            {
                wrongEvt = true;
                wrongEvtTick = GetTickCount64() - g_pinInjectedTick;
                break;
            }
        }
        if (!enterSent && i >= enterAt)   // 约一半超时时间仍无结果 -> 补回车兜底
        {
            PinSendVk(VK_RETURN);
            enterSent = true;
            LogCp(L"PinInject: no auto-submit after ~%dms -> sent Enter fallback", (i + 1) * 25);
        }
    }
    if (!unlocked && (InterlockedCompareExchange(&g_pinUnadviseSeen, 0, 0) || !g_pcpe)) unlocked = true;
    // 到超时时间即将先回 wrong（默认 300ms，可由 login.pinWrongTimeoutMs 调整）：置位“等待迟到成功”，之后若 UnAdvise 才到由 UnAdvise 补发 VERDICT accept
    if (successEvt) LogCp(L"PinInject: success confirmed by Security 4624 at ~%llums", successEvtTick);
    if (!unlocked && wrongEvt) { InterlockedExchange(&g_pinAwaitingLate, 0); LogCp(L"PinInject: wrong confirmed by Security 4625 at ~%llums", wrongEvtTick); }
    else if (!unlocked) InterlockedExchange(&g_pinAwaitingLate, 1);
    else InterlockedExchange(&g_pinAwaitingLate, 0);
    LogCp(L"PinInject: result reportSeen=%d status=0x%08X unlocked=%d successEvt=%d wrongEvt=%d pcpe=%p%s",
          (int)reportSeen, (unsigned)reportStatus, (int)unlocked, (int)successEvt, (int)wrongEvt, g_pcpe,
          (reportSeen ? L" (handled by our own CP credential field, NOT native PIN tile)" : L""));
    InterlockedExchange(&g_pinLastAttemptFailed, unlocked ? 0 : 1);
    if (reportSeen)
    {
        // ReportResult 线程已经给宿主发过 VERDICT wrong/accept，这里不再重复发
        if (unlocked) { InterlockedExchange(&g_lastAcceptTick, (LONG)GetTickCount()); SchedulePinProviderRestore(); }
    }
    else if (unlocked)
    {
        // 原生 PIN 验证成功但本 CP 没收到 ReportResult：通知页面走 accept 流程（淡出 + 开屏），宿主进入欢迎覆盖模式
        InterlockedExchange(&g_lastAcceptTick, (LONG)GetTickCount());
        BridgeWriteLine(L"VERDICT accept");
        SchedulePinProviderRestore();
    }
    else
    {
        BridgeWriteLine(L"VERDICT wrong");
    }
    // 刚才是 LogonUI 前台、宿主不在前台：借 CP（跑在 LogonUI 进程内）的权限显式允许宿主把自己的窗口设回前台，
    // 否则重启/注销后的冷登录里宿主 SetForegroundWindow 会被前台锁拒绝，必须鼠标点一下才能重新输入。
    if (g_dwProbePid) AllowSetForegroundWindow(g_dwProbePid);
    BridgeWriteLine(L"PIN_DONE");
    InterlockedExchange(&g_pinInjectBusy, 0);
    return 0;
}

static std::wstring JsonGetString(const std::wstring& s, const wchar_t* key)
{
    std::wstring k = std::wstring(L"\"") + key + L"\"";
    size_t p = s.find(k);
    if (p == std::wstring::npos) return L"";
    p += k.size();
    while (p < s.size() && s[p] != L':') ++p;
    if (p >= s.size()) return L"";
    ++p;
    while (p < s.size() && (s[p] == L' ' || s[p] == L'\t')) ++p;
    if (p >= s.size() || s[p] != L'"') return L"";
    ++p;
    std::wstring out;
    while (p < s.size() && s[p] != L'"')
    {
        wchar_t c = s[p++];
        if (c == L'\\' && p < s.size())
        {
            wchar_t e = s[p++];
            switch (e)
            {
            case L'"': out += L'"'; break;
            case L'\\': out += L'\\'; break;
            case L'/': out += L'/'; break;
            case L'b': out += L'\b'; break;
            case L'f': out += L'\f'; break;
            case L'n': out += L'\n'; break;
            case L'r': out += L'\r'; break;
            case L't': out += L'\t'; break;
            case L'u':
                if (p + 4 <= s.size()) { out += (wchar_t)wcstoul(s.substr(p, 4).c_str(), nullptr, 16); p += 4; }
                break;
            default: out += e; break;
            }
        }
        else out += c;
    }
    return out;
}

// 只在 UI 线程（LogonUI 主线程，BridgeWndProc）调用
static void CredSubmitPassword(const std::wstring& pwd)
{
    LogCp(L"CredSubmitPassword len=%u", (unsigned)pwd.size());
    if (!g_activeCred) { LogCp(L"CredSubmitPassword: no active credential"); return; }
    g_activeCred->SetPasswordFromUI(pwd);
    g_activeCred->SetPendingAutoLogon(true);
    if (g_pcpe) g_pcpe->CredentialsChanged(g_adviseCtx);
    else LogCp(L"CredSubmitPassword: provider not advised");
}

// ---------------------------------------------------------------------------
// 密码预校验（LogonUserW）+ 去重
// 背景（v28 日志 17:41:14）：错密码一旦送进 LogonUI → ReportResult 0xC000006D → LogonUI 进入“密码错误，请按确定”
// 的错误确认态：之后页面再 submit 只会走到 GetSerialization（cb=202）而不再触发 ReportResult → 无法直接重新输密码。
// 因此在把密码交给 LogonUI 之前，先在 CP 里用 LogonUserW 本地验证一遍：
//   - 错 → 直接回宿主 VERDICT wrong（页面走红闪/震动/TRY AGAIN 动画），LogonUI 完全不参与，不会进错误态；
//   - 对 → 再 CredSubmitPassword 交真实 Windows 校验（GetSerialization → ReportResult → accept），链路不变。
// ---------------------------------------------------------------------------
static void EnableTcbPrivilegeOnce()
{
    static volatile LONG done = 0;
    if (InterlockedCompareExchange(&done, 1, 0) != 0) return;
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
    {
        TOKEN_PRIVILEGES tp = {}; tp.PrivilegeCount = 1;
        if (LookupPrivilegeValueW(nullptr, SE_TCB_NAME, &tp.Privileges[0].Luid))
        {
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            BOOL ok = AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
            LogCp(L"PreVerify: enable SeTcbPrivilege ok=%d err=%lu", (int)ok, GetLastError());
        }
        CloseHandle(tok);
    }
}

static DWORD WINAPI PreVerifyThread(LPVOID param)
{
    std::wstring* pp = reinterpret_cast<std::wstring*>(param);
    std::wstring pwd = pp ? *pp : L"";
    delete pp;

    // 空密码也允许进入 Windows 校验（无密码账户必须能登录）；是否通过由 LogonUI 判定
    // 同一时刻只跑一个预校验；占用期间重复的 submit 直接丢弃（8s 未回调视为超时，允许重新提交）
    LONG busy = InterlockedCompareExchange(&g_verifyBusy, 0, 0);
    if (busy && (DWORD)(GetTickCount() - (DWORD)busy) < 8000)
    {
        LogCp(L"PreVerify: busy (a submit is in flight), drop duplicate");
        return 0;
    }
    InterlockedExchange(&g_verifyBusy, (LONG)GetTickCount());
    {
        DWORD la = (DWORD)InterlockedCompareExchange(&g_lastAcceptTick, 0, 0);
        if (la && (DWORD)(GetTickCount() - la) < 4000) { InterlockedExchange(&g_verifyBusy, 0); return 0; } // 刚 accept，别再送
        std::wstring qualified = g_qualifiedUserName;
        std::wstring user = g_userName.empty() ? ReadDefaultUserName() : g_userName;
        std::wstring pfDomain = L".";
        if (!qualified.empty()) {
            size_t pos = qualified.find_last_of(L'\\');
            if (pos != std::wstring::npos) {
                pfDomain = qualified.substr(0, pos);
                user = qualified.substr(pos + 1);
            } else {
                user = qualified;
            }
        }
        if (user.empty()) user = L".";
        // 云账户（MicrosoftAccount / AzureAD / UPN 邮箱）不能用 LogonUserW(user, L".", ...) 本地预校验：
        // Win11 上对 MSA 会固定返回 1326（用户名或密码错误），把正确密码误判成 VERDICT wrong。
        // 这类账户直接跳过本地预校验，交给 LogonUI / GetSerialization 走 Windows 原生校验。
        bool isCloud = (_wcsicmp(pfDomain.c_str(), L"MicrosoftAccount") == 0)
                    || (_wcsicmp(pfDomain.c_str(), L"AzureAD") == 0)
                    || (user.find(L'@') != std::wstring::npos);
        BOOL ok = FALSE;
        DWORD err = 0;
        InterlockedExchange(&g_forceLocalSam, 0);
        if (isCloud)
        {
            // Win11 MSA：在线身份 MicrosoftAccount\email 在本地有一个同 SID 的 SAM 账户（如 34345），
            // MSA 密码的离线缓存校验就是对这个 SAM 账户做 LogonUser。先试本地预校验：
            //   成功 → 后面 GetSerialization 改用本地 SAM 账户（域\用户名）+ Kerberos 交互包；
            //   密码错 → 直接判错，不送 LogonUI（避免进错误确认态）；
            //   没有 SAM 账户 / 非凭据类错误 → 回退 CloudAP EX2（需要联网）。
            if (!g_samUserName.empty())
            {
                EnableTcbPrivilegeOnce();
                HANDLE hTok = nullptr;
                const std::wstring& sd = g_samDomainName.empty() ? std::wstring(L".") : g_samDomainName;
                ULONGLONG t0 = GetTickCount64();
                ok = LogonUserW(g_samUserName.c_str(), sd.c_str(), pwd.c_str(), LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &hTok);
                err = ok ? 0 : GetLastError();
                if (hTok) CloseHandle(hTok);
                LogCp(L"PreVerify: cloud account local SAM user=%s domain=%s pwdLen=%u ok=%d err=%lu in %llums",
                      g_samUserName.c_str(), sd.c_str(), (unsigned)pwd.size(), (int)ok, err, GetTickCount64() - t0);
                if (ok)
                {
                    InterlockedExchange(&g_forceLocalSam, 1);
                    LogCp(L"PreVerify: cloud account -> local SAM path (cached MSA password)");
                }
                else if (err != ERROR_LOGON_FAILURE && err != ERROR_ACCOUNT_DISABLED && err != ERROR_ACCOUNT_LOCKED_OUT)
                {
                    LogCp(L"PreVerify: local SAM non-credential error %lu -> fallback CloudAP EX2", err);
                    ok = TRUE;
                }
            }
            else
            {
                ok = TRUE;
                LogCp(L"PreVerify: cloud account domain=%s user=%s (no local SAM mapping) -> skip local preverify, submit CloudAP EX2",
                      pfDomain.c_str(), user.c_str());
            }
        }
        else
        {
            // 空密码也先走 LogonUserW 预校验：
            //   - 无密码账户：空密码 LogonUser 成功 → 再提交给 LogonUI 完成登录；
            //   - 有密码账户却提交空密码：这里直接判错，绝不送进 LogonUI，避免 LogonUI 进入“密码错误请重试”确认态导致页面无法继续输入。
            EnableTcbPrivilegeOnce();
            HANDLE hTok = nullptr;
            ULONGLONG t0 = GetTickCount64();
            ok = LogonUserW(user.c_str(), L".", pwd.c_str(), LOGON32_LOGON_INTERACTIVE, LOGON32_PROVIDER_DEFAULT, &hTok);
            err = ok ? 0 : GetLastError();
            if (hTok) CloseHandle(hTok);
            LogCp(L"PreVerify: LogonUser(%s, pwdLen=%u) ok=%d err=%lu in %llums", user.c_str(), (unsigned)pwd.size(), (int)ok, err, GetTickCount64() - t0);
            // 仅当明确是“用户名或密码错误”类失败才直接判错；其它错误（权限/策略等）保守起见仍交 LogonUI 处理
            if (!ok && err != ERROR_LOGON_FAILURE && err != ERROR_ACCOUNT_DISABLED && err != ERROR_ACCOUNT_LOCKED_OUT)
            {
                LogCp(L"PreVerify: non-credential error %lu -> fallback to LogonUI submit", err);
                ok = TRUE;
            }
        }
        if (!ok)
        {
            InterlockedExchange(&g_verifyBusy, 0);
            BridgeWriteLine(L"VERDICT wrong");
            return 0;
        }
        if (g_bridgeWnd && IsWindow(g_bridgeWnd))
            PostMessageW(g_bridgeWnd, WM_APP + 1, 0, reinterpret_cast<LPARAM>(new std::wstring(L"SUBMIT\t" + pwd)));
        // g_verifyBusy 保持到 ReportResult（成功/失败）或 8s 超时再释放
    }
    return 0;
}

static LRESULT CALLBACK BridgeWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_APP + 1)
    {
        std::wstring* cmd = reinterpret_cast<std::wstring*>(lp);
        if (cmd)
        {
            if (cmd->compare(0, 7, L"SUBMIT\t") == 0) CredSubmitPassword(cmd->substr(7));
            delete cmd;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void BridgeOnHostLine(const std::wstring& line)
{
    LogCp(L"Bridge: <-host %s", RedactSensitiveForLog(line).c_str());
    if (line == L"BYENATIVE")
    {
        // 用户在地图页点「返回」：宿主发来后自杀，本次锁屏不再拉起（直到 UnAdvise 复位；下次 Win+L/注销是新 LogonUI 进程）
        InterlockedExchange(&g_exitToNative, 1);
        InterlockedExchange(&g_pinAwaitingLate, 0);
        UnlockCoverSignal(false);
        LogCp(L"Bridge: BYENATIVE -> exit to native LogonUI (suppress relaunch for this lock session)");
        return;
    }
    if (line == L"PIN_READY")
    {
        if (g_pinHostReadyEvt) SetEvent(g_pinHostReadyEvt);
        return;
    }
    if (line.compare(0, 6, L"PHIGR ") != 0) return;
    std::wstring json = line.substr(6);
    std::wstring type = JsonGetString(json, L"type");
    if (type == L"submit")
    {
        std::wstring pwd = JsonGetString(json, L"password");
        // 不再做时间窗去重：允许用户连续按 Enter 反复提交（每次独立按键都会得到反馈）；
        // 同一次点击/回车由页面侧保证只触发一次 submit。
        // 不直接把密码送进 LogonUI：先走 PreVerifyThread 本地预校验，错了不触发 LogonUI 错误确认态
        HANDLE vt = CreateThread(nullptr, 0, PreVerifyThread, new std::wstring(pwd), 0, nullptr);
        if (vt) CloseHandle(vt);
        else LogCp(L"Bridge: CreateThread(PreVerifyThread) failed err=%lu", GetLastError());
    }
    else if (type == L"pin")
    {
        std::wstring pin = JsonGetString(json, L"pin");
        PhigrConfig cfg = LoadRuntimeConfig();
        if (cfg.pinMode != L"on")
        {
            LogCp(L"Bridge: pin message ignored (login.pinMode=off)");
            BridgeWriteLine(L"VERDICT wrong");
            return;
        }
        HANDLE pt = CreateThread(nullptr, 0, PinInjectThread, new std::wstring(pin), 0, nullptr);
        if (pt) CloseHandle(pt);
        else LogCp(L"Bridge: CreateThread(PinInjectThread) failed err=%lu", GetLastError());
    }
    else if (type == L"event")
    {
        LogCp(L"Bridge: page event=%s", JsonGetString(json, L"name").c_str());
    }
    else if (type == L"host-ready")
    {
        InterlockedExchange(&g_retryCount, 0);   // 宿主页面已就绪，重置重拉计数
    }
    // host-ready: 宿主注入成功
}

static DWORD WINAPI BridgeThreadProc(LPVOID)
{
    while (true)
    {
        HANDLE h = CreateNamedPipeW(L"\\\\.\\pipe\\PhigrOSCP_UI",
                                    PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                    PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                    PIPE_UNLIMITED_INSTANCES, 8192, 8192, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            LogCp(L"Bridge: CreateNamedPipe failed err=%lu", GetLastError());
            Sleep(1000);
            continue;
        }
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED ov = {}; ov.hEvent = ev;
        BOOL ok = ConnectNamedPipe(h, &ov);
        if (!ok)
        {
            DWORD e = GetLastError();
            if (e == ERROR_IO_PENDING) { WaitForSingleObject(ev, INFINITE); DWORD dummy = 0; ok = GetOverlappedResult(h, &ov, &dummy, FALSE); }
            else if (e == ERROR_PIPE_CONNECTED) ok = TRUE;
        }
        if (!ok) { CloseHandle(ev); CloseHandle(h); Sleep(200); continue; }
        EnterCriticalSection(&g_pipeWriteCs); g_pipeSrv = h; LeaveCriticalSection(&g_pipeWriteCs);
        LogCp(L"Bridge: host connected");
        std::string acc; char buf[2048];
        for (;;)
        {
            OVERLAPPED rov = {}; rov.hEvent = ev;
            ResetEvent(ev);
            BOOL r = ReadFile(h, buf, sizeof(buf), nullptr, &rov);
            if (!r && GetLastError() != ERROR_IO_PENDING) break;
            DWORD rd = 0;
            if (!GetOverlappedResult(h, &rov, &rd, TRUE) || rd == 0) break;
            acc.append(buf, rd);
            size_t p;
            while ((p = acc.find('\n')) != std::string::npos)
            {
                std::string one = acc.substr(0, p); acc.erase(0, p + 1);
                if (!one.empty() && one.back() == '\r') one.pop_back();
                if (!one.empty()) BridgeOnHostLine(U8ToUni(one));
            }
        }
        EnterCriticalSection(&g_pipeWriteCs); if (g_pipeSrv == h) g_pipeSrv = INVALID_HANDLE_VALUE; LeaveCriticalSection(&g_pipeWriteCs);
        CancelIoEx(h, nullptr);
        CloseHandle(ev);
        DisconnectNamedPipe(h);
        CloseHandle(h);
        LogCp(L"Bridge: host disconnected");
        Sleep(200);
    }
    return 0;
}

static DWORD WINAPI VerdictSendThread(LPVOID p)
{
    if (p)
    {
        InterlockedExchange(&g_lastAcceptTick, (LONG)GetTickCount());
        // v34 欢迎页覆盖：不再发 UNLOCK。宿主收到 VERDICT accept 后会保持置顶黑幕盖住原生“欢迎”页，
        // 等输入桌面切到用户桌面后自退（LogonUI 退出导致管道断开也会让宿主自杀）。
    }
    BridgeWriteLine(p ? L"VERDICT accept" : L"VERDICT wrong");
    return 0;
}

// 组策略「不显示锁屏」（等价于 HKLM\SOFTWARE\Policies\Microsoft\Windows\Personalization\NoLockScreen=1）：
// Win+L / 开机后跳过 LockApp 锁屏图片层，直接进入 LogonUI 凭据阶段，由我们的 CP + 宿主全屏接管。
// 我们以 SYSTEM 身份跑在 LogonUI 里，只有这里能写 HKLM（SeaSinvo 的 runProgramInGuest 是非提权令牌，写不进去）。
static void EnsureNoLockScreenPolicy()
{
    static volatile LONG done = 0;
    if (InterlockedCompareExchange(&done, 1, 0) != 0) return;
    HKEY hk = nullptr;
    LONG r = RegCreateKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Policies\\Microsoft\\Windows\\Personalization",
                             0, nullptr, 0, KEY_SET_VALUE, nullptr, &hk, nullptr);
    if (r == ERROR_SUCCESS)
    {
        DWORD v = 1;
        LONG r2 = RegSetValueExW(hk, L"NoLockScreen", 0, REG_DWORD, (const BYTE*)&v, sizeof(v));
        RegCloseKey(hk);
        LogCp(L"NoLockScreen policy: set r=%ld", r2);
    }
    else
    {
        LogCp(L"NoLockScreen policy: RegCreateKeyEx failed r=%ld", r);
    }
}

// 宿主看门狗超时/异常退出（未 accept）时自动重拉：开机冷启动一次挂起后不再永远退回默认登录页
static DWORD WINAPI ProbeKeeperThread(LPVOID)
{
    for (;;)
    {
        Sleep(1000);
        if (!g_pcpe) continue;                 // 未被 Advise（已解锁/离开锁屏）→ 不重拉
        {
            HWND hostWnd = FindWindowW(L"PhigrOSCefHostWnd", nullptr);
            if (hostWnd && IsWindowVisible(hostWnd))
            {
                if (!InterlockedCompareExchange(&g_hostEverVisible, 1, 0))
                    LogCp(L"ProbeKeeper: host window visible -> exit-on-close fallback armed");
                MarkEarlyCoverDone();
            }
        }
        if (InterlockedCompareExchange(&g_exitToNative, 0, 0)) continue;   // 用户点「返回」退回原生：本次锁屏不再拉起
        if (ProbeAlive()) continue;
        if (InterlockedCompareExchange(&g_lastAcceptTick, 0, 0)) continue;   // 已 accept 成功：本次锁屏结束，绝不再拉宿主（否则会在“欢迎”界面/桌面上弹出自定义页）
        if (InterlockedCompareExchange(&g_hostEverVisible, 0, 0))
        {
            // 宿主显示了自定义界面后消失（Alt+F4 / 被关窗 / 被杀 / 意外退出，未发 BYENATIVE）：
            // 等 1s 确认不是瞬时重启，然后自动按“退回原生”处理：清守卫事件 + 本次锁屏不再重拉。
            LogCp(L"ProbeKeeper: host was visible then gone -> wait 1s, auto exit to native");
            Sleep(1000);
            if (!g_pcpe || ProbeAlive()) continue;
            if (InterlockedCompareExchange(&g_lastAcceptTick, 0, 0)) continue;
            if (InterlockedCompareExchange(&g_exitToNative, 0, 0)) continue;
            InterlockedExchange(&g_exitToNative, 1);
            UnlockCoverSignal(false);
            LogCp(L"ProbeKeeper: auto BYENATIVE (host closed after visible) -> native LogonUI, suppress relaunch");
            continue;
        }
        if (g_hProbe) { CloseHandle(g_hProbe); g_hProbe = nullptr; g_dwProbePid = 0; }
        {
            PhigrConfig cfg = LoadRuntimeConfig();
            std::wstring u = !cfg.defaultUser.empty() ? cfg.defaultUser : (g_userName.empty() ? ReadDefaultUserName() : g_userName);
            if (!cfg.uiEnabled || !PhigrConfig::UserAllowed(cfg, u)) continue;   // 配置禁用/账户不在白名单：不重拉
        }
        DWORD last = (DWORD)InterlockedCompareExchange(&g_lastAcceptTick, 0, 0);
        if (last && (DWORD)(GetTickCount() - last) < 5000) continue; // 刚 accept 成功，LogonUI 收尾中
        LONG n = InterlockedIncrement(&g_retryCount);
        if (n > 8) continue;
        LogCp(L"ProbeKeeper: host exited without accept, relaunch #%ld", n);
        Sleep(1500);
        // 等待期间可能已经登录成功（accept）/ 已解锁（UnAdvise 清空 g_pcpe）：绝不能再拉新宿主
        DWORD last2 = (DWORD)InterlockedCompareExchange(&g_lastAcceptTick, 0, 0);
        if (last2 && (DWORD)(GetTickCount() - last2) < 8000)
        {
            LogCp(L"ProbeKeeper: accept happened during wait -> skip relaunch");
            continue;
        }
        if (!g_pcpe || ProbeAlive()) continue;
        LaunchProbe();
    }
    return 0;
}

static void BridgeEnsure()
{
    if (!g_pipeWriteCsInit) { InitializeCriticalSection(&g_pipeWriteCs); g_pipeWriteCsInit = true; }
    if (!g_bridgeWnd)
    {
        static bool reg = false;
        if (!reg)
        {
            WNDCLASSW wc = {};
            wc.lpfnWndProc = BridgeWndProc;
            wc.hInstance = g_hInst;
            wc.lpszClassName = L"PhigrOSBridgeWndClass";
            reg = RegisterClassW(&wc) != 0;
        }
        g_bridgeWnd = CreateWindowExW(0, L"PhigrOSBridgeWndClass", L"PhigrOSBridgeWnd", 0, 0, 0, 0, 0,
                                      HWND_MESSAGE, nullptr, g_hInst, nullptr);
        LogCp(L"Bridge: wnd=%p err=%lu", g_bridgeWnd, GetLastError());
    }
    if (InterlockedCompareExchange(&g_bridgeStarted, 1, 0) == 0)
    {
        HANDLE t = CreateThread(nullptr, 0, BridgeThreadProc, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
        HANDLE k = CreateThread(nullptr, 0, ProbeKeeperThread, nullptr, 0, nullptr);
        if (k) CloseHandle(k);
        LogCp(L"Bridge: pipe thread started");
    }
}
// ---------------------------------------------------------------------------
class PhigrOSProvider : public ICredentialProvider, public ICredentialProviderSetUserArray
{
public:
    PhigrOSProvider() : _cRef(1), _cred(nullptr) {}
    virtual ~PhigrOSProvider() { if (_cred) _cred->Release(); }

    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv)
    {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_ICredentialProvider)
        {
            *ppv = static_cast<ICredentialProvider*>(this);
            AddRef();
            return S_OK;
        }
        if (riid == IID_ICredentialProviderSetUserArray)
        {
            *ppv = static_cast<ICredentialProviderSetUserArray*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&_cRef); }
    IFACEMETHODIMP_(ULONG) Release()
    {
        LONG c = InterlockedDecrement(&_cRef);
        if (c == 0) delete this;
        return c;
    }

    IFACEMETHODIMP SetUsageScenario(CREDENTIAL_PROVIDER_USAGE_SCENARIO cpus, DWORD)
    {
        LogCp(L"SetUsageScenario cpus=%d", (int)cpus);
        // 仅接管登录、解锁、更改密码（暂不含 PIN/凭证管理）
        if (cpus == CPUS_LOGON || cpus == CPUS_UNLOCK_WORKSTATION || cpus == CPUS_CHANGE_PASSWORD)
        {
            _cpus = cpus;
            if (_cred) _cred->SetScenario(cpus);
            // v35：这是 CP 最早被 LogonUI 调用的入口之一，尽快盖黑幕，避免原生登录页闪现
            if (cpus == CPUS_LOGON || cpus == CPUS_UNLOCK_WORKSTATION) LaunchCover();
            return S_OK;
        }
        return E_NOTIMPL;
    }

    // LogonUI 把当前可选用户列表交给我们：取真实账户名（本地账户形如 SeaSinvo），
    // GetSerialization 用它打包凭据，否则会拿占位 "." 去校验，必然登录失败
    IFACEMETHODIMP SetUserArray(ICredentialProviderUserArray* users)
    {
        if (!users) return E_INVALIDARG;
        DWORD count = 0;
        users->GetCount(&count);
        LogCp(L"SetUserArray count=%lu", count);
        for (DWORD i = 0; i < count; ++i)
        {
            ICredentialProviderUser* u = nullptr;
            if (SUCCEEDED(users->GetAt(i, &u)) && u)
            {
                PWSTR name = nullptr;
                if (SUCCEEDED(u->GetStringValue(PKEY_Identity_UserName, &name)) && name)
                {
                    LogCp(L"  user[%lu]=%s", i, name);
                    if (g_userName.empty()) g_userName = name;
                    CoTaskMemFree(name);
                }
                PWSTR qname = nullptr;
                if (SUCCEEDED(u->GetStringValue(PKEY_Identity_QualifiedUserName, &qname)) && qname)
                {
                    LogCp(L"  qualified[%lu]=%s", i, qname);
                    if (g_qualifiedUserName.empty()) g_qualifiedUserName = qname;
                    CoTaskMemFree(qname);
                }
                if (g_userSidString.empty())
                {
                    PWSTR sidStr = nullptr;
                    if (SUCCEEDED(u->GetSid(&sidStr)) && sidStr)
                    {
                        g_userSidString = sidStr;   // GetSid 返回字符串形式 SID
                        PSID sid = nullptr;
                        if (ConvertStringSidToSidW(sidStr, &sid) && sid)
                        {
                            wchar_t nameBuf[256] = { 0 }, domBuf[256] = { 0 };
                            DWORD cchName = ARRAYSIZE(nameBuf), cchDom = ARRAYSIZE(domBuf);
                            SID_NAME_USE use = SidTypeUnknown;
                            if (LookupAccountSidW(nullptr, sid, nameBuf, &cchName, domBuf, &cchDom, &use))
                            {
                                g_samUserName = nameBuf;
                                g_samDomainName = domBuf;
                            }
                            LocalFree(sid);
                        }
                        CoTaskMemFree(sidStr);
                    }
                    LogCp(L"  sid[%lu]=%s localSam=%s\\%s", i, g_userSidString.c_str(), g_samDomainName.c_str(), g_samUserName.c_str());
                }
                u->Release();
            }
        }
        PhigrConfig cfg = LoadRuntimeConfig();
        if (!cfg.defaultUser.empty()) { g_userName = cfg.defaultUser; g_qualifiedUserName.clear(); }   // 配置文件指定默认账户时优先使用
        if (g_userName.empty()) g_userName = ReadDefaultUserName();
        LogCp(L"SetUserArray -> chosen user=%s (cfg default=%s)", g_userName.c_str(), cfg.defaultUser.c_str());
        if (_cred && !g_userName.empty()) _cred->SetUsername(g_userName);
        return S_OK;
    }

    IFACEMETHODIMP SetSerialization(const CREDENTIAL_PROVIDER_CREDENTIAL_SERIALIZATION*)
    {
        return E_NOTIMPL; // 不做自动登录/预填凭据
    }

    IFACEMETHODIMP Advise(ICredentialProviderEvents* pcpe, UINT_PTR upAdviseContext)
    {
        _pcpe = pcpe; _upAdviseContext = upAdviseContext;
        g_pcpe = pcpe; g_adviseCtx = upAdviseContext;
        BridgeEnsure();
        LogCp(L"Provider::Advise cpus=%d desktop=%s", (int)_cpus, CurrentDesktopName().c_str());
        EnsureNoLockScreenPolicy();
        // 探针阶段：Advise 时拉起 probe.exe 验证 LogonUI 安全桌面能否显示全屏窗口
        LaunchProbe();
        return S_OK;
    }
    IFACEMETHODIMP UnAdvise()
    {
        // 登录成功后 LogonUI 会 UnAdvise：此时把残留的宿主进程也杀掉，避免它留在桌面上再被误显示。
        // 注意：“欢迎”界面可能持续 30s 以上，recentAccept 15s 窗口会过期 —— 只要本进程 accept 过就必须杀掉宿主
        DWORD la = (DWORD)InterlockedCompareExchange(&g_lastAcceptTick, 0, 0);
        bool accepted = la != 0;
        LogCp(L"Provider::UnAdvise (accepted=%d, keep probe alive=%d)", (int)accepted, accepted ? 0 : 1);
        // v39 PIN：原生 Windows Hello PIN 校验成功后 LogonUI 会立刻调用 UnAdvise 并马上切桌面。
        // 此时页面还没收到 VERDICT accept，1s 渐隐/开屏会来不及显示（表现为回桌面动画不完整）。
        //  失败已按 300ms 先回给页面，但原生校验可能 300ms 左右才完成：
        //  若 PinInject 线程还没结束，置 g_pinUnadviseSeen 让它在收尾前改判 accept；
        //  若它已结束并回了 wrong，则由 UnAdvise 线程直接补发 VERDICT accept + PIN_DONE（页面 hostAccept 会清掉错误态并播正确流程）。
        if (!accepted && g_pcpe && !g_exitToNative && InterlockedCompareExchange(&g_pinAwaitingLate, 0, 0))
        {
            LONG64 t = InterlockedCompareExchange64(&g_pinInjectedTick, 0, 0);
            // 重启/注销后的首次登录要解 TPM/NGC，实测原生校验可拖到 5~17s 才 UnAdvise，迟到成功窗口放宽到 60s
            if (t && (GetTickCount64() - (ULONGLONG)t) < 60000)
            {
                if (InterlockedCompareExchange(&g_pinInjectBusy, 0, 0) == 0)
                {
                    InterlockedExchange(&g_pinAwaitingLate, 0);
                    InterlockedExchange(&g_pinLastAttemptFailed, 0);
                    LogCp(L"UnAdvise: late PIN success after early wrong -> send accept");
                    BridgeWriteLine(L"VERDICT accept");
                    if (g_dwProbePid) AllowSetForegroundWindow(g_dwProbePid);
                    BridgeWriteLine(L"PIN_DONE");
                }
                else
                {
                    InterlockedExchange(&g_pinUnadviseSeen, 1);
                    LogCp(L"UnAdvise: PIN success while PinInject still waiting -> signal accept");
                }
            }
        }
        g_pcpe = nullptr; g_adviseCtx = 0;
        _pcpe = nullptr;
        InterlockedExchange(&g_exitToNative, 0);   // 本次锁屏会话结束：下次锁屏/注销恢复自定义界面
        InterlockedExchange(&g_hostEverVisible, 0);
        UnlockCoverSignal(false);                  // 离开解锁界面：清除守卫握手事件
        if (accepted && ProbeAlive())
        {
            // v34 欢迎页覆盖：accept 后不再立刻杀宿主 —— 宿主留在 Winlogon 安全桌面以置顶黑幕盖住原生“欢迎”，
            // 输入桌面切到用户桌面后自己退出；LogonUI 退出时管道断开也会触发宿主 WM_APP+13 自杀。
            // 这里只放弃句柄，不再 TerminateProcess。
            LogCp(L"UnAdvise: accepted -> keep probe pid=%lu to cover native welcome (self-exit on desktop switch)", g_dwProbePid);
            CloseHandle(g_hProbe);
            g_hProbe = nullptr; g_dwProbePid = 0;
        }
        return S_OK;
    }

    IFACEMETHODIMP GetFieldDescriptorCount(DWORD* pdwCount) { *pdwCount = 1; return S_OK; }
    IFACEMETHODIMP GetFieldDescriptorAt(DWORD dwIndex, CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR** ppcpfd)
    {
        if (dwIndex != 0) return E_INVALIDARG;
        auto* p = static_cast<CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR*>(CoTaskMemAlloc(sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR)));
        if (!p) return E_OUTOFMEMORY;
        ZeroMemory(p, sizeof(CREDENTIAL_PROVIDER_FIELD_DESCRIPTOR));
        p->dwFieldID = 0;
        p->cpft = CPFT_PASSWORD_TEXT;
        p->pszLabel = nullptr;
        if (FAILED(SHStrDupW(L"PASSCODE...", &p->pszLabel)))
        {
            CoTaskMemFree(p);
            return E_OUTOFMEMORY;
        }
        *ppcpfd = p;
        return S_OK;
    }

    IFACEMETHODIMP GetCredentialCount(DWORD* pdwCount, DWORD* pdwDefault, BOOL* pbAutoLogonWithDefault)
    {
        *pdwCount = 1;
        // v39 PIN 实验：pinMode=on 时不把本 CP 声明为默认凭据，否则 LogonUI 会一直选中
        // 本 CP 的密码框，模拟键入的 PIN 会被当作密码提交（必然失败）。声明 NO_DEFAULT 后由
        // LogonUI 按 UserTile\<SID>（已写 NGC PIN）去选原生 PIN 磁贴。
        PhigrConfig cfg = LoadRuntimeConfig();
        bool pinSim = (cfg.pinMode == L"on");
        *pdwDefault = pinSim ? (DWORD)-1 : 0;
        *pbAutoLogonWithDefault = FALSE; // 绝不自动登录
        LogCp(L"GetCredentialCount pinMode=%s default=%ld", cfg.pinMode.c_str(), (long)*pdwDefault);
        return S_OK;
    }
    IFACEMETHODIMP GetCredentialAt(DWORD dwIndex, ICredentialProviderCredential** ppcpc)
    {
        if (dwIndex != 0 || !ppcpc) return E_INVALIDARG;
        if (!_cred) _cred = new (std::nothrow) PhigrOSCredential();
        if (!_cred) return E_OUTOFMEMORY;
        g_activeCred = _cred;
        if (!g_userName.empty()) _cred->SetUsername(g_userName);
        _cred->SetScenario(_cpus);
        _cred->AddRef();
        *ppcpc = _cred;
        return S_OK;
    }

private:
    LONG _cRef;
    CREDENTIAL_PROVIDER_USAGE_SCENARIO _cpus = CPUS_LOGON;
    PhigrOSCredential* _cred;
    Microsoft::WRL::ComPtr<ICredentialProviderEvents> _pcpe;
    UINT_PTR _upAdviseContext = 0;
};

// ---------------------------------------------------------------------------
class PhigrOSClassFactory : public IClassFactory
{
public:
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv)
    {
        if (riid == IID_IUnknown || riid == IID_IClassFactory)
        {
            *ppv = static_cast<IClassFactory*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&_cRef); }
    IFACEMETHODIMP_(ULONG) Release()
    {
        LONG c = InterlockedDecrement(&_cRef);
        if (c == 0) delete this;
        return c;
    }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv)
    {
        if (outer) return CLASS_E_NOAGGREGATION;
        auto* p = new (std::nothrow) PhigrOSProvider();
        if (!p) return E_OUTOFMEMORY;
        HRESULT hr = p->QueryInterface(riid, ppv);
        p->Release();
        return hr;
    }
    IFACEMETHODIMP LockServer(BOOL) { return S_OK; }
private:
    LONG _cRef = 1;
};

static LONG g_cDllRef = 0;

extern "C" BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_hInst = hinst;
        DisableThreadLibraryCalls(hinst);
        InterlockedIncrement(&g_cDllRef);
        // v36h：只在本次开机首次 LogonUI 加载时于 DllMain 立刻起进程内黑幕（早于原生登录页首帧）；
        // 宿主窗口可见后写 boot_cover.id，同一次开机的 Win+L / 注销 / Ctrl+Alt+Del / UAC 都不再触发，由 guard 按锁屏事件遮挡。
        {
            PhigrConfig cfg = LoadRuntimeConfig();
            g_cpLogLevel = PhigrConfig::LogLevelNum(cfg.logLevel);
            g_coverTimeoutMs = cfg.coverTimeoutMs;
            if (cfg.uiEnabled && cfg.coverEnabled && PhigrConfig::AllowedIsAll(cfg) && EarlyCoverNeeded()) StartInProcCoverIfLogonUI(hinst);
        }
    }
    else if (reason == DLL_PROCESS_DETACH) { InterlockedDecrement(&g_cDllRef); }
    return TRUE;
}

STDAPI DllCanUnloadNow() { return g_cDllRef > 0 ? S_FALSE : S_OK; }

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void** ppv)
{
    if (rclsid != CLSID_PhigrOSCredentialProvider) return CLASS_E_CLASSNOTAVAILABLE;
    auto* f = new (std::nothrow) PhigrOSClassFactory();
    if (!f) return E_OUTOFMEMORY;
    HRESULT hr = f->QueryInterface(riid, ppv);
    f->Release();
    return hr;
}

// ---------------------------------------------------------------------------
// 注册（简化骨架）：regsvr32 调用
STDAPI DllRegisterServer()
{
    wchar_t dllPath[MAX_PATH];
    GetModuleFileNameW(g_hInst, dllPath, MAX_PATH);
    HKEY hKey = nullptr;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}",
            0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) != ERROR_SUCCESS)
        return E_FAIL;
    RegSetValueExW(hKey, L"", 0, REG_SZ, reinterpret_cast<const BYTE*>(L"PhigrOS Credential Provider"),
                   sizeof(L"PhigrOS Credential Provider"));
    RegCloseKey(hKey);
    // CLSID\{...}\InprocServer32 -> dllPath（仅测试账户/虚拟机使用；正式分发需签名）
    const wchar_t* clsidKey = L"SOFTWARE\\Classes\\CLSID\\{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}";
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, clsidKey, 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS)
    {
        RegSetValueExW(hKey, L"", 0, REG_SZ, reinterpret_cast<const BYTE*>(L"PhigrOSCredentialProvider"),
                       sizeof(L"PhigrOSCredentialProvider"));
        RegCloseKey(hKey);
        std::wstring sub = std::wstring(clsidKey) + L"\\InprocServer32";
        if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, sub.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &hKey, nullptr) == ERROR_SUCCESS)
        {
            RegSetValueExW(hKey, L"", 0, REG_SZ, reinterpret_cast<const BYTE*>(dllPath),
                           static_cast<DWORD>((wcslen(dllPath) + 1) * sizeof(wchar_t)));
            RegSetValueExW(hKey, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE*>(L"Apartment"),
                           sizeof(L"Apartment"));
            RegCloseKey(hKey);
        }
    }
    return S_OK;
}

STDAPI DllUnregisterServer()
{
    RegDeleteKeyW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Authentication\\Credential Providers\\{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}");
    RegDeleteKeyW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Classes\\CLSID\\{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}\\InprocServer32");
    RegDeleteKeyW(HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\Classes\\CLSID\\{B7A3E1C2-9D4F-4E6A-A1B2-3C4D5E6F7081}");
    return S_OK;
}

