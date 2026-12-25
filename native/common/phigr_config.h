// phigr_config.h — PhigrOSLock 运行时配置（INI key=value，每次触发读取）
// 运行时由 CP / Guard 传入 <安装根>\config.ini（与 install.bat 同目录，不复制）；
// 未传路径时默认 C:\ProgramData\PhigrOSCP\config.ini 仅作兼容/单元测试用。
// 文件不存在 / 值非法时全部回退默认值；单个键错误只影响该键。
#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <cwctype>
#include <cstdlib>

#ifndef PHIGR_CONFIG_PATH
#define PHIGR_CONFIG_PATH L"C:\\ProgramData\\PhigrOSCP\\config.ini"
#endif

struct PhigrConfig
{
    // 启动与接管
    bool uiEnabled = true;
    std::wstring openMode = L"map";          // map | password
    bool coverEnabled = true;                // 开机 + Win+L/注销 共用
    int  coverTimeoutMs = 120000;

    // 登录与头像
    std::wstring allowedUsers = L"*";        // * 或空 = 全部；否则逗号分隔用户名
    std::wstring defaultUser;                // 空 = 当前登录用户
    std::wstring avatarSource = L"windows";  // windows | custom | placeholder
    std::wstring avatarPath;
    bool hidePassword = true;                // 输入密码时是否用 * 隐藏（默认开，false = 明文）
    std::wstring pinMode = L"off";           // off | on（v39 实验：on = 自定义界面收集 PIN，向隐藏的原生 LogonUI 模拟键入；旧值 simulate 仍兼容并归一为 on）
    int  pinWrongTimeoutMs = 10000;          // PIN 模式错误判定兜底等待（毫秒，默认 10000）：收到 4625 失败通知立刻判错，收不到才等满该时间

    // 视差
    bool parallaxEnabled = true;
    int  mapDepth = 28;
    int  pBg = 12, pGrid = 30, pTitle = 24, pSide = 40;

    // 音频
    bool audioEnabled = true;
    bool bgmEnabled = true;
    double bgmVolume = 0.55;
    double sfxVolume = 1.0;
    int passwordLowpassHz = 520;

    // 性能 / 调试
    int fps = 30;
    std::wstring logLevel = L"info";         // debug | info | warn | error
    int logKeepDays = 7;

    static void Trim(std::wstring& s)
    {
        size_t a = 0, b = s.size();
        while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
        while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
        s = s.substr(a, b - a);
    }

    static bool ParseBool(const std::wstring& v, bool def)
    {
        std::wstring s = v;
        for (size_t i = 0; i < s.size(); ++i) s[i] = (wchar_t)towlower(s[i]);
        if (s == L"1" || s == L"true" || s == L"yes" || s == L"on") return true;
        if (s == L"0" || s == L"false" || s == L"no" || s == L"off") return false;
        return def;
    }
    static int ParseInt(const std::wstring& v, int def)
    {
        wchar_t* end = nullptr;
        long n = wcstol(v.c_str(), &end, 10);
        if (!end || end == v.c_str()) return def;
        return (int)n;
    }
    static double ParseDouble(const std::wstring& v, double def)
    {
        wchar_t* end = nullptr;
        double d = wcstod(v.c_str(), &end);
        if (!end || end == v.c_str()) return def;
        return d;
    }
    static int Clamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
    static double ClampD(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }

    static std::wstring Utf8ToWide(const std::string& s)
    {
        if (s.empty()) return std::wstring();
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        if (n <= 0) return std::wstring();
        std::wstring w(n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
        return w;
    }

    static PhigrConfig Load(const wchar_t* path = PHIGR_CONFIG_PATH)
    {
        PhigrConfig c;
        HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return c;
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 256 * 1024) { CloseHandle(h); return c; }
        std::string raw((size_t)sz.QuadPart, '\0');
        DWORD got = 0;
        BOOL ok = ReadFile(h, &raw[0], (DWORD)raw.size(), &got, nullptr);
        CloseHandle(h);
        if (!ok) return c;
        raw.resize(got);
        if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF)
            raw = raw.substr(3);

        std::map<std::wstring, std::wstring> kv;
        size_t pos = 0;
        while (pos <= raw.size())
        {
            size_t e = raw.find('\n', pos);
            if (e == std::string::npos) e = raw.size();
            std::wstring line = Utf8ToWide(raw.substr(pos, e - pos));
            pos = e + 1;
            Trim(line);
            if (line.empty() || line[0] == L'#' || line[0] == L';' || line[0] == L'[') continue;
            size_t eq = line.find(L'=');
            if (eq == std::wstring::npos) continue;
            std::wstring k = line.substr(0, eq), v = line.substr(eq + 1);
            Trim(k); Trim(v);
            // 去掉行尾注释（仅在空白 + #/; 之后）
            for (size_t i = 0; i < v.size(); ++i)
            {
                if ((v[i] == L'#' || v[i] == L';') && i > 0 && (v[i - 1] == L' ' || v[i - 1] == L'\t'))
                { v = v.substr(0, i); Trim(v); break; }
            }
            if (v.size() >= 2 && ((v.front() == L'"' && v.back() == L'"') || (v.front() == L'\'' && v.back() == L'\'')))
                v = v.substr(1, v.size() - 2);
            for (size_t i = 0; i < k.size(); ++i) k[i] = (wchar_t)towlower(k[i]);
            kv[k] = v;
        }
        auto get = [&](const wchar_t* key, const std::wstring& def) -> std::wstring {
            auto it = kv.find(key);
            return it == kv.end() ? def : it->second;
        };

        c.uiEnabled = ParseBool(get(L"ui.enabled", L"true"), true);
        {
            std::wstring v = get(L"ui.openmode", L"map");
            for (size_t i = 0; i < v.size(); ++i) v[i] = (wchar_t)towlower(v[i]);
            c.openMode = (v == L"password") ? L"password" : L"map";
        }
        c.coverEnabled = ParseBool(get(L"cover.enabled", L"true"), true);
        c.coverTimeoutMs = Clamp(ParseInt(get(L"cover.timeoutms", L"120000"), 120000), 1000, 600000);

        c.allowedUsers = get(L"login.allowedusers", L"*");
        if (c.allowedUsers.empty()) c.allowedUsers = L"*";
        c.defaultUser = get(L"login.defaultuser", L"");
        {
            std::wstring v = get(L"login.avatarsource", L"windows");
            for (size_t i = 0; i < v.size(); ++i) v[i] = (wchar_t)towlower(v[i]);
            if (v != L"custom" && v != L"placeholder" && v != L"windows") v = L"windows";
            c.avatarSource = v;
        }
        c.avatarPath = get(L"login.avatarpath", L"");
        c.hidePassword = ParseBool(get(L"login.hidepassword", L"true"), true);
        {
            std::wstring v = get(L"login.pinmode", L"off");
            for (size_t i = 0; i < v.size(); ++i) v[i] = (wchar_t)towlower(v[i]);
            c.pinMode = (v == L"on" || v == L"simulate") ? L"on" : L"off";
        }
        c.pinWrongTimeoutMs = Clamp(ParseInt(get(L"login.pinwrongtimeoutms", L"10000"), 10000), 50, 30000);

        c.parallaxEnabled = ParseBool(get(L"ui.parallax.enabled", L"true"), true);
        c.mapDepth = Clamp(ParseInt(get(L"ui.parallax.mapdepth", L"28"), 28), 0, 300);
        c.pBg = Clamp(ParseInt(get(L"ui.parallax.password.bg", L"12"), 12), 0, 300);
        c.pGrid = Clamp(ParseInt(get(L"ui.parallax.password.grid", L"30"), 30), 0, 300);
        c.pTitle = Clamp(ParseInt(get(L"ui.parallax.password.title", L"24"), 24), 0, 300);
        c.pSide = Clamp(ParseInt(get(L"ui.parallax.password.side", L"40"), 40), 0, 300);

        c.audioEnabled = ParseBool(get(L"audio.enabled", L"true"), true);
        c.bgmEnabled = ParseBool(get(L"audio.bgmenabled", L"true"), true);
        c.bgmVolume = ClampD(ParseDouble(get(L"audio.bgmvolume", L"0.55"), 0.55), 0.0, 1.0);
        c.sfxVolume = ClampD(ParseDouble(get(L"audio.sfxvolume", L"1.0"), 1.0), 0.0, 1.0);
        c.passwordLowpassHz = Clamp(ParseInt(get(L"audio.passwordlowpasshz", L"520"), 520), 50, 20000);

        c.fps = Clamp(ParseInt(get(L"performance.fps", L"30"), 30), 1, 240);
        {
            std::wstring v = get(L"debug.loglevel", L"info");
            for (size_t i = 0; i < v.size(); ++i) v[i] = (wchar_t)towlower(v[i]);
            if (v != L"debug" && v != L"info" && v != L"warn" && v != L"error") v = L"info";
            c.logLevel = v;
        }
        c.logKeepDays = Clamp(ParseInt(get(L"debug.logkeepdays", L"7"), 7), 0, 365);
        return c;
    }

    // 是否允许所有账户（"*" / 空）。限制账户名单时由 CP 在确认账户后自行起进程内黑幕，guard 不参与早期遮挡。
    static bool AllowedIsAll(const PhigrConfig& c)
    {
        std::wstring list = c.allowedUsers;
        Trim(list);
        return list.empty() || list == L"*";
    }

    // 用户是否在 login.allowedUsers 白名单里（"*" / 空 / 列表含该用户）
    static bool UserAllowed(const PhigrConfig& c, const std::wstring& user)
    {
        std::wstring list = c.allowedUsers;
        Trim(list);
        if (list.empty() || list == L"*") return true;
        if (user.empty()) return true;   // 还没有用户信息时不先拦截
        size_t pos = 0;
        while (pos <= list.size())
        {
            size_t e = list.find(L',', pos);
            if (e == std::wstring::npos) e = list.size();
            std::wstring one = list.substr(pos, e - pos);
            Trim(one);
            if (!one.empty() && _wcsicmp(one.c_str(), user.c_str()) == 0) return true;
            pos = e + 1;
        }
        return false;
    }

    static int LogLevelNum(const std::wstring& s)
    {
        if (s == L"debug") return 0;
        if (s == L"warn") return 2;
        if (s == L"error") return 3;
        return 1; // info
    }
};