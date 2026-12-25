// PhigrOS CEF 宿主 —— 在 Winlogon 安全桌面承载 SaturnOS 登录界面
// 采用离屏渲染（OSR）+ GDI 贴屏；消息循环用 CEF 标准 CefRunMessageLoop。
// 用法: phigr_ui.exe --url=file:///C:/... --sec=30 --udf=C:\ProgramData\PhigrOSCP\cef_udf
// 日志: C:\ProgramData\PhigrOSCP\cefhost.log

#include <windows.h>
#include <imm.h>
#include <powrprof.h>
#include <sddl.h>
#include <string>
#include <vector>
#include <cstdarg>
#include <cstdio>
#include "include/cef_app.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_command_line.h"
#include "include/cef_display_handler.h"
#include "include/cef_life_span_handler.h"
#include <tlhelp32.h>
#include <dbghelp.h>
#include <psapi.h>
#include "include/cef_load_handler.h"
#include "include/cef_render_handler.h"

static const wchar_t* kLogPath = L"C:\\ProgramData\\PhigrOSCP\\cefhost.log";
static ULONGLONG g_t0 = 0;
static ULONGLONG g_durMs = 0;
static HWND g_hwnd = nullptr;
static int g_w = 0, g_h = 0;
static std::wstring g_url;
static std::wstring g_udf;
static int g_fps = 30;
static std::wstring g_avatarSource = L"windows";
static std::wstring g_avatarPath;
static int g_logLevel = 1;   // 0 debug / 1 info / 2 warn / 3 error
static CefRefPtr<CefBrowser> g_browser;
static std::vector<unsigned char> g_frame;
static int g_fw = 0, g_fh = 0;
static CRITICAL_SECTION g_frameCs;
static volatile LONG g_paintCount = 0;
static bool g_quitting = false;
static bool g_timerSet = false;
static bool g_shownFirstPaint = false;   // 页面已画出内容（非全黑）
static bool g_onWinlogon = false;        // 本进程是否跑在 Winlogon 安全桌面（会话 1）
static bool g_hiddenForUnlock = false;   // 已解锁被隐藏（挂起渲染保活，下次锁屏直接恢复）
static bool g_seenWinlogon = false;      // 见过输入桌面=Winlogon（排除 LogonUI 启动瞬间输入桌面还是 Default 的抖动）
static bool g_unlockedByCp = false;      // CP 已报告登录成功（UNLOCK）：本实例立即隐藏，不再恢复
static bool g_pinInjectActive = false;   // v39 PIN 注入期间暂停抢焦点，让后台 LogonUI 接收 SendInput
static volatile LONG g_coverMode = 0;    // v34：accept 后保持窗口置顶黑幕盖住原生欢迎页，等输入桌面切离 Winlogon 再自退
static ULONGLONG g_coverStart = 0;
static ULONGLONG g_coverSwitchTick = 0;  // 检测到输入桌面离开 Winlogon 的时刻（延迟 400ms 再退出）
static volatile LONG g_sfxDone = 0;      // 页面正确音效 ended -> 宿主等音效播完再退出（避免切桌面后进程退出截断声音）
static DWORD WINAPI HardExitThread(LPVOID)
{
    Sleep(1500);
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}
static volatile LONG g_shownSignal = 0;  // 已发出“显示窗口”信号（画面有内容后才发）
static volatile DWORD g_mainTid = 0;     // UI/主线程 tid（= CEF 浏览器主线程）
// ---- UI 线程卡顿诊断：记录最近处理的两条窗口消息（1004 监督每 150ms 跑一次，发现间隔>2s 说明中间被什么堵住了）----
static volatile LONG g_lastMsgId = 0, g_prevMsgId = 0;
static volatile ULONGLONG g_lastMsgTick = 0, g_prevMsgTick = 0;

// ---- 异步日志 ----
// 2026-12-22 抓到卡死现场（v25 stacks.log）：浏览器主线程 tid=352 停在 ntdll!ZwWriteFile → KERNELBASE!WriteFile → ucrtbase，
// 子进程 15s 连不上 Mojo 自行退出，画面黑屏几十秒~数分钟。UI 线程（同时是 CEF 浏览器主线程）绝不能再做同步文件写入：
// Log() 只在内存队列里追加一行，真正写盘由 LogWriterThread 专职完成（写盘卡住也拖不住 UI 线程）。
static CRITICAL_SECTION g_logCs;
static bool g_logCsInit = false;
static volatile LONG g_logInitState = 0;
static std::vector<std::string> g_logPending;
static const size_t kLogPendingMax = 4000;

static DWORD WINAPI LogWriterThread(LPVOID)
{
    for (;;)
    {
        Sleep(80);
        std::vector<std::string> batch;
        EnterCriticalSection(&g_logCs);
        batch.swap(g_logPending);
        LeaveCriticalSection(&g_logCs);
        if (batch.empty()) continue;
        std::string all;
        size_t total = 0;
        for (auto& s : batch) total += s.size();
        all.reserve(total);
        for (auto& s : batch) all += s;
        HANDLE h = CreateFileW(kLogPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE)
        {
            DWORD w = 0; const char* p = all.data(); DWORD left = (DWORD)all.size();
            while (left > 0) { if (!WriteFile(h, p, left, &w, nullptr) || w == 0) break; p += w; left -= w; }
            CloseHandle(h);
        }
    }
    return 0;
}

// 日志脱敏：绝不把 "password":"..." / "pin":"..." 的明文写入 cefhost.log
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

static void LogInit()
{
    if (InterlockedCompareExchange(&g_logInitState, 1, 0) == 0)
    {
        InitializeCriticalSection(&g_logCs);
        CreateDirectoryW(L"C:\\ProgramData\\PhigrOSCP", nullptr);
        g_logCsInit = true;
        HANDLE t = CreateThread(nullptr, 0, LogWriterThread, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    else
    {
        while (!g_logCsInit) Sleep(1);
    }
}

static void Log(const wchar_t* fmt, ...)
{
    wchar_t buf[2048];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = _snwprintf(buf, 2000, L"[%02d:%02d:%02d.%03d p%lu] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
    if (n < 0) n = 0;
    va_list ap; va_start(ap, fmt);
    int m = _vsnwprintf(buf + n, 2000 - n, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m; if (n > 2000) n = 2000;
    if (g_logLevel >= 2)
    {
        if (!wcsstr(buf, L"FAILED") && !wcsstr(buf, L"failed") && !wcsstr(buf, L"error") &&
            !wcsstr(buf, L"err=") && !wcsstr(buf, L"timeout") && !wcsstr(buf, L"slow"))
            return;
    }
    buf[n++] = L'\n';
    char u8[8192];
    int len = WideCharToMultiByte(CP_UTF8, 0, buf, n, u8, sizeof(u8), nullptr, nullptr);
    if (len <= 0) return;
    LogInit();
    EnterCriticalSection(&g_logCs);
    if (g_logPending.size() < kLogPendingMax) g_logPending.emplace_back(u8, (size_t)len);
    LeaveCriticalSection(&g_logCs);
}

// v34：开屏时间轴同步文件（SYSTEM 宿主写，用户态 Shell 读）：密码正确后页面开屏开始时写入，
// Shell 以同一个 start_ms 作为动画时间原点，桌面切换后无缝接续（不重播）。
static void WriteSplashSync()
{
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui; ui.LowPart = ft.dwLowDateTime; ui.HighPart = ft.dwHighDateTime;
    unsigned long long unixMs = (ui.QuadPart - 116444736000000000ULL) / 10000ULL;
    CreateDirectoryW(L"C:\\ProgramData\\PhigrOSCP", nullptr);
    std::string body = "start_ms=" + std::to_string(unixMs) + "\n";
    HANDLE h = CreateFileW(L"C:\\ProgramData\\PhigrOSCP\\splash_sync.txt", GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE)
    {
        DWORD w = 0;
        WriteFile(h, body.data(), (DWORD)body.size(), &w, nullptr);
        CloseHandle(h);
        Log(L"splash-start: wrote sync file start_ms=%llu", unixMs);
    }
    else
    {
        Log(L"splash-start: write sync file FAILED err=%lu", GetLastError());
    }
}

static void LogSlow(const wchar_t* what, ULONGLONG t0, ULONGLONG thrMs)
{
    ULONGLONG d = GetTickCount64() - t0;
    if (d > thrMs) Log(L"%s slow %llums", what, d);
}

static void QuitApp(const wchar_t* why)
{
    if (g_quitting) return;
    g_quitting = true;
    Log(L"quit: %s", why);
    if (g_browser.get() && g_browser->GetHost().get())
    {
        g_browser->GetHost()->CloseBrowser(true); // 走 CloseBrowser -> OnBeforeClose 再退出消息循环
    }
    else
    {
        if (g_hwnd && IsWindow(g_hwnd)) DestroyWindow(g_hwnd);
        CefQuitMessageLoop();
    }
}

// ---------------- 地图页「返回」→ 黑屏后退出本次自定义界面，回到 Windows 原生登录界面 ----------------
// 链路：页面 backToMenu() 盖黑幕 + 派发 Back_To_the_Menu → PhigrHost.event → console PHIGR_MSG
//       → OnConsoleMessage 识别 → 管道发 BYENATIVE 通知 CP「本次锁屏别再重拉宿主」→
//         等宿主帧缓冲真正全黑（最多 5s）→ WM_APP+15 → QuitApp。
// 下一次锁屏（Win+L / 注销 / 开机）会启动新的 LogonUI 进程，CP 状态复位，照常拉起自定义界面。
// 旧的「点返回→睡眠」方案（SetSuspendState）已按用户要求废弃。
static void PipeSendUtf8(const std::string& s);   // 定义在管道桥一节
static volatile LONG g_exitArmed = 0;

static bool FrameLooksBlack()
{
    bool black = true;
    EnterCriticalSection(&g_frameCs);
    if (g_fw <= 0 || g_fh <= 0 || g_frame.empty()) black = false;
    else
    {
        const unsigned char* p = g_frame.data();
        size_t n = (size_t)g_fw * g_fh, nb = 0, tot = 0;
        for (size_t i = 0; i < n; i += 97) { const unsigned char* q = p + i * 4; if ((int)q[0] + q[1] + q[2] > 24) nb++; tot++; }
        // 全屏黑幕（#RPCN_blackout opacity 1）：非黑像素应≈0；留 0.3% 容差
        black = (tot > 0 && nb * 1000 <= tot * 3);
    }
    LeaveCriticalSection(&g_frameCs);
    return black;
}

static DWORD WINAPI ExitAfterBlackThread(LPVOID p)
{
    LONG armedPaint = (LONG)(INT_PTR)p;
    ULONGLONG t0 = GetTickCount64();
    bool black = false;
    // 等宿主收到 Back 之后的至少一帧新画面且整屏全黑（黑幕 1s 淡入）
    for (;;)
    {
        if (InterlockedCompareExchange(&g_paintCount, 0, 0) > armedPaint && FrameLooksBlack()) { black = true; break; }
        if (GetTickCount64() - t0 > 5000) break;
        Sleep(60);
    }
    Sleep(120);   // 黑帧稳定
    Log(L"back: black=%d waited=%llums -> quit host (native LogonUI)", (int)black, GetTickCount64() - t0);
    if (g_hwnd && IsWindow(g_hwnd)) PostMessage(g_hwnd, WM_APP + 15, 0, 0);   // UI 线程走 QuitApp
    return 0;
}

static void ExitToNativeOnBackToMenu()
{
    if (InterlockedCompareExchange(&g_exitArmed, 1, 0) != 0) return;   // 只响应一次
    PipeSendUtf8("BYENATIVE\n");   // 先通知 CP：本次锁屏用户主动退回原生，ProbeKeeper 不要重拉宿主
    LONG pc = InterlockedCompareExchange(&g_paintCount, 0, 0);
    Log(L"back: Back_To_the_Menu seen (paintCount=%ld) -> BYENATIVE sent, exit after blackout", pc);
    HANDLE t = CreateThread(nullptr, 0, ExitAfterBlackThread, (LPVOID)(INT_PTR)pc, 0, nullptr);
    if (t) CloseHandle(t);
}

// ESC / F12 逃生口：与 Back 相同，通知 CP「本次锁屏退回原生」并清除守卫事件，再退出宿主。
// （此前直接 QuitApp 不发 BYENATIVE：CP ProbeKeeper 会把宿主重新拉起、守卫也会在间隙盖黑幕。）
static DWORD WINAPI EscToNativeThread(LPVOID)
{
    Sleep(250);   // 给 CP 命名管道线程处理 BYENATIVE / 清除 Local\PhigrOS_UnlockCover 的时间
    if (g_hwnd && IsWindow(g_hwnd)) PostMessage(g_hwnd, WM_APP + 16, 0, 0);
    return 0;
}

static void EscToNative(const wchar_t* why)
{
    if (InterlockedCompareExchange(&g_exitArmed, 1, 0) != 0) return;
    PipeSendUtf8("BYENATIVE\n");
    Log(L"esc: %s -> BYENATIVE sent, quit host (native LogonUI)", why);
    HANDLE t = CreateThread(nullptr, 0, EscToNativeThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}

// ---------------- 与 Credential Provider 的命名管道桥 ----------------
// 页面 JS -> console.log('PHIGR_MSG {...}') -> 主机解析 -> 管道 "PHIGR {...}\n" -> CP
// CP -> 管道 "VERDICT wrong|accept\n" -> 主机 -> ExecuteJavaScript("window.__phigrVerdict('...')")
static volatile LONG g_pageAlive = 0;   // 页面 JS 是否已跑起来（收到过 console 消息或 load 完成）
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_pipeCs;
static bool g_pipeCsInit = false;
static const wchar_t* kCpPipe = L"\\\\.\\pipe\\PhigrOSCP_UI";

// ---------------- 卡死诊断：页面 12s/37s/62s 还没跑起来时，抓取所有 phigr_ui 进程各线程的调用栈 ----------------
// 输出到 C:\ProgramData\PhigrOSCP\stacks.log（模块名+偏移 [+符号名]），用来定位浏览器主线程卡在哪。
static FILE* g_stackF = nullptr;
static HANDLE g_stackProc = nullptr;

static void EnsureDebugPriv()
{
    HANDLE tok = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok))
    {
        TOKEN_PRIVILEGES tp = {}; tp.PrivilegeCount = 1;
        if (LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &tp.Privileges[0].Luid))
        {
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
        }
        CloseHandle(tok);
    }
}

static BOOL CALLBACK StackReadMem(HANDLE, DWORD64 addr, PVOID buf, DWORD size, LPDWORD read)
{
    SIZE_T rd = 0;
    BOOL ok = ReadProcessMemory(g_stackProc, (LPCVOID)addr, buf, (SIZE_T)size, &rd);
    if (read) *read = (DWORD)rd;
    return ok;
}

static void StackLogW(const wchar_t* fmt, ...)
{
    if (!g_stackF) return;
    wchar_t buf[1024];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = _snwprintf(buf, 900, L"[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    if (n < 0) n = 0;
    va_list ap; va_start(ap, fmt);
    _vsnwprintf(buf + n, 900 - n, fmt, ap);
    va_end(ap);
    wcscat(buf, L"\n");
    fputws(buf, g_stackF);
    fflush(g_stackF);
}

static void StackModAddr(HANDLE hProc, DWORD64 addr, wchar_t* out, int cch)
{
    HMODULE mods[1024]; DWORD need = 0;
    out[0] = 0;
    if (!EnumProcessModulesEx(hProc, mods, sizeof(mods), &need, LIST_MODULES_ALL)) return;
    int n = (int)(need / sizeof(HMODULE)); if (n > 1023) n = 1023;
    for (int i = 0; i < n; ++i)
    {
        MODULEINFO mi = {};
        if (!GetModuleInformation(hProc, mods[i], &mi, sizeof(mi))) continue;
        DWORD64 base = (DWORD64)mi.lpBaseOfDll;
        if (addr >= base && addr < base + mi.SizeOfImage)
        {
            wchar_t name[MAX_PATH] = {};
            GetModuleBaseNameW(hProc, mods[i], name, MAX_PATH);
            _snwprintf(out, cch, L"%s+0x%llx", name, (unsigned long long)(addr - base));
            return;
        }
    }
    _snwprintf(out, cch, L"0x%llx", (unsigned long long)addr);
}

static void DumpStacksOnce(const wchar_t* tag)
{
    CreateDirectoryW(L"C:\\ProgramData\\PhigrOSCP", nullptr);
    if (!g_stackF) g_stackF = _wfopen(L"C:\\ProgramData\\PhigrOSCP\\stacks.log", L"a, ccs=UTF-8");
    if (!g_stackF) { Log(L"stackwatch: stacks.log open FAILED"); return; }
    Log(L"stackwatch: stacks.log open ok, dumping [%ls]", tag);
    EnsureDebugPriv();
    SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
    DWORD selfPid = GetCurrentProcessId();
    DWORD pids[32]; int np = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE)
    {
        PROCESSENTRY32W pe = {}; pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) do { if (_wcsicmp(pe.szExeFile, L"phigr_ui.exe") == 0 && np < 32) pids[np++] = pe.th32ProcessID; } while (Process32NextW(snap, &pe));
        CloseHandle(snap);
    }
    StackLogW(L"==== dump[%ls] pid=%lu procs=%d ====", tag, selfPid, np);
    for (int pi = 0; pi < np; ++pi)
    {
        DWORD pid = pids[pi];
        HANDLE h = (pid == selfPid) ? GetCurrentProcess()
                 : OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION | PROCESS_SUSPEND_RESUME, FALSE, pid);
        if (!h) { StackLogW(L"pid=%lu open failed err=%lu", pid, GetLastError()); continue; }
        g_stackProc = h;
        if (!SymInitializeW(h, nullptr, FALSE)) StackLogW(L"pid=%lu SymInitialize failed err=%lu", pid, GetLastError());
        HANDLE ts = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (ts != INVALID_HANDLE_VALUE)
        {
            THREADENTRY32 te = {}; te.dwSize = sizeof(te);
            if (Thread32First(ts, &te)) do
            {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == GetCurrentThreadId()) continue;
                HANDLE ht = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
                if (!ht) { StackLogW(L"pid=%lu tid=%lu open thread failed err=%lu", pid, te.th32ThreadID, GetLastError()); continue; }
                if (SuspendThread(ht) == (DWORD)-1) { CloseHandle(ht); continue; }
                CONTEXT ctx = {}; ctx.ContextFlags = CONTEXT_FULL;
                if (GetThreadContext(ht, &ctx))
                {
                    wchar_t pc[256]; StackModAddr(h, ctx.Rip, pc, 255);
                    StackLogW(L"--- pid=%lu tid=%lu pc=%ls ---", pid, te.th32ThreadID, pc);
                    STACKFRAME64 sf = {};
                    sf.AddrPC.Offset = ctx.Rip; sf.AddrPC.Mode = AddrModeFlat;
                    sf.AddrFrame.Offset = ctx.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
                    sf.AddrStack.Offset = ctx.Rsp; sf.AddrStack.Mode = AddrModeFlat;
                    for (int f = 0; f < 24; ++f)
                    {
                        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, h, ht, &sf, &ctx, StackReadMem, SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) break;
                        if (sf.AddrPC.Offset == 0) break;
                        wchar_t ma[256]; StackModAddr(h, sf.AddrPC.Offset, ma, 255);
                        wchar_t sw[256] = L"";
                        DWORD64 disp = 0;
                        BYTE sbuf[sizeof(SYMBOL_INFO) + 512];
                        SYMBOL_INFO* si = (SYMBOL_INFO*)sbuf; si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
                        if (SymFromAddr(h, sf.AddrPC.Offset, &disp, si))
                        {
                            for (int k = 0; k < 255 && si->Name[k]; ++k) sw[k] = (wchar_t)si->Name[k];
                            sw[255] = 0;
                        }
                        StackLogW(L"    #%02d %ls %ls", f, ma, sw);
                    }
                }
                ResumeThread(ht);
                CloseHandle(ht);
            } while (Thread32Next(ts, &te));
            CloseHandle(ts);
        }
        SymCleanup(h);
        if (h != GetCurrentProcess()) CloseHandle(h);
    }
    g_stackProc = nullptr;
    StackLogW(L"==== end dump[%ls] ====", tag);
}

static DWORD WINAPI StackWatchThread(LPVOID)
{
    Log(L"stackwatch: thread started (main tid=%lu)", g_mainTid);
    static const ULONGLONG kAt[4] = { 30000, 60000, 90000, 120000 };
    ULONGLONG t0 = GetTickCount64();
    for (int i = 0; i < 4; ++i)
    {
        ULONGLONG now = GetTickCount64();
        if (t0 + kAt[i] > now) Sleep((DWORD)(t0 + kAt[i] - now));
        LONG shown = InterlockedCompareExchange(&g_shownSignal, 1, 1);
        Log(L"stackwatch: tick i=%d shown=%ld", i, shown);
        if (shown) return 0;
        DumpStacksOnce(i == 0 ? L"stall30" : (i == 1 ? L"stall60" : (i == 2 ? L"stall90" : L"stall120")));
        Log(L"stackwatch: dump i=%d returned", i);
    }
    // 120s 仍没有任何画面内容：不再无限黑屏死等 —— 自杀，让 CP 的 ProbeKeeper 1.5s 内重拉一个全新实例（新 profile 目录）
    if (!InterlockedCompareExchange(&g_shownSignal, 1, 1))
    {
        Log(L"stackwatch: no content after 120s -> self terminate for relaunch");
        Sleep(150);   // 给异步日志线程一点落盘时间
        TerminateProcess(GetCurrentProcess(), 0);
    }
    return 0;
}

// 【2026-12-22 卡死根因】宿主与 CP 的命名管道原来用的是“同步句柄”：
//   PipeThreadProc 在该句柄上挂着阻塞式 ReadFile，UI 线程又在同一句柄上 WriteFile。
//   同步句柄的 I/O 是串行的：挂起的 ReadFile 没完成前，WriteFile 会一直阻塞在 ntdll!ZwWriteFile。
//   页面一启动 console.log('PHIGR_MSG host-ready') → OnConsoleMessage → PipeSendUtf8 → 卡死。
//   直到 CP 主动写了一行（UNLOCK/VERDICT，或用户恰好碰了原生密码框）完成宿主的 ReadFile，阻塞的写入才放行：
//   这就是“随机卡 10~200 秒后自己好了”的来历；本轮之前没被识别，是因为 2000 页的 host-ready 恰好赶在管道连上之前。
// 修复：句柄改用 FILE_FLAG_OVERLAPPED，读写都带自己的 EVENT+OVERLAPPED，互不阻塞；写最多等 800ms，绝不死锁 UI 线程。
static void PipeSendUtf8(const std::string& s)
{
    if (!g_pipeCsInit) return;
    EnterCriticalSection(&g_pipeCs);
    HANDLE h = g_pipe;
    if (h != INVALID_HANDLE_VALUE && h != nullptr)
    {
        std::string* data = new std::string(s);   // 堆上缓冲：取消时内核可能还在引用
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        OVERLAPPED ov = {}; ov.hEvent = ev;
        BOOL ok = WriteFile(h, data->data(), (DWORD)data->size(), nullptr, &ov);
        DWORD w = 0;
        if (!ok && GetLastError() == ERROR_IO_PENDING)
        {
            if (WaitForSingleObject(ev, 800) == WAIT_OBJECT_0) ok = GetOverlappedResult(h, &ov, &w, FALSE);
            else { CancelIoEx(h, &ov); GetOverlappedResult(h, &ov, &w, TRUE); ok = FALSE; }
        }
        else if (ok) { ok = GetOverlappedResult(h, &ov, &w, TRUE); }
        CloseHandle(ev);
        delete data;
    }
    LeaveCriticalSection(&g_pipeCs);
}

// 单实例：新实例启动时先把旧宿主“劝退”（WM_APP+11 → 旧实例走正常退出，桌面不会留下僵死帧），
// 超时未退再 TerminateProcess 兜底。
static void KillOtherInstances()
{
    HWND old = nullptr;
    int waited = 0;
    while ((old = FindWindowW(L"PhigrOSCefHostWnd", nullptr)) != nullptr && waited < 2000)
    {
        if (waited == 0) { Log(L"replace: asking old host hwnd=%p to quit", old); PostMessageW(old, WM_APP + 11, 0, 0); }
        Sleep(100);
        waited += 100;
    }
    if (old) Log(L"replace: old host still alive after %dms, terminate fallback", waited);

    DWORD me = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe; ZeroMemory(&pe, sizeof(pe)); pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe))
    {
        do
        {
            if (_wcsicmp(pe.szExeFile, L"phigr_ui.exe") == 0 && pe.th32ProcessID != me)
            {
                HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                if (h) { TerminateProcess(h, 0); CloseHandle(h); }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

static std::wstring InputDesktopName()
{
    HDESK h = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!h) return L"?";
    wchar_t name[128] = L"?"; DWORD need = 0;
    GetUserObjectInformationW(h, UOI_NAME, name, sizeof(name), &need);
    CloseDesktop(h);
    return name;
}

// 把键盘焦点从 LogonUI 自己的登录控件抢回宿主窗口（否则打字/回车都进了系统密码框）。
// 注意：不能用 AttachThreadInput 同步调用——若 LogonUI 主线程此刻正卡在我们的 CP 回调里会死锁
// （15:43 实测：首帧回调里 Attach 后整个消息循环卡死、CPU 归零）。宿主是前台进程 LogonUI 的子进程，
// 直接 SetForegroundWindow 即可；另外点击窗口时系统会按 WM_MOUSEACTIVATE 自动激活。
static void ForceFocus()
{
    if (!g_hwnd || !IsWindow(g_hwnd)) return;
    ULONGLONG t0 = GetTickCount64();
    SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    BringWindowToTop(g_hwnd);
    SetForegroundWindow(g_hwnd);
    if (GetForegroundWindow() != g_hwnd)
    {
        // 重启/注销后的冷登录里系统前台锁会拒绝宿主直接抢前台（必须鼠标点一下）：
        // 敲一下 Alt 解除前台锁再试（CP 在 PIN_DONE 前也会 AllowSetForegroundWindow(宿主pid)）。
        keybd_event(VK_MENU, 0, 0, 0);
        keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
        SetForegroundWindow(g_hwnd);
    }
    SetActiveWindow(g_hwnd);
    SetFocus(g_hwnd);
    if (g_browser.get() && g_browser->GetHost().get()) g_browser->GetHost()->SetFocus(true);
    LogSlow(L"ForceFocus", t0, 300);
}

static void InjectHostJs()
{
    if (!g_browser.get() || !g_browser->GetMainFrame().get()) return;
    const wchar_t* js =
        L"(function(){ if (window.PhigrHost) return; "
        L"window.PhigrHost={submit:function(p){console.log('PHIGR_MSG '+JSON.stringify({type:'submit',password:String(p)}));},"
        L"submitPin:function(p){console.log('PHIGR_MSG '+JSON.stringify({type:'pin',pin:String(p)}));},"
        L"event:function(n){console.log('PHIGR_MSG '+JSON.stringify({type:'event',name:String(n)}));}};"
        L"console.log('PHIGR_MSG '+JSON.stringify({type:'host-ready'})); })();"
        L"(function(){ function vt(){ if(document.getElementById('phigr-perf-css'))return; var st=document.createElement('style'); st.id='phigr-perf-css';"
        L"st.textContent='*{backdrop-filter:none!important;-webkit-backdrop-filter:none!important;}'; (document.head||document.documentElement).appendChild(st); }"
        L"var t=setInterval(function(){ try{ vt(); if(document.getElementById('phigr-perf-css')) clearInterval(t);}catch(e){} }, 50); setTimeout(function(){clearInterval(t);}, 15000); })();";
    Log(L"InjectHostJs");
    ULONGLONG t0 = GetTickCount64();
    g_browser->GetMainFrame()->ExecuteJavaScript(js, g_browser->GetMainFrame()->GetURL(), 0);
    Log(L"InjectHostJs done in %llums", GetTickCount64() - t0);
}

// ---- 当前 Windows 用户的真实账户头像 → data URI 注入页面中央六边形 ----
// 查找顺序：HKLM\...\AccountPicture\Users\<SID>\Image448..32 指向的图片 → 用户配置目录 AccountPictures 里最大的图片
// → C:\ProgramData\Microsoft\User Account Pictures\<user>.png → user.png（系统默认头像）。
// 每次锁屏拉起页面 / 解锁后恢复都会重新读一遍，用户改了头像后自动跟着变。
static std::wstring g_userName;   // CP 通过 --user= 传入的默认登录用户名（宿主以 SYSTEM 运行，不能靠 GetUserName）

static bool ReadWholeFileW(const std::wstring& path, std::vector<unsigned char>& out)
{
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8LL * 1024 * 1024) { CloseHandle(h); return false; }
    out.resize((size_t)sz.QuadPart);
    DWORD got = 0;
    BOOL ok = ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr);
    CloseHandle(h);
    if (!ok || got != (DWORD)out.size()) { out.clear(); return false; }
    return true;
}

static std::string Base64OfBytes(const std::vector<unsigned char>& d)
{
    static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    o.reserve((d.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 3 <= d.size(); i += 3)
    {
        unsigned v = ((unsigned)d[i] << 16) | ((unsigned)d[i + 1] << 8) | d[i + 2];
        o.push_back(T[(v >> 18) & 63]); o.push_back(T[(v >> 12) & 63]);
        o.push_back(T[(v >> 6) & 63]);  o.push_back(T[v & 63]);
    }
    if (i < d.size())
    {
        unsigned v = (unsigned)d[i] << 16;
        if (i + 1 < d.size()) v |= (unsigned)d[i + 1] << 8;
        o.push_back(T[(v >> 18) & 63]); o.push_back(T[(v >> 12) & 63]);
        o.push_back(i + 1 < d.size() ? T[(v >> 6) & 63] : '=');
        o.push_back('=');
    }
    return o;
}

static const wchar_t* ImageMimeOf(const std::vector<unsigned char>& d)
{
    if (d.size() >= 8 && d[0] == 0x89 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') return L"image/png";
    if (d.size() >= 3 && d[0] == 0xFF && d[1] == 0xD8) return L"image/jpeg";
    if (d.size() >= 2 && d[0] == 'B' && d[1] == 'M') return L"image/bmp";
    return nullptr;
}

static std::wstring RegStr(HKEY root, const std::wstring& sub, const wchar_t* name)
{
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, sub.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) return L"";
    wchar_t buf[2048]; DWORD cb = sizeof(buf) - 2; DWORD type = 0;
    std::wstring r;
    if (RegQueryValueExW(hk, name, nullptr, &type, (LPBYTE)buf, &cb) == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ))
    {
        buf[cb / sizeof(wchar_t)] = 0;
        r = buf;
        if (type == REG_EXPAND_SZ)
        {
            wchar_t ex[2048];
            DWORD n = ExpandEnvironmentStringsW(r.c_str(), ex, 2048);
            if (n > 0 && n < 2048) r = ex;
        }
    }
    RegCloseKey(hk);
    return r;
}

static std::vector<std::wstring> RegSubKeys(HKEY root, const std::wstring& sub)
{
    std::vector<std::wstring> out;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(root, sub.c_str(), 0, KEY_READ, &hk) != ERROR_SUCCESS) return out;
    for (DWORD i = 0;; ++i)
    {
        wchar_t nm[256]; DWORD cch = 256;
        if (RegEnumKeyExW(hk, i, nm, &cch, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        out.push_back(nm);
    }
    RegCloseKey(hk);
    return out;
}
static std::wstring BasenameOf(const std::wstring& p)
{
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}
// 把用户名解析成 SID 字符串：LookupAccountNameW 优先；失败时依次用 ProfileList（ProfileImagePath 叶子名）
// 与 AccountPicture\Users（LookupAccountSidW 反查账户名）兜底——LogonUI(SYSTEM)/会话0 下 LookupAccountNameW 可能失败。
static std::wstring ResolveUserSid(const std::wstring& userName)
{
    Log(L"userpic: arg user=[%s] len=%d", userName.c_str(), (int)userName.size());
    {
        DWORD sidSize = 0, domSize = 0; SID_NAME_USE use = SidTypeUnknown;
        LookupAccountNameW(nullptr, userName.c_str(), nullptr, &sidSize, nullptr, &domSize, &use);
        DWORD e1 = GetLastError();
        if (sidSize)
        {
            std::vector<unsigned char> sidBuf(sidSize);
            std::vector<wchar_t> dom(domSize + 2);
            DWORD ds = domSize + 1;
            if (LookupAccountNameW(nullptr, userName.c_str(), (PSID)sidBuf.data(), &sidSize, dom.data(), &ds, &use))
            {
                LPWSTR ss = nullptr;
                if (ConvertSidToStringSidW((PSID)sidBuf.data(), &ss) && ss) { std::wstring r = ss; LocalFree(ss); Log(L"userpic: sid via LookupAccountName=%s", r.c_str()); return r; }
            }
            else Log(L"userpic: LookupAccountName 2nd call failed err=%lu", GetLastError());
        }
        else Log(L"userpic: LookupAccountName 1st call failed err=%lu", e1);
    }
    auto pl = RegSubKeys(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ProfileList");
    Log(L"userpic: ProfileList subkeys=%d", (int)pl.size());
    for (auto& sk : pl)
    {
        std::wstring p = RegStr(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ProfileList\\" + sk, L"ProfileImagePath");
        if (_wcsicmp(BasenameOf(p).c_str(), userName.c_str()) == 0)
        {
            Log(L"userpic: sid via ProfileList=%s", sk.c_str());
            return sk;
        }
    }
    for (auto& sk : RegSubKeys(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AccountPicture\\Users"))
    {
        PSID ps = nullptr;
        if (ConvertStringSidToSidW(sk.c_str(), &ps) && ps)
        {
            wchar_t nm[256] = { 0 }, dm[256] = { 0 }; DWORD cn = 256, cd = 256; SID_NAME_USE use;
            bool match = LookupAccountSidW(nullptr, ps, nm, &cn, dm, &cd, &use) && _wcsicmp(nm, userName.c_str()) == 0;
            LocalFree(ps);
            if (match) { Log(L"userpic: sid via AccountPicture LookupAccountSid=%s", sk.c_str()); return sk; }
        }
    }
    return L"";
}

static std::wstring BuildUserPictureDataUri()
{
    if (g_avatarSource == L"placeholder") { Log(L"userpic: source=placeholder -> keep page default"); return L""; }
    if (g_avatarSource == L"custom")
    {
        std::vector<unsigned char> data;
        if (!g_avatarPath.empty() && ReadWholeFileW(g_avatarPath, data))
        {
            const wchar_t* mime = ImageMimeOf(data);
            if (mime)
            {
                std::string b64 = Base64OfBytes(data);
                std::wstring uri = L"data:"; uri += mime; uri += L";base64,";
                uri += std::wstring(b64.begin(), b64.end());
                Log(L"userpic: custom %s (%lu bytes)", g_avatarPath.c_str(), (unsigned long)data.size());
                return uri;
            }
            Log(L"userpic: custom unsupported format %s", g_avatarPath.c_str());
        }
        else Log(L"userpic: custom path unreadable %s -> fallback placeholder", g_avatarPath.c_str());
        return L"";
    }
    if (g_userName.empty()) { Log(L"userpic: no --user given, keep page default"); return L""; }
    std::vector<std::wstring> cands;
    std::wstring sidStr, profileDir;
    sidStr = ResolveUserSid(g_userName);
    if (!sidStr.empty())
    {
        profileDir = RegStr(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\ProfileList\\" + sidStr, L"ProfileImagePath");
        const std::wstring acctKey = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\AccountPicture\\Users\\" + sidStr;
        const wchar_t* names[] = { L"Image448", L"Image240", L"Image192", L"Image96", L"Image48", L"Image32" };
        std::wstring appDir = profileDir.empty() ? L"" : (profileDir + L"\\AppData\\Roaming\\Microsoft\\Windows\\AccountPictures");
        for (const wchar_t* nm : names)
        {
            std::wstring v = RegStr(HKEY_LOCAL_MACHINE, acctKey, nm);
            if (v.empty()) continue;
            if (v.find(L'\\') != std::wstring::npos || v.find(L':') != std::wstring::npos) cands.push_back(v);
            else
            {
                if (!appDir.empty()) cands.push_back(appDir + L"\\" + v);
                cands.push_back(L"C:\\ProgramData\\Microsoft\\User Account Pictures\\" + v);
                if (!profileDir.empty()) cands.push_back(profileDir + L"\\" + v);
            }
        }
        Log(L"userpic: user=%s sid=%s profile=%s regCands=%d", g_userName.c_str(), sidStr.c_str(), profileDir.c_str(), (int)cands.size());
    }
    // 扫描用户配置里的 AccountPictures 目录（注册表缺项/滞后时兜底）：取体积最大的图片文件
    if (!profileDir.empty())
    {
        std::wstring dirs[2] = { profileDir + L"\\AppData\\Roaming\\Microsoft\\Windows\\AccountPictures",
                                 profileDir + L"\\AppData\\Local\\Microsoft\\Windows\\AccountPictures" };
        for (auto& dir : dirs)
        {
            std::wstring best; ULONGLONG bestScore = 0;
            WIN32_FIND_DATAW fd;
            HANDLE hf = FindFirstFileW((dir + L"\\*").c_str(), &fd);
            if (hf != INVALID_HANDLE_VALUE)
            {
                do {
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                    std::wstring fn = fd.cFileName;
                    size_t dot = fn.find_last_of(L'.');
                    if (dot == std::wstring::npos) continue;
                    std::wstring ext = fn.substr(dot);
                    if (_wcsicmp(ext.c_str(), L".png") && _wcsicmp(ext.c_str(), L".jpg") && _wcsicmp(ext.c_str(), L".jpeg") && _wcsicmp(ext.c_str(), L".bmp")) continue;
                    ULONGLONG score = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
                    if (score > bestScore) { bestScore = score; best = dir + L"\\" + fn; }
                } while (FindNextFileW(hf, &fd));
                FindClose(hf);
            }
            if (!best.empty()) cands.push_back(best);
        }
    }
    cands.push_back(L"C:\\ProgramData\\Microsoft\\User Account Pictures\\" + g_userName + L".png");
    cands.push_back(L"C:\\ProgramData\\Microsoft\\User Account Pictures\\user.png");

    std::vector<unsigned char> data;
    for (auto& c : cands)
    {
        if (!ReadWholeFileW(c, data)) continue;
        const wchar_t* mime = ImageMimeOf(data);
        if (!mime) { Log(L"userpic: skip unsupported format %s", c.c_str()); continue; }
        std::string b64 = Base64OfBytes(data);
        std::wstring uri = L"data:"; uri += mime; uri += L";base64,";
        uri += std::wstring(b64.begin(), b64.end());
        Log(L"userpic: picked %s (%lu bytes, %llu chars)", c.c_str(), (unsigned long)data.size(), (unsigned long long)uri.size());
        return uri;
    }
    Log(L"userpic: no picture found for user=%s -> keep page default", g_userName.c_str());
    return L"";
}

static void InjectUserPicture()
{
    if (!g_browser.get() || !g_browser->GetMainFrame().get()) return;
    ULONGLONG t0 = GetTickCount64();
    std::wstring uri = BuildUserPictureDataUri();
    if (uri.empty()) return;
    std::wstring js = L"(function(){ if (window.RPCN_setUserPicture) { window.RPCN_setUserPicture(\"" + uri + L"\"); return 'ok'; } return 'no-fn'; })();";
    g_browser->GetMainFrame()->ExecuteJavaScript(js, g_browser->GetMainFrame()->GetURL(), 0);
    Log(L"InjectUserPicture sent (%llums)", GetTickCount64() - t0);
}

static DWORD WINAPI PipeThreadProc(LPVOID)
{
    for (;;)
    {
        HANDLE h = CreateFileW(kCpPipe, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) { Sleep(300); continue; }
        EnterCriticalSection(&g_pipeCs); g_pipe = h; LeaveCriticalSection(&g_pipeCs);
        Log(L"cp pipe connected");
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        char buf[1024]; std::string acc;
        for (;;)
        {
            OVERLAPPED ov = {}; ov.hEvent = ev;
            ResetEvent(ev);
            BOOL r = ReadFile(h, buf, sizeof(buf), nullptr, &ov);
            if (!r && GetLastError() != ERROR_IO_PENDING) break;
            DWORD rd = 0;
            if (!GetOverlappedResult(h, &ov, &rd, TRUE) || rd == 0) break;
            acc.append(buf, rd);
            size_t p;
            while ((p = acc.find('\n')) != std::string::npos)
            {
                std::string line = acc.substr(0, p); acc.erase(0, p + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                int n = MultiByteToWideChar(CP_UTF8, 0, line.c_str(), (int)line.size(), nullptr, 0);
                std::wstring* ws = new std::wstring(n, L'\0');
                MultiByteToWideChar(CP_UTF8, 0, line.c_str(), (int)line.size(), &(*ws)[0], n);
                if (g_hwnd && IsWindow(g_hwnd)) PostMessage(g_hwnd, WM_APP + 10, 0, (LPARAM)ws);
                else delete ws;
            }
        }
        EnterCriticalSection(&g_pipeCs); if (g_pipe == h) g_pipe = INVALID_HANDLE_VALUE; LeaveCriticalSection(&g_pipeCs);
        CancelIoEx(h, nullptr);
        CloseHandle(ev);
        CloseHandle(h);
        Log(L"cp pipe disconnected -> host quit (CP/LogonUI gone)");
        if (g_hwnd && IsWindow(g_hwnd)) PostMessage(g_hwnd, WM_APP + 13, 0, 0);
        return 0;
    }
    return 0;
}

static void StartPipeThread()
{
    if (!g_pipeCsInit) { InitializeCriticalSection(&g_pipeCs); g_pipeCsInit = true; }
    HANDLE t = CreateThread(nullptr, 0, PipeThreadProc, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
}
// ---------------- 渲染处理器 ----------------
class RenderHandler : public CefRenderHandler
{
public:
    void GetViewRect(CefRefPtr<CefBrowser> browser, CefRect& rect) override
    {
        rect = CefRect(0, 0, g_w > 0 ? g_w : 1920, g_h > 0 ? g_h : 1080);
    }
    void OnPaint(CefRefPtr<CefBrowser> browser, PaintElementType type, const RectList& dirtyRects,
                 const void* buffer, int width, int height) override
    {
        if (type != PET_VIEW) return;
        ULONGLONG opT0 = GetTickCount64();
        EnterCriticalSection(&g_frameCs);
        g_fw = width; g_fh = height;
        g_frame.assign((const unsigned char*)buffer, (const unsigned char*)buffer + (size_t)width * height * 4);
        LeaveCriticalSection(&g_frameCs);
        LONG c = InterlockedIncrement(&g_paintCount);
        if (c == 1 || (c % 200) == 0) Log(L"OnPaint #%ld size=%dx%d dirty=%d", c, width, height, (int)dirtyRects.size());
        // 首帧往往是纯黑（页面还没画出内容）：采样判断画面里是否有非黑像素（≥2%）后才显示窗口
        if (!InterlockedCompareExchange(&g_shownSignal, 1, 1))
        {
            const unsigned char* p = (const unsigned char*)buffer;
            size_t n = (size_t)width * height, nb = 0, tot = 0;
            for (size_t i = 0; i < n; i += 97) { const unsigned char* q = p + i * 4; if ((int)q[0] + q[1] + q[2] > 36) nb++; tot++; }
            if (tot > 0 && nb * 100 >= tot * 2 && g_hwnd && IsWindow(g_hwnd))
            {
                InterlockedExchange(&g_shownSignal, 1);
                Log(L"OnPaint content ready (nonblack=%lu/%lu) -> show window", (unsigned long)nb, (unsigned long)tot);
                PostMessage(g_hwnd, WM_APP + 12, 0, 0);
            }
        }
        if (g_hwnd && IsWindow(g_hwnd)) InvalidateRect(g_hwnd, nullptr, FALSE);
        LogSlow(L"OnPaint", opT0, 300);
    }
    bool GetScreenInfo(CefRefPtr<CefBrowser> browser, CefScreenInfo& screen_info) override
    {
        screen_info.device_scale_factor = 1.0f;
        return false;
    }
private:
    IMPLEMENT_REFCOUNTING(RenderHandler);
};

// ---------------- 生命周期 / 控制台 ----------------
class LifeSpanHandler : public CefLifeSpanHandler
{
public:
    void OnAfterCreated(CefRefPtr<CefBrowser> browser) override
    {
        g_browser = browser;
        Log(L"OnAfterCreated id=%d", browser->GetIdentifier());
        ULONGLONG t0 = GetTickCount64();
        if (browser->GetHost()) browser->GetHost()->WasResized();
        Log(L"OnAfterCreated WasResized %llums", GetTickCount64() - t0);
        InjectHostJs();
    }
    void OnBeforeClose(CefRefPtr<CefBrowser> browser) override
    {
        Log(L"OnBeforeClose id=%d", browser->GetIdentifier());
        g_browser = nullptr;
        if (g_quitting)
        {
            if (g_hwnd && IsWindow(g_hwnd)) DestroyWindow(g_hwnd);
            CefQuitMessageLoop();
        }
    }
    bool DoClose(CefRefPtr<CefBrowser> browser) override { return false; }
private:
    IMPLEMENT_REFCOUNTING(LifeSpanHandler);
};

class DisplayHandler : public CefDisplayHandler
{
public:
    bool OnConsoleMessage(CefRefPtr<CefBrowser> browser, cef_log_severity_t level, const CefString& message, const CefString& source, int line) override
    {
        std::wstring msg = message.ToWString();
        InterlockedExchange(&g_pageAlive, 1);
        if (msg.compare(0, 10, L"PHIGR_MSG ") == 0)
        {
            std::wstring payload = msg.substr(10);
            int n = WideCharToMultiByte(CP_UTF8, 0, payload.c_str(), (int)payload.size(), nullptr, 0, nullptr, nullptr);
            std::string u8(n, '\0');
            WideCharToMultiByte(CP_UTF8, 0, payload.c_str(), (int)payload.size(), &u8[0], n, nullptr, nullptr);
            PipeSendUtf8("PHIGR " + u8 + "\n");
            Log(L"[bridge->cp] %s", RedactSensitiveForLog(payload).c_str());
            if (payload.find(L"\"type\":\"splash-start\"") != std::wstring::npos)
                WriteSplashSync();   // v34：开屏已在宿主窗口内开始 → 写时间轴给 Shell 接续
            if (payload.find(L"\"type\":\"sfx-done\"") != std::wstring::npos)
            {
                InterlockedExchange(&g_sfxDone, 1);
                Log(L"sfx-done: page correct sound ended");
            }
            if (payload.find(L"\"type\":\"event\"") != std::wstring::npos && payload.find(L"\"name\":\"Back_To_the_Menu\"") != std::wstring::npos)
                ExitToNativeOnBackToMenu();   // 地图页点「返回」→ 黑幕已盖 → 退出宿主回原生登录界
            return false;
        }
        Log(L"[console] %s (%s:%d)", RedactSensitiveForLog(msg).c_str(), source.ToWString().c_str(), line);
        return false;
    }
private:
    IMPLEMENT_REFCOUNTING(DisplayHandler);
};

class LoadHandler : public CefLoadHandler
{
public:
    void OnLoadingStateChange(CefRefPtr<CefBrowser> browser, bool isLoading, bool canGoBack, bool canGoForward) override
    {
        Log(L"OnLoadingStateChange isLoading=%d", (int)isLoading);
    }
    void OnLoadStart(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, TransitionType transition_type) override
    {
        if (frame && frame->IsMain()) Log(L"OnLoadStart main url=%s", frame->GetURL().ToWString().c_str());
    }
    void OnLoadEnd(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, int httpStatusCode) override
    {
        if (frame && frame->IsMain())
        {
            InterlockedExchange(&g_pageAlive, 1);
            Log(L"OnLoadEnd main status=%d url=%s", httpStatusCode, frame->GetURL().ToWString().c_str());
            InjectHostJs();
            InjectUserPicture();   // 真实 Windows 账户头像 → 页面中央六边形
        }
    }
    void OnLoadError(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame, ErrorCode errorCode, const CefString& errorText, const CefString& failedUrl) override
    {
        if (frame && frame->IsMain()) Log(L"OnLoadError code=%d %s url=%s", (int)errorCode, errorText.ToWString().c_str(), failedUrl.ToWString().c_str());
    }
private:
    IMPLEMENT_REFCOUNTING(LoadHandler);
};

class Client : public CefClient
{
public:
    explicit Client(CefRefPtr<RenderHandler> rh) : rh_(rh) {}
    CefRefPtr<CefRenderHandler> GetRenderHandler() override { return rh_; }
    CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { if (!lsh_) lsh_ = new LifeSpanHandler(); return lsh_; }
    CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { if (!dh_) dh_ = new DisplayHandler(); return dh_; }
    CefRefPtr<CefLoadHandler> GetLoadHandler() override { if (!lh_) lh_ = new LoadHandler(); return lh_; }
private:
    CefRefPtr<RenderHandler> rh_;
    CefRefPtr<LifeSpanHandler> lsh_;
    CefRefPtr<DisplayHandler> dh_;
    CefRefPtr<LoadHandler> lh_;
    IMPLEMENT_REFCOUNTING(Client);
};

// ---------------- 应用 ----------------
class App : public CefApp, public CefBrowserProcessHandler
{
public:
    void OnBeforeCommandLineProcessing(const CefString& process_type, CefRefPtr<CefCommandLine> cmd) override
    {
        cmd->AppendSwitch("no-sandbox");
        cmd->AppendSwitch("disable-gpu");
        cmd->AppendSwitch("disable-gpu-compositing");
        // Winlogon 安全桌面上 DComp 设备创建失败（cef.log: GetGpuDriverOverlayInfo failed / IDCompositionDevice4 不支持），
        // 疑似导致首次导航卡死 30~150s；彻底关掉 DirectComposition 路径，只用纯软件根窗口渲染
        cmd->AppendSwitch("disable-direct-composition");
        cmd->AppendSwitchWithValue("autoplay-policy", "no-user-gesture-required");
        // 切断 Chromium 启动期的后台联网/代理探测：Winlogon 会话里 WPAD 代理自动发现与组件更新
        // 的 SSL 重试会把首次渲染拖慢约 2 分 20 秒（日志 cef.log 里大量 handshake failed）
        cmd->AppendSwitch("no-proxy-server");
        // 页面全是 file://，不需要任何网络：把所有域名解析直接判失败，堵死 Chromium 启动期的联网尝试
        // （cef.log 里仍不时出现 ssl_client_socket_impl handshake failed -101，疑似 WPAD/证书吊销等把加载拖 30~150s）
        cmd->AppendSwitchWithValue("host-resolver-rules", "MAP * ~NOTFOUND");
        cmd->AppendSwitch("disable-background-networking");
        cmd->AppendSwitch("disable-component-update");
        cmd->AppendSwitch("disable-sync");
        cmd->AppendSwitch("disable-domain-reliability");
        cmd->AppendSwitch("disable-client-side-phishing-detection");
        cmd->AppendSwitch("no-first-run");
        cmd->AppendSwitch("disable-default-apps");
        cmd->AppendSwitch("disable-extensions");
        cmd->AppendSwitch("disable-background-timer-throttling");
        cmd->AppendSwitch("disable-renderer-backgrounding");
        cmd->AppendSwitch("disable-backgrounding-occluded-windows");
        cmd->AppendSwitch("metrics-recording-only");
        cmd->AppendSwitchWithValue("disable-features", "Translate,OptimizationHints,MediaRouter,DialMediaRouteProvider,CalculateNativeWinOcclusion,InterestFeedContentSuggestions");
        Log(L"OnBeforeCommandLineProcessing (is_browser_type=%d)", process_type.empty() ? 1 : 0);
    }
    void OnContextInitialized() override
    {
        Log(L"OnContextInitialized");
        CefWindowInfo wi;
        wi.windowless_rendering_enabled = true;
        wi.SetAsWindowless(0);
        CefBrowserSettings bs;
        bs.background_color = CefColorSetARGB(255, 0, 0, 0);
        bs.windowless_frame_rate = g_fps; // 目标帧率由配置 performance.fps 决定（默认 30），与页面 rAF 节流一致
        ULONGLONG tc = GetTickCount64();
        bool ok = CefBrowserHost::CreateBrowser(wi, new Client(g_rh), g_url, bs, nullptr, nullptr);
        Log(L"CreateBrowser ok=%d in %llums", ok ? 1 : 0, GetTickCount64() - tc);
    }
    CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
    CefRefPtr<RenderHandler> g_rh;
private:
    IMPLEMENT_REFCOUNTING(App);
};

static void SendMouse(UINT msg, WPARAM wp, LPARAM lp)
{
    if (!g_browser.get()) return;
    CefRefPtr<CefBrowserHost> host = g_browser->GetHost();
    if (!host.get()) return;
    CefMouseEvent ev;
    ev.x = (int)(short)LOWORD(lp);
    ev.y = (int)(short)HIWORD(lp);
    ev.modifiers = 0;
    switch (msg)
    {
    case WM_MOUSEMOVE: host->SendMouseMoveEvent(ev, false); break;
    case WM_LBUTTONDOWN: host->SendMouseMoveEvent(ev, false); host->SendMouseClickEvent(ev, MBT_LEFT, false, 1); break;
    case WM_LBUTTONUP: host->SendMouseClickEvent(ev, MBT_LEFT, true, 1); break;
    case WM_RBUTTONDOWN: host->SendMouseClickEvent(ev, MBT_RIGHT, false, 1); break;
    case WM_RBUTTONUP: host->SendMouseClickEvent(ev, MBT_RIGHT, true, 1); break;
    case WM_MOUSEWHEEL:
    {
        POINT pt = { (int)(short)LOWORD(lp), (int)(short)HIWORD(lp) };
        ScreenToClient(g_hwnd, &pt);
        ev.x = pt.x; ev.y = pt.y;
        int delta = (int)(short)HIWORD(wp);
        host->SendMouseWheelEvent(ev, 0, delta);
        break;
    }
    }
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    g_prevMsgId = g_lastMsgId; g_prevMsgTick = g_lastMsgTick;
    g_lastMsgId = (LONG)msg; g_lastMsgTick = GetTickCount64();
    switch (msg)
    {
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP:
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MOUSEWHEEL:
    {
        ULONGLONG mt0 = GetTickCount64();
        if (msg == WM_LBUTTONDOWN && !g_hiddenForUnlock && !g_pinInjectActive && GetFocus() != hwnd) ForceFocus();
        SendMouse(msg, wp, lp);
        LogSlow(L"SendMouse", mt0, 300);
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_ACTIVATE;
    case WM_KEYDOWN: case WM_KEYUP:
    case WM_SYSKEYDOWN: case WM_SYSKEYUP:
    {
        if (g_browser.get() && g_browser->GetHost().get())
        {
            CefKeyEvent e;
            e.windows_key_code = (int)wp;
            e.native_key_code = (int)lp;
            e.modifiers = 0;
            e.is_system_key = (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP);
            e.type = (msg == WM_KEYUP || msg == WM_SYSKEYUP) ? KEYEVENT_KEYUP : KEYEVENT_RAWKEYDOWN;
            g_browser->GetHost()->SendKeyEvent(e);
        }
        if (msg == WM_KEYDOWN && (wp == VK_F12 || wp == VK_ESCAPE)) EscToNative(wp == VK_ESCAPE ? L"ESC" : L"F12");
        if (msg == WM_SYSKEYDOWN && wp == VK_F4 && (lp & (1 << 29))) EscToNative(L"Alt+F4");
        return 0;
    }
    case WM_CLOSE:
        if (!g_quitting) { EscToNative(L"WM_CLOSE"); return 0; }   // 被关窗也走 BYENATIVE 干净退回原生，避免 CP 重拉/黑幕
        break;
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_CLOSE && !g_quitting) { EscToNative(L"SC_CLOSE"); return 0; }
        break;
    case WM_CHAR:
    {
        // 密码页强制英文/ASCII：通过 IME 组字或非 ASCII 字符的 WM_CHAR 一律丢弃，只向 CEF 转可打印 ASCII
        if (wp < 0x20 || wp > 0x7E) return 0;
        if (g_browser.get() && g_browser->GetHost().get())
        {
            CefKeyEvent e;
            e.windows_key_code = (int)wp;
            e.native_key_code = (int)lp;
            e.character = (char16_t)wp;
            e.unmodified_character = (char16_t)wp;
            e.modifiers = 0;
            e.type = KEYEVENT_CHAR;
            g_browser->GetHost()->SendKeyEvent(e);
        }
        return 0;
    }
    // 密码页禁用输入法组字：不向 CEF 转发任何 WM_IME_* 消息，也不调用 DefWindowProc 让系统 IME 起组字窗口
    case WM_IME_STARTCOMPOSITION: case WM_IME_COMPOSITION: case WM_IME_ENDCOMPOSITION:
    case WM_IME_CHAR: case WM_IME_COMPOSITIONFULL: case WM_IME_SELECT: case WM_IME_CONTROL:
    case WM_IME_NOTIFY: case WM_IME_REQUEST:
        return 0;
    case WM_INPUTLANGCHANGEREQUEST:
        return 0;   // 拒绝切换到中文输入法
    case WM_SETFOCUS:
        ImmAssociateContext(hwnd, nullptr);   // 焦点回来也保持无 IME 上下文
        if (g_browser.get() && g_browser->GetHost().get()) g_browser->GetHost()->SetFocus(true);
        return 0;
    case WM_KILLFOCUS:
        if (g_browser.get() && g_browser->GetHost().get()) g_browser->GetHost()->SetFocus(false);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
    {
        ULONGLONG pt0 = GetTickCount64();
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        EnterCriticalSection(&g_frameCs);
        if (g_fw > 0 && g_fh > 0 && !g_frame.empty())
        {
            BITMAPINFO bi = {};
            bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth = g_fw;
            bi.bmiHeader.biHeight = -g_fh;
            bi.bmiHeader.biPlanes = 1;
            bi.bmiHeader.biBitCount = 32;
            bi.bmiHeader.biCompression = BI_RGB;
            SetDIBitsToDevice(hdc, 0, 0, (DWORD)g_fw, (DWORD)g_fh, 0, 0, 0, (UINT)g_fh, g_frame.data(), &bi, DIB_RGB_COLORS);
        }
        else
        {
            // 页面还没画出内容：窗口先盖一层纯黑幕，避免露出系统原生登录界面
            RECT rc; GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        }
        LeaveCriticalSection(&g_frameCs);
        EndPaint(hwnd, &ps);
        LogSlow(L"WM_PAINT", pt0, 300);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == 1001) { Log(L"timer reached"); QuitApp(L"timer"); }
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE && g_browser.get() && g_browser->GetHost().get()) g_browser->GetHost()->SetFocus(true);
        return 0;
    case WM_TIMER:
    {
        // 兜底：保证即使 WM_COMMAND 被拦截也按 --sec 退出
        if (wp == 1004)
        {
            // 桌面监督（150ms 轮询，绝不打日志刷屏）：
            //  离开 Winlogon（解锁）→ 立刻隐藏窗口 + WasHidden 挂起渲染；
            //  回到 Winlogon（再次锁屏）→ 恢复显示（黑幕或已就绪页面）+ 抢焦点；
            //  锁屏期间保持置顶盖住原生界面，焦点丢了就收回。
            {
                static ULONGLONG lastTick1004 = 0;
                ULONGLONG now = GetTickCount64();
                if (lastTick1004 && now - lastTick1004 > 2000)
                    Log(L"ui-thread lag: %llums (timer 1004 gap; prevMsg=0x%X prevAgo=%llums lastMsg=0x%X)",
                        now - lastTick1004, (unsigned)g_prevMsgId, now - g_prevMsgTick, (unsigned)g_lastMsgId);
                lastTick1004 = now;
            }
            std::wstring in = InputDesktopName();
            if (in == L"Winlogon") g_seenWinlogon = true;
            if (InterlockedCompareExchange(&g_coverMode, 0, 0))
            {
                ULONGLONG now = GetTickCount64();
                // v34 欢迎页覆盖：accept 后窗口保持置顶黑幕盖住 LogonUI 的“欢迎”。
                // 输入桌面一旦切离 Winlogon（Welcome 结束、可见桌面已切到用户桌面，Shell 启动页就在那张桌面上），
                // 再等 400ms 让启动页先画上，然后宿主自退（不残留 Winlogon 桌面，避免下次锁屏意外弹出）。
                if (in != L"Winlogon" && in != L"?")
                {
                    if (!g_coverSwitchTick)
                    {
                        g_coverSwitchTick = now;
                        Log(L"cover: input desktop -> %s after %llums, release in 400ms after switch (+wait sfx ended)", in.c_str(), now - g_coverStart);
                    }
                    else if (now - g_coverSwitchTick >= 400 && (InterlockedCompareExchange(&g_sfxDone, 0, 0) || now - g_coverSwitchTick >= 5000))
                    {
                        Log(L"cover: done after %llums total -> quit host", now - g_coverStart);
                        HANDLE ht = CreateThread(nullptr, 0, HardExitThread, nullptr, 0, nullptr);
                        if (ht) CloseHandle(ht);
                        QuitApp(L"cover done (desktop switched)");
                        return 0;
                    }
                }
                if (now - g_coverStart > 150000)
                {
                    Log(L"cover: timeout 150s (input=%s) -> quit host", in.c_str());
                    HANDLE ht = CreateThread(nullptr, 0, HardExitThread, nullptr, 0, nullptr);
                    if (ht) CloseHandle(ht);
                    QuitApp(L"cover timeout");
                    return 0;
                }
                return 0;   // 覆盖期间不跑后半段隐藏/焦点回收逻辑
            }
            bool onLockDesktop;
            if (!g_onWinlogon) onLockDesktop = true;           // 测试模式（非 Winlogon 桌面直接拉起）
            else if (g_unlockedByCp) onLockDesktop = false;    // CP 已确认登录成功 → 永不再显示（即使此刻输入桌面仍报 Winlogon）
            else if (in == L"Winlogon") onLockDesktop = true;
            else if (!g_seenWinlogon) onLockDesktop = false;   // 从未见过 Winlogon：不显示（见下方孤儿判断）
            else onLockDesktop = (in == L"?");                 // 见过 Winlogon 后偶发查询失败：仍当锁屏，绝不露出原生页

            // 孤儿实例：解锁后才被（错误地）拉起、输入桌面一直是 Default、永远见不到 Winlogon → 12s 后自退。
            // （v28 17:42 的 p6464 就是这种实例：g_seenWinlogon 始终 false，却把窗口显示出来盖在了已解锁的桌面上）
            if (g_onWinlogon && !g_seenWinlogon && !g_unlockedByCp && GetTickCount64() - g_t0 > 12000)
            {
                Log(L"supervise: never saw Winlogon input desktop in 12s (now=%s) -> orphan instance, quit", in.c_str());
                QuitApp(L"orphan");
                return 0;
            }
            if (!onLockDesktop)
            {
                if (!g_hiddenForUnlock)
                {
                    g_hiddenForUnlock = true;
                    ShowWindow(hwnd, SW_HIDE);
                    if (g_browser.get() && g_browser->GetHost().get()) g_browser->GetHost()->WasHidden(true);
                    Log(L"supervise: input desktop=%s -> left lock screen, hide + suspend", in.c_str());
                }
                return 0;
            }
            if (g_hiddenForUnlock && !g_unlockedByCp)
            {
                g_hiddenForUnlock = false;
                if (g_browser.get() && g_browser->GetHost().get()) g_browser->GetHost()->WasHidden(false);
                if (g_browser.get() && g_browser->GetHost().get()) g_browser->GetHost()->WasResized();
                Log(L"supervise: input desktop=%s -> lock screen again, resume", in.c_str());
                InjectUserPicture();   // 重新锁屏时重读一次账户头像（用户中途换过头像也能跟上）
                ForceFocus();
                return 0;
            }
            if (!g_pinInjectActive && (GetForegroundWindow() != hwnd || GetFocus() != hwnd))
            {
                static ULONGLONG lastFocusLog = 0;
                ULONGLONG now = GetTickCount64();
                if (now - lastFocusLog > 3000) { lastFocusLog = now; Log(L"supervise: focus lost (fg=%p) -> reclaim", GetForegroundWindow()); }
                ForceFocus();
            }
            return 0;
        }
        // v34：accept 后不退出，转为“欢迎覆盖”模式，见 timer 1005
        if (wp == 1005)
        {
            if (!InterlockedCompareExchange(&g_coverMode, 0, 0)) { KillTimer(hwnd, 1005); return 0; }
            // 和 LogonUI 的“欢迎”窗口抢 z-order：每 50ms 重新声明置顶（不激活、不抢输入焦点）
            if (IsWindow(hwnd))
            {
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
            return 0;
        }
        Log(L"WM_TIMER id=%d", (int)wp);
        KillTimer(hwnd, wp);
        if (wp == 1002) { QuitApp(L"accept"); return 0; }
        if (wp == 1003) { if (!InterlockedCompareExchange(&g_pageAlive, 1, 1)) { Log(L"watchdog: page not alive in 90s, quit"); QuitApp(L"watchdog"); } else { Log(L"watchdog: page alive"); } return 0; }
        QuitApp(L"timer-wm");
        return 0;
    }
    case WM_APP + 11:
        QuitApp(L"replaced by new instance");
        return 0;
    case WM_APP + 15:
        QuitApp(L"back to native logon");
        return 0;
    case WM_APP + 16:
        QuitApp(L"esc to native logon");
        return 0;
    case WM_APP + 13:
        if (InterlockedCompareExchange(&g_coverMode, 0, 0))
        {
            // 欢迎覆盖期间 LogonUI 退出（管道断开）不立即退出：继续盖到输入桌面切换（timer 1004）或 150s 超时
            Log(L"cp pipe gone during welcome-cover -> keep covering until desktop switch");
            return 0;
        }
        QuitApp(L"cp pipe gone");
        return 0;
    case WM_APP + 12:
        if (!g_shownFirstPaint)
        {
            g_shownFirstPaint = true;
            Log(L"content ready -> reveal");
            std::wstring in = InputDesktopName();
            if (in == L"Winlogon") g_seenWinlogon = true;
            if (!g_unlockedByCp && (!g_onWinlogon || in == L"Winlogon"))
            {
                ForceFocus();
            }
            else
            {
                // 内容就绪时刚好已解锁：保持隐藏，等下次回到 Winlogon 再显示
                g_hiddenForUnlock = true;
                ShowWindow(hwnd, SW_HIDE);
                if (g_browser.get() && g_browser->GetHost().get()) g_browser->GetHost()->WasHidden(true);
                Log(L"content ready while unlocked (desktop=%s) -> stay hidden", in.c_str());
            }
        }
        return 0;
    case WM_APP + 10:
    {
        std::wstring* line = (std::wstring*)lp;
        if (line)
        {
            Log(L"[cp->bridge] %s", line->c_str());
            if (*line == L"PIN_PREPARE")
            {
                // v39 PIN 模拟键入：保持窗口置顶可见，但暂停抢焦点并允许 CP 把后台 LogonUI 提为前台
                g_pinInjectActive = true;
                AllowSetForegroundWindow(ASFW_ANY);
                SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                Log(L"pin-inject: prepare (pause focus reclaim, allow CP foreground; host stays topmost)");
                PipeSendUtf8("PIN_READY\n");
                delete line;
                return 0;
            }
            if (*line == L"PIN_DONE")
            {
                g_pinInjectActive = false;
                Log(L"pin-inject: done (resume focus reclaim if still on lock screen)");
                if (!InterlockedCompareExchange(&g_coverMode, 0, 0) && IsWindowVisible(hwnd) && InputDesktopName() == L"Winlogon") ForceFocus();
                delete line;
                return 0;
            }
            if (*line == L"UNLOCK")
            {
                // v34：CP 不再发送 UNLOCK（accept 后要留窗口盖住欢迎页）；即使收到也不隐藏，等 VERDICT accept 进入覆盖模式
                Log(L"cp says UNLOCK (ignored in cover build, keep visible)");
            }
            else if (line->compare(0, 8, L"VERDICT ") == 0)
            {
                std::wstring kind = line->substr(8);
                if (kind == L"wrong" || kind == L"accept")
                {
                    if (g_browser.get() && g_browser->GetMainFrame().get())
                    {
                        std::wstring js = L"window.__phigrVerdict && window.__phigrVerdict('" + kind + L"');";
                        g_browser->GetMainFrame()->ExecuteJavaScript(js, g_browser->GetMainFrame()->GetURL(), 0);
                    }
                    // v34 欢迎页覆盖：accept 后不再定时退出，保持置顶黑幕盖住原生“欢迎”页，
                    // 直到输入桌面切到用户桌面（timer 1004 检测）再自退。
                    if (kind == L"accept")
                    {
                        if (InterlockedCompareExchange(&g_coverMode, 1, 0) == 0)
                        {
                            g_coverStart = GetTickCount64();
                            g_coverSwitchTick = 0;
                            InterlockedExchange(&g_sfxDone, 0);
                            Log(L"accept: welcome-cover mode ON (stay topmost black until input desktop leaves Winlogon)");
                            SetTimer(hwnd, 1005, 50, nullptr);
                        }
                    }
                }
            }
            delete line;
        }
        return 0;
    }
    case WM_DESTROY:
        if (!g_quitting) PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int)
{
    g_t0 = GetTickCount64();
    ImmDisableIME(0);   // 宿主线程禁用 IME：密码页锁定英文直接输入，避免中文组字插入
    LogInit();
    g_mainTid = GetCurrentThreadId();
    const wchar_t* cmd = GetCommandLineW();
    auto getArg = [&](const wchar_t* key) -> std::wstring {
        const wchar_t* p = wcsstr(cmd, key);
        if (!p) return L"";
        p += wcslen(key);
        if (*p == L'"') { ++p; const wchar_t* e = p; while (*e && *e != L'"') ++e; return std::wstring(p, e - p); }
        const wchar_t* e = p; while (*e && *e != L' ') ++e;
        return std::wstring(p, e - p);
    };
    g_url = getArg(L"--url=");
    g_udf = getArg(L"--udf=");
    g_userName = getArg(L"--user=");   // CP 传入的默认登录用户名（用于读取该用户的 Windows 账户头像）
    while (!g_userName.empty() && (g_userName.back() == L'"' || g_userName.back() == L' ')) g_userName.pop_back();   // 防止 --user 是整段带引号参数的末尾
    {
        std::wstring fpsS = getArg(L"--fps=");
        if (!fpsS.empty()) { int v = _wtoi(fpsS.c_str()); if (v < 1) v = 1; if (v > 240) v = 240; g_fps = v; }
        std::wstring as = getArg(L"--avatar-source=");
        while (!as.empty() && (as.back() == L'"' || as.back() == L' ')) as.pop_back();
        for (size_t i = 0; i < as.size(); ++i) as[i] = (wchar_t)towlower(as[i]);
        if (as == L"windows" || as == L"custom" || as == L"placeholder") g_avatarSource = as;
        g_avatarPath = getArg(L"--avatar-path=");
        while (!g_avatarPath.empty() && (g_avatarPath.back() == L'"' || g_avatarPath.back() == L' ')) g_avatarPath.pop_back();
        std::wstring ll = getArg(L"--log-level=");
        while (!ll.empty() && (ll.back() == L'"' || ll.back() == L' ')) ll.pop_back();
        for (size_t i = 0; i < ll.size(); ++i) ll[i] = (wchar_t)towlower(ll[i]);
        if (ll == L"debug") g_logLevel = 0;
        else if (ll == L"warn") g_logLevel = 2;
        else if (ll == L"error") g_logLevel = 3;
        else g_logLevel = 1;
    }
    std::wstring sec = getArg(L"--sec=");
    if (!sec.empty()) g_durMs = (ULONGLONG)wcstol(sec.c_str(), nullptr, 10) * 1000;
    if (g_udf.empty()) g_udf = L"C:\\ProgramData\\PhigrOSCP\\cef_udf";
    if (g_url.empty()) g_url = L"file:///C:/Project/cp_probe/wv/ui/index.html";
    // 固定 profile 目录（不再每次 _pid）：冷启动创建全新资料库 + 开机磁盘冷会让 CEF 首次初始化拖到 60~90s。
    // 单实例改为“劝退旧实例再启动”，不会再出现两实例同目录冲突。

    if (!wcsstr(GetCommandLineW(), L"--type=")) KillOtherInstances();
    // 子进程入口（CEF 多进程）
    CefMainArgs mainArgs(hInst);
    int exitCode = CefExecuteProcess(mainArgs, nullptr, nullptr);
    if (exitCode >= 0) return exitCode;

    InitializeCriticalSection(&g_frameCs);

    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t desk[128] = L"?"; DWORD need = 0;
    GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, desk, sizeof(desk), &need);
    DWORD sid = 0; ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    g_onWinlogon = (_wcsicmp(desk, L"Winlogon") == 0 && sid == 1);
    Log(L"phigr_ui start pid=%lu tid=%lu desktop=%s session=%lu dur=%llu url=%s udf=%s", GetCurrentProcessId(), g_mainTid, desk, sid, g_durMs, g_url.c_str(), g_udf.c_str());

    StartPipeThread();
    // 先建全屏窗口（OSR 结果贴到它上面），但先不显示：等 CEF 首帧 OnPaint 后才 ShowWindow + 抢焦点，
    // 这样加载慢的时候露出的仍是系统默认登录页，而不是黑窗/旧画面残留。
    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(RGB(0, 0, 0));
    wc.lpszClassName = L"PhigrOSCefHostWnd";
    RegisterClassW(&wc);
    g_w = GetSystemMetrics(SM_CXSCREEN); g_h = GetSystemMetrics(SM_CYSCREEN);
    g_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"PhigrOS UI",
                             WS_POPUP, 0, 0, g_w, g_h, nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) { Log(L"CreateWindowExW failed err=%lu", GetLastError()); return 3; }
    ImmAssociateContext(g_hwnd, nullptr);   // 主窗不关联 IME 上下文
    // 立刻置顶显示纯黑幕盖住系统原生登录界面；等页面画出内容（OnPaint 采样非黑）才露出画面。
    // 黑幕期间也把键盘焦点抓在自己手里，避免误打到 LogonUI 自带的密码框里（会被当成正常解锁提交）。
    // 但只有当输入桌面确实是 Winlogon（或测试模式）才显示：解锁后才被拉起的孤儿实例不能在用户桌面上弹黑幕/抢焦点。
    {
        std::wstring inDesk0 = InputDesktopName();
        if (!g_onWinlogon || inDesk0 == L"Winlogon")
        {
            if (inDesk0 == L"Winlogon") g_seenWinlogon = true;
            ShowWindow(g_hwnd, SW_SHOW);
            UpdateWindow(g_hwnd);
            ForceFocus();
            Log(L"window created %dx%d (black cover until content ready)", g_w, g_h);
        }
        else
        {
            g_hiddenForUnlock = true;
            Log(L"window created %dx%d but input desktop=%s (not Winlogon) -> stay hidden", g_w, g_h, inDesk0.c_str());
        }
    }
    CreateThread(nullptr, 0, StackWatchThread, nullptr, 0, nullptr);   // 卡死诊断：12s 内页面没起来就抓调用栈

    CefSettings settings;
    settings.no_sandbox = true;
    settings.windowless_rendering_enabled = true;
    settings.multi_threaded_message_loop = false;
    // 安全：页面通过 console.log('PHIGR_MSG ...') 向宿主传密码/PIN，CEF 的 CONSOLE 日志
    // 不经过宿主的 RedactSensitiveForLog，因此禁止 CEF 把任何 console 输出写入磁盘。
    // 旧版本遗留的 cef.log 由 CP 的 CleanupOldLogs 按 debug.logKeepDays 自动清理。
    settings.log_severity = LOGSEVERITY_DISABLE;
    CefString(&settings.log_file) = L"";
    CefString(&settings.browser_subprocess_path) = exe;
    CefString(&settings.cache_path) = g_udf.c_str();
    CefString(&settings.locale) = L"zh-CN";

    CefRefPtr<App> app(new App());
    app->g_rh = new RenderHandler();
    Log(L"calling CefInitialize");
    if (!CefInitialize(mainArgs, settings, app.get(), nullptr))
    {
        Log(L"CefInitialize failed");
        return 2;
    }
    Log(L"CefInitialize ok");
    if (g_durMs > 0)
    {
        UINT t = (UINT)(g_durMs > 60000 ? 60000 : g_durMs);
        SetTimer(g_hwnd, 1001, t, nullptr); // 注意: 给 SetTimer(hwnd, id, elapse) 的 timeout 参数是 elapse，不是 id
        g_timerSet = true;
    }
    SetTimer(g_hwnd, 1003, 90000, nullptr); // 看门狗：90s 内页面首帧/JS 没跑起来才退出（冷启动 CEF 初始化可达 60~90s，18s 会误杀）
    SetTimer(g_hwnd, 1004, 150, nullptr);   // 桌面/焦点监督：150ms 轮询解锁与再锁屏，解锁瞬间立刻隐藏，不闪
    Log(L"entering CefRunMessageLoop");
    CefRunMessageLoop();
    Log(L"CefRunMessageLoop returned");
    // 注：该 CEF 版本在 CefShutdown 阶段会触发内部 CHECK (int3)，退出阶段直接结束进程即可
    Log(L"phigr_ui exit (skip CefShutdown)");
    TerminateProcess(GetCurrentProcess(), 0);
    return 0;
}





