// PhigrOS 登录黑幕兜底（v35）
// CP 在 LogonUI 刚开始加载/Advise 时立刻拉起本程序：不依赖 CEF，启动即全屏纯黑 + 置顶，
// 盖住“Windows 原生登录页首帧 → phigr_ui 宿主窗口出现”之间的空档。
// 检测到 phigr_ui 的窗口（类名 PhigrOSCefHostWnd）已可见后 120ms 自行退出；最长 15s 超时兜底。
#include <windows.h>
#include <cstdio>
#include <cstdarg>

static HWND g_hwnd = nullptr;
static ULONGLONG g_t0 = 0;

static void LogLine(const char* fmt, ...)
{
    char buf[512];
    SYSTEMTIME st; GetLocalTime(&st);
    int n = _snprintf(buf, 400, "[%02d:%02d:%02d.%03d p%lu] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());
    if (n < 0) n = 0;
    va_list ap; va_start(ap, fmt);
    int m = _vsnprintf(buf + n, 400 - n, fmt, ap);
    va_end(ap);
    if (m < 0) m = 0;
    n += m; if (n > 400) n = 400;
    buf[n++] = '\n';
    FILE* f = nullptr;
    if (fopen_s(&f, "C:\\ProgramData\\PhigrOSCP\\cover.log", "ab") == 0 && f)
    {
        fwrite(buf, 1, (size_t)n, f);
        fclose(f);
    }
}

static LRESULT CALLBACK CoverWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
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
            // 持续压在最上层（和 LogonUI 原生首帧抢 z-order）
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            HWND host = FindWindowW(L"PhigrOSCefHostWnd", nullptr);
            if (host && IsWindowVisible(host))
            {
                if (!sawHost)
                {
                    sawHost = true;
                    sawTick = now;
                    LogLine("host window visible after %llums -> release in 120ms", now - g_t0);
                }
                if (now - sawTick >= 120)
                {
                    LogLine("cover exit (host ready)");
                    DestroyWindow(hwnd);
                }
            }
            else if (now - g_t0 > 15000)
            {
                LogLine("cover timeout 15s (host never appeared) -> exit");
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

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int)
{
    g_t0 = GetTickCount64();
    CreateDirectoryW(L"C:\\ProgramData\\PhigrOSCP", nullptr);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = CoverWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"PhigrOSCoverWnd";
    RegisterClassW(&wc);

    int w = GetSystemMetrics(SM_CXSCREEN), h = GetSystemMetrics(SM_CYSCREEN);
    g_hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"PhigrOSCoverWnd", L"PhigrOS Cover",
                             WS_POPUP, 0, 0, w, h, nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) { LogLine("CreateWindow failed err=%lu", GetLastError()); return 1; }
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);
    SetWindowPos(g_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
    LogLine("cover start %dx%d", w, h);
    SetTimer(g_hwnd, 1, 40, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}