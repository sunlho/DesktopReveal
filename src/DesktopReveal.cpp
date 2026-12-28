#include "DesktopReveal.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif
#ifndef LLMHF_INJECTED
#define LLMHF_INJECTED 0x00000001
#endif
#ifndef LLKHF_INJECTED
#define LLKHF_INJECTED 0x00000010
#endif
#ifndef LLKHF_ALTDOWN
#define LLKHF_ALTDOWN 0x00000020
#endif
#ifndef SWP_ASYNCWINDOWPOS
#define SWP_ASYNCWINDOWPOS 0x4000
#endif
#ifndef SWP_NOOWNERZORDER
#define SWP_NOOWNERZORDER 0x0200
#endif
#ifndef WPF_RESTORETOMAXIMIZED
#define WPF_RESTORETOMAXIMIZED 0x0002
#endif
#ifndef MDT_EFFECTIVE_DPI
#define MDT_EFFECTIVE_DPI 0
#endif

DesktopReveal* DesktopReveal::s_instance = nullptr;
DesktopReveal* DesktopReveal::s_kbInstance = nullptr;

namespace {

constexpr uintptr_t kSelfInjectedMark = 0x44524556; // "DREV"
constexpr UINT kWmReinstallHook = WM_APP + 11;
constexpr UINT kSwpMoveFlags = SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS | SWP_NOOWNERZORDER;

using GetWinDpiCtxFn = DPI_AWARENESS_CONTEXT(WINAPI*)(HWND);
using SetThreadDpiCtxFn = DPI_AWARENESS_CONTEXT(WINAPI*)(DPI_AWARENESS_CONTEXT);
using GetAwarenessFn = DPI_AWARENESS(WINAPI*)(DPI_AWARENESS_CONTEXT);
using GetDpiForWinFn = UINT(WINAPI*)(HWND);
using GetDpiForMonFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);

struct DpiApi {
    GetWinDpiCtxFn getWinCtx = nullptr;
    SetThreadDpiCtxFn setThreadCtx = nullptr;
    GetAwarenessFn getAwareness = nullptr;
    GetDpiForWinFn getDpiForWin = nullptr;
    GetDpiForMonFn getDpiForMon = nullptr;

    static const DpiApi& instance()
    {
        static DpiApi api = []() {
            DpiApi a;
            if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
                a.getWinCtx = reinterpret_cast<GetWinDpiCtxFn>(GetProcAddress(u32, "GetWindowDpiAwarenessContext"));
                a.setThreadCtx = reinterpret_cast<SetThreadDpiCtxFn>(GetProcAddress(u32, "SetThreadDpiAwarenessContext"));
                a.getAwareness = reinterpret_cast<GetAwarenessFn>(GetProcAddress(u32, "GetAwarenessFromDpiAwarenessContext"));
                a.getDpiForWin = reinterpret_cast<GetDpiForWinFn>(GetProcAddress(u32, "GetDpiForWindow"));
            }
            if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
                a.getDpiForMon = reinterpret_cast<GetDpiForMonFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
            }
            return a;
        }();
        return api;
    }
};

class DpiCtxScope {
public:
    explicit DpiCtxScope(HWND h)
    {
        const auto& api = DpiApi::instance();
        if (api.getWinCtx && api.setThreadCtx) {
            if (DPI_AWARENESS_CONTEXT ctx = api.getWinCtx(h)) {
                m_old = api.setThreadCtx(ctx);
            }
        }
    }
    ~DpiCtxScope()
    {
        if (m_old) {
            const auto& api = DpiApi::instance();
            if (api.setThreadCtx) {
                api.setThreadCtx(m_old);
            }
        }
    }
    DpiCtxScope(const DpiCtxScope&) = delete;
    DpiCtxScope& operator=(const DpiCtxScope&) = delete;

private:
    DPI_AWARENESS_CONTEXT m_old = nullptr;
};

double physPerUnit(HWND h)
{
    const auto& api = DpiApi::instance();
    if (!api.getDpiForWin || !api.getDpiForMon) {
        return 1.0;
    }
    const UINT wd = api.getDpiForWin(h);
    UINT mx = 0, my = 0;
    if (wd == 0 || FAILED(api.getDpiForMon(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), MDT_EFFECTIVE_DPI, &mx, &my)) || mx == 0) {
        return 1.0;
    }
    return static_cast<double>(mx) / static_cast<double>(wd);
}

UINT windowDpi(HWND h)
{
    const auto& api = DpiApi::instance();
    if (api.getDpiForWin) {
        const UINT d = api.getDpiForWin(h);
        if (d > 0) {
            return d;
        }
    }
    return 96;
}

int windowAwareness(HWND h)
{
    const auto& api = DpiApi::instance();
    if (api.getWinCtx && api.getAwareness) {
        return static_cast<int>(api.getAwareness(api.getWinCtx(h)));
    }
    return 2; // DPI_AWARENESS_PER_MONITOR_AWARE
}

std::wstring windowClassName(HWND h)
{
    wchar_t buf[64] = {};
    const int n = GetClassNameW(h, buf, static_cast<int>(std::size(buf)));
    return n > 0 ? std::wstring(buf, static_cast<size_t>(n)) : std::wstring();
}

bool isShellClass(const std::wstring& c)
{
    return c == L"Progman" || c == L"WorkerW" || c == L"Shell_TrayWnd"
        || c == L"Shell_SecondaryTrayWnd" || c == L"#32768";
}

bool isFullscreenGameActive()
{
    QUERY_USER_NOTIFICATION_STATE state = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(SHQueryUserNotificationState(&state))) {
        if (state == QUNS_RUNNING_D3D_FULL_SCREEN || state == QUNS_BUSY) {
            return true;
        }
    }
    return false;
}

bool hasVisibleTopWindowClass(const wchar_t* className, bool checkCloaked)
{
    HWND h = nullptr;
    while ((h = FindWindowExW(nullptr, h, className, nullptr)) != nullptr) {
        if (!IsWindowVisible(h)) {
            continue;
        }
        RECT r{};
        if (!GetWindowRect(h, &r) || r.right <= r.left || r.bottom <= r.top) {
            continue;
        }
        if (checkCloaked) {
            int cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
                continue;
            }
        }
        return true;
    }
    return false;
}

bool hasOpenPopupMenu()
{
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (GetGUIThreadInfo(0, &gti)) {
        constexpr DWORD kMenuFlags = GUI_INMENUMODE | GUI_POPUPMENUMODE | GUI_SYSTEMMENUMODE;
        if ((gti.flags & kMenuFlags) != 0 || gti.hwndMenuOwner != nullptr) {
            return true;
        }
    }
    if (hasVisibleTopWindowClass(L"#32768", false)) {
        return true;
    }
    if (hasVisibleTopWindowClass(L"Xaml_WindowedPopupClass", true)) {
        return true;
    }
    if (HWND fg = GetForegroundWindow()) {
        const std::wstring cls = windowClassName(fg);
        if (cls == L"#32768"
            || cls == L"Xaml_WindowedPopupClass"
            || cls == L"PopupHost"
            || cls == L"DropDown"
            || cls == L"Windows.UI.Core.CoreWindow") {
            return true;
        }
    }
    return false;
}

bool isAnyModifierHeld(DWORD kbFlags)
{
    if ((kbFlags & LLKHF_ALTDOWN) != 0) {
        return true;
    }
    return (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0
        || (GetAsyncKeyState(VK_MENU) & 0x8000) != 0
        || (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0
        || (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0
        || (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
}

bool hasActiveTextInput()
{
    GUITHREADINFO gti{};
    gti.cbSize = sizeof(gti);
    if (!GetGUIThreadInfo(0, &gti)) {
        return false;
    }
    if (gti.hwndCaret != nullptr) {
        return true;
    }
    if (gti.hwndFocus) {
        const std::wstring cls = windowClassName(gti.hwndFocus);
        if (cls == L"Edit" || cls == L"RichEdit20W" || cls == L"RICHEDIT50W") {
            return true;
        }
    }
    return false;
}

bool desktopHitAt(POINT p, HWND& outLv)
{
    outLv = nullptr;
    HWND h = WindowFromPoint(p);
    if (!h) {
        return false;
    }
    const std::wstring cls = windowClassName(h);
    if (cls == L"SysListView32") {
        HWND dv = GetParent(h);
        if (!dv || windowClassName(dv) != L"SHELLDLL_DefView") {
            return false;
        }
        HWND top = GetParent(dv);
        if (!top) {
            return false;
        }
        const std::wstring tc = windowClassName(top);
        if (tc == L"Progman" || tc == L"WorkerW") {
            outLv = h;
            return true;
        }
        return false;
    }
    if (cls == L"SHELLDLL_DefView") {
        HWND top = GetParent(h);
        const std::wstring tc = top ? windowClassName(top) : std::wstring();
        return tc == L"Progman" || tc == L"WorkerW";
    }
    return cls == L"Progman" || cls == L"WorkerW";
}

std::wstring stateFilePath()
{
    wchar_t tmp[MAX_PATH + 1] = {};
    const DWORD n = GetTempPathW(MAX_PATH, tmp);
    if (n == 0 || n > MAX_PATH) {
        return L"desktop-reveal.txt";
    }
    std::wstring path(tmp, n);
    if (!path.empty() && path.back() != L'\\' && path.back() != L'/') {
        path.push_back(L'\\');
    }
    path += L"desktop-reveal.txt";
    return path;
}

bool fileExists(const std::wstring& path)
{
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool isFileFromBeforeBoot(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        return false;
    }
    ULARGE_INTEGER writeTime{};
    writeTime.LowPart = data.ftLastWriteTime.dwLowDateTime;
    writeTime.HighPart = data.ftLastWriteTime.dwHighDateTime;

    FILETIME nowFt{};
    GetSystemTimeAsFileTime(&nowFt);
    ULARGE_INTEGER now{};
    now.LowPart = nowFt.dwLowDateTime;
    now.HighPart = nowFt.dwHighDateTime;

    const ULONGLONG uptime100ns = GetTickCount64() * 10000ULL;
    if (now.QuadPart <= uptime100ns) {
        return false;
    }
    return writeTime.QuadPart < (now.QuadPart - uptime100ns);
}

struct RevealItem {
    HWND hwnd = nullptr;
    int x = 0, y = 0, toX = 0, toY = 0;
    int ux = 0, uy = 0, uToX = 0, uToY = 0;
    int w = 0, h = 0;
    int uw = 0, uh = 0;
    int lastX = 0, lastY = 0;
    bool sent = false;
    bool zoomed = false;
    RECT normal{};
    bool mined = false;
    bool minToTray = false;
};

std::string serializeItem(const RevealItem& it)
{
    std::ostringstream oss;
    oss << reinterpret_cast<intptr_t>(it.hwnd)
        << ' ' << it.x << ' ' << it.y << ' ' << it.toX << ' ' << it.toY;
    if (it.zoomed) {
        oss << " 1 " << it.normal.left << ' ' << it.normal.top
            << ' ' << it.normal.right << ' ' << it.normal.bottom;
    }
    oss << " s " << it.w << ' ' << it.h;
    if (it.mined) {
        oss << (it.minToTray ? " mt" : " m");
    }
    return oss.str();
}

bool writeStateFile(const std::vector<RevealItem>& items)
{
    const std::wstring path = stateFilePath();
    std::string content;
    content.reserve(items.size() * 64);
    for (const auto& it : items) {
        content += serializeItem(it);
        content.push_back('\n');
    }
    HANDLE fh = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL ok = WriteFile(fh, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(fh);
    return ok && written == content.size();
}

// 0 不动；1 应用窗口（自己往外推）；2 跟着主人走的对话框
int classifyWindow(HWND h, DWORD ownPid)
{
    if (!IsWindowVisible(h) || IsIconic(h)) {
        return 0;
    }
    const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
    const LONG_PTR st = GetWindowLongPtrW(h, GWL_STYLE);
    const bool appWin = (ex & WS_EX_APPWINDOW) != 0;
    if ((ex & WS_EX_TOOLWINDOW) != 0 && !appWin) {
        return 0;
    }
    if ((ex & WS_EX_TRANSPARENT) != 0 && (ex & WS_EX_LAYERED) != 0) {
        return 0;
    }
    if ((ex & WS_EX_NOACTIVATE) != 0 && !appWin) {
        return 0;
    }
    int cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return 0;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == ownPid) {
        return 0;
    }
    if (isShellClass(windowClassName(h))) {
        return 0;
    }
    RECT r{};
    if (!GetWindowRect(h, &r)) {
        return 0;
    }
    if (r.right - r.left <= 40 || r.bottom - r.top <= 40) {
        return 0;
    }
    const bool caption = (st & WS_CAPTION) == WS_CAPTION;
    const bool appish = caption || appWin
        || (st & (WS_MINIMIZEBOX | WS_MAXIMIZEBOX)) != 0
        || (st & WS_THICKFRAME) != 0;
    HWND owner = GetWindow(h, GW_OWNER);
    if (owner && IsWindowVisible(owner) && !appWin) {
        return 2;
    }
    if (!appish) {
        return 0;
    }
    // 没标题栏且铺满整块屏（视频全屏、无边框全屏游戏）不动
    if (!caption) {
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)
            && r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top
            && r.right >= mi.rcMonitor.right && r.bottom >= mi.rcMonitor.bottom) {
            return 0;
        }
    }
    return 1;
}

std::vector<RECT> allMonitors()
{
    std::vector<RECT> list;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* out = reinterpret_cast<std::vector<RECT>*>(lp);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi)) {
                out->push_back(mi.rcMonitor);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&list));
    return list;
}

bool sameRect(const RECT& a, const RECT& b)
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool ontoOther(const std::vector<RECT>& mons, const RECT& m, const RECT& work, const RECT& r, int side, int peek)
{
    const int w = r.right - r.left;
    const int hh = r.bottom - r.top;
    int l = r.left;
    int t = r.top;
    if (side == 0) {
        l = work.left - w + peek;
    } else if (side == 1) {
        l = work.right - peek;
    } else if (side == 2) {
        t = work.bottom - peek;
    } else {
        t = work.top - hh + peek;
    }
    for (const auto& o : mons) {
        if (sameRect(o, m)) {
            continue;
        }
        const int iw = std::min(l + w, static_cast<int>(o.right)) - std::max(l, static_cast<int>(o.left));
        const int ih = std::min(t + hh, static_cast<int>(o.bottom)) - std::max(t, static_cast<int>(o.top));
        if (iw > 0 && ih > 0) {
            return true;
        }
    }
    return false;
}

bool isSideBlocked(const std::vector<RECT>& mons, const RECT& m, int side)
{
    for (const auto& o : mons) {
        if (sameRect(o, m)) {
            continue;
        }
        const bool vOverlap = o.top < m.bottom && o.bottom > m.top;
        const bool hOverlap = o.left < m.right && o.right > m.left;
        if (side == 0 && o.right == m.left && vOverlap) {
            return true;
        }
        if (side == 1 && o.left == m.right && vOverlap) {
            return true;
        }
        if (side == 2 && o.top == m.bottom && hOverlap) {
            return true;
        }
        if (side == 3 && o.bottom == m.top && hOverlap) {
            return true;
        }
    }
    return false;
}

void animateItems(std::vector<RevealItem>& items, bool goingOut)
{
    constexpr double kDurMs = 300.0;
    std::unordered_map<int, std::vector<RevealItem*>> groups;
    std::vector<RevealItem*> hung;

    for (auto& it : items) {
        if (IsHungAppWindow(it.hwnd)) {
            hung.push_back(&it);
            continue;
        }
        const double ppu = physPerUnit(it.hwnd);
        const int aw = windowAwareness(it.hwnd);
        {
            DpiCtxScope scope(it.hwnd);
            RECT r{};
            if (GetWindowRect(it.hwnd, &r)) {
                const int dx = static_cast<int>(std::lround((it.toX - it.x) / ppu));
                const int dy = static_cast<int>(std::lround((it.toY - it.y) / ppu));
                it.ux = r.left;
                it.uy = r.top;
                it.uToX = r.left + dx;
                it.uToY = r.top + dy;
                it.uw = r.right - r.left;
                it.uh = r.bottom - r.top;
            } else {
                it.ux = it.x;
                it.uy = it.y;
                it.uToX = it.toX;
                it.uToY = it.toY;
                it.uw = it.w;
                it.uh = it.h;
            }
        }
        it.sent = false;
        groups[aw].push_back(&it);
    }

    timeBeginPeriod(1);
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        const double nowMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const double t = std::min(1.0, nowMs / kDurMs);
        const double e = goingOut
            ? (t < 0.5 ? 4.0 * t * t * t : 1.0 - std::pow(-2.0 * t + 2.0, 3.0) / 2.0)
            : (1.0 - std::pow(1.0 - t, 3.0));

        for (auto& [aw, vec] : groups) {
            if (vec.empty()) {
                continue;
            }
            DpiCtxScope scope(vec.front()->hwnd);
            for (RevealItem* it : vec) {
                const int x = static_cast<int>(std::lround(it->ux + (it->uToX - it->ux) * e));
                const int y = static_cast<int>(std::lround(it->uy + (it->uToY - it->uy) * e));
                if (it->sent && t < 1.0) {
                    RECT cr{};
                    if (GetWindowRect(it->hwnd, &cr) && (cr.left != it->lastX || cr.top != it->lastY)) {
                        continue;
                    }
                }
                SetWindowPos(it->hwnd, nullptr, x, y, it->uw, it->uh, kSwpMoveFlags);
                it->sent = true;
                it->lastX = x;
                it->lastY = y;
            }
        }

        if (t >= 1.0) {
            break;
        }
        if (FAILED(DwmFlush())) {
            Sleep(7);
        }
    }
    timeEndPeriod(1);

    for (RevealItem* it : hung) {
        RECT hr{};
        if (GetWindowRect(it->hwnd, &hr)) {
            SetWindowPos(it->hwnd, nullptr, it->toX, it->toY, hr.right - hr.left, hr.bottom - hr.top, kSwpMoveFlags);
        }
    }
}

void snapItems(const std::vector<RevealItem>& items)
{
    for (const auto& it : items) {
        if (!IsWindow(it.hwnd)) {
            continue;
        }
        int cw = it.w > 0 ? it.w : 0;
        int ch = it.h > 0 ? it.h : 0;
        RECT hr{};
        if ((cw <= 0 || ch <= 0) && GetWindowRect(it.hwnd, &hr)) {
            cw = hr.right - hr.left;
            ch = hr.bottom - hr.top;
        }
        const UINT flags = (it.w > 0 && it.h > 0 && !it.zoomed)
            ? (SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS)
            : kSwpMoveFlags;
        SetWindowPos(it.hwnd, nullptr, it.toX, it.toY, cw, ch, flags);
    }
}

void restoreZoomed(const std::vector<RevealItem>& items)
{
    HWND fg = GetForegroundWindow();
    bool touched = false;
    for (const auto& it : items) {
        if (!it.zoomed || !IsWindow(it.hwnd) || IsIconic(it.hwnd)) {
            continue;
        }
        WINDOWPLACEMENT wp{};
        wp.length = sizeof(wp);
        if (!GetWindowPlacement(it.hwnd, &wp)) {
            continue;
        }
        if (IsZoomed(it.hwnd) && sameRect(wp.rcNormalPosition, it.normal)) {
            continue;
        }
        wp.rcNormalPosition = it.normal;
        wp.showCmd = SW_SHOWMAXIMIZED;
        SetWindowPlacement(it.hwnd, &wp);
        touched = true;
    }
    if (touched && fg && GetForegroundWindow() != fg) {
        SetForegroundWindow(fg);
    }
}

void restoreSizesInstant(const std::vector<RevealItem>& items)
{
    for (const auto& it : items) {
        if (it.w <= 0 || it.h <= 0 || it.zoomed || !IsWindow(it.hwnd) || IsIconic(it.hwnd) || IsZoomed(it.hwnd)) {
            continue;
        }
        RECT r{};
        if (!GetWindowRect(it.hwnd, &r)) {
            continue;
        }
        if (r.left == it.toX && r.top == it.toY && (r.right - r.left) == it.w && (r.bottom - r.top) == it.h) {
            continue;
        }
        SetWindowPos(it.hwnd, nullptr, it.toX, it.toY, it.w, it.h,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
    }
}

bool parseInt64(const std::string& s, int64_t& out)
{
    char* end = nullptr;
    errno = 0;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        return false;
    }
    out = static_cast<int64_t>(v);
    return true;
}

bool parseInt(const std::string& s, int& out)
{
    int64_t v = 0;
    if (!parseInt64(s, v)) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

std::vector<RevealItem> loadAndRemoveStateFile()
{
    std::vector<RevealItem> items;
    const std::wstring path = stateFilePath();
    if (!fileExists(path)) {
        return items;
    }
    if (isFileFromBeforeBoot(path)) {
        DeleteFileW(path.c_str());
        return items;
    }

    std::string raw;
    {
        HANDLE fh = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz{};
            if (GetFileSizeEx(fh, &sz) && sz.QuadPart > 0 && sz.QuadPart < 4 * 1024 * 1024) {
                raw.resize(static_cast<size_t>(sz.QuadPart));
                DWORD read = 0;
                if (ReadFile(fh, raw.data(), static_cast<DWORD>(raw.size()), &read, nullptr)) {
                    raw.resize(read);
                } else {
                    raw.clear();
                }
            }
            CloseHandle(fh);
        }
    }
    DeleteFileW(path.c_str());

    std::istringstream iss(raw);
    std::string line;
    while (std::getline(iss, line)) {
        std::vector<std::string> p;
        std::istringstream ls(line);
        std::string tok;
        while (ls >> tok) {
            p.push_back(std::move(tok));
        }
        if (p.empty()) {
            continue;
        }
        bool mined = false;
        bool minToTray = false;
        if (p.back() == "m" || p.back() == "mt") {
            mined = true;
            minToTray = (p.back() == "mt");
            p.pop_back();
        }
        int sw = 0, sh = 0;
        if (p.size() >= 8 && p[p.size() - 3] == "s") {
            parseInt(p[p.size() - 2], sw);
            parseInt(p[p.size() - 1], sh);
            p.resize(p.size() - 3);
        }
        if (p.size() != 5 && p.size() != 10) {
            continue;
        }
        int64_t hwndVal = 0;
        int origX = 0, origY = 0, pushedX = 0, pushedY = 0;
        if (!parseInt64(p[0], hwndVal) || !parseInt(p[1], origX) || !parseInt(p[2], origY)
            || !parseInt(p[3], pushedX) || !parseInt(p[4], pushedY)) {
            continue;
        }
        HWND h = reinterpret_cast<HWND>(static_cast<intptr_t>(hwndVal));
        if (!IsWindow(h)) {
            continue;
        }
        bool zoomed = (p.size() == 10 && p[5] == "1");
        RECT normal{};
        if (zoomed) {
            int l = 0, t = 0, r = 0, b = 0;
            if (parseInt(p[6], l) && parseInt(p[7], t) && parseInt(p[8], r) && parseInt(p[9], b)) {
                normal = RECT{l, t, r, b};
            } else {
                zoomed = false;
            }
        }
        if (mined) {
            if (IsIconic(h) || (minToTray && !IsWindowVisible(h))) {
                ShowWindowAsync(h, SW_SHOWNOACTIVATE);
            }
            continue;
        }
        if (IsIconic(h) && zoomed) {
            WINDOWPLACEMENT wpz{};
            wpz.length = sizeof(wpz);
            if (GetWindowPlacement(h, &wpz)) {
                wpz.rcNormalPosition = normal;
                wpz.flags |= WPF_RESTORETOMAXIMIZED;
                wpz.showCmd = SW_SHOWMINIMIZED;
                SetWindowPlacement(h, &wpz);
            }
            continue;
        }
        if (IsIconic(h)) {
            WINDOWPLACEMENT wp{};
            wp.length = sizeof(wp);
            if (GetWindowPlacement(h, &wp)) {
                OffsetRect(&wp.rcNormalPosition, origX - pushedX, origY - pushedY);
                wp.showCmd = SW_SHOWMINIMIZED;
                SetWindowPlacement(h, &wp);
            }
            continue;
        }
        RECT cur{};
        if (!GetWindowRect(h, &cur)) {
            continue;
        }
        RevealItem it;
        it.hwnd = h;
        it.x = cur.left;
        it.y = cur.top;
        it.toX = origX;
        it.toY = origY;
        it.zoomed = zoomed;
        it.normal = normal;
        it.w = sw;
        it.h = sh;
        items.push_back(it);
    }
    return items;
}

std::vector<RevealItem> collectRevealItems()
{
    struct EnumCtx {
        DWORD ownPid = GetCurrentProcessId();
        std::vector<RECT> mons = allMonitors();
        std::unordered_map<uint64_t, std::array<int, 4>> balance;
        std::vector<RevealItem> items;
        std::vector<HWND> followers;
    } ctx;

    EnumWindows(
        [](HWND h, LPARAM lp) -> BOOL {
            auto& c = *reinterpret_cast<EnumCtx*>(lp);
            const int kind = classifyWindow(h, c.ownPid);
            if (kind == 2) {
                c.followers.push_back(h);
                return TRUE;
            }
            if (kind != 1) {
                return TRUE;
            }
            RECT r{};
            if (!GetWindowRect(h, &r)) {
                return TRUE;
            }
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) {
                return TRUE;
            }
            const RECT& m = mi.rcMonitor;
            const RECT& work = mi.rcWork;
            const UINT dpi = windowDpi(h);
            const int peek = static_cast<int>(std::lround(40.0 * dpi / 96.0));
            const int w = r.right - r.left;
            const int hh = r.bottom - r.top;

            const double nx = ((r.left + r.right) / 2.0 - (m.left + m.right) / 2.0) / std::max(1.0, (m.right - m.left) / 2.0);
            const bool canSide[4] = {
                !isSideBlocked(c.mons, m, 0) && !ontoOther(c.mons, m, work, r, 0, peek),
                !isSideBlocked(c.mons, m, 1) && !ontoOther(c.mons, m, work, r, 1, peek),
                !isSideBlocked(c.mons, m, 2) && !ontoOther(c.mons, m, work, r, 2, peek),
                !isSideBlocked(c.mons, m, 3) && !ontoOther(c.mons, m, work, r, 3, peek),
            };
            const uint64_t monKey = (static_cast<uint64_t>(static_cast<uint32_t>(m.left)) << 32)
                | static_cast<uint32_t>(m.top);
            std::array<int, 4>& bal = c.balance[monKey];

            // 优先左右避让（含竖屏与双屏场景），仅当左右两侧都不可用时才回退到下/上避让
            int side = -1;
            if (canSide[0] && canSide[1]) {
                side = (std::abs(nx) < 0.12)
                    ? (bal[0] <= bal[1] ? 0 : 1)
                    : (nx < 0 ? 0 : 1);
            } else if (canSide[0]) {
                side = 0;
            } else if (canSide[1]) {
                side = 1;
            } else if (canSide[2]) {
                side = 2;
            } else if (canSide[3]) {
                side = 3;
            }
            if (side < 0) {
                return TRUE;
            }
            bal[side]++;

            int toX = r.left;
            int toY = r.top;
            if (side == 0) {
                toX = work.left - w + peek;
            } else if (side == 1) {
                toX = work.right - peek;
            } else if (side == 2) {
                toY = work.bottom - peek;
            } else {
                toY = work.top - hh + peek;
            }

            RevealItem item;
            item.hwnd = h;
            item.x = r.left;
            item.y = r.top;
            item.toX = toX;
            item.toY = toY;
            item.w = w;
            item.h = hh;
            if (IsZoomed(h)) {
                WINDOWPLACEMENT wp0{};
                wp0.length = sizeof(wp0);
                if (GetWindowPlacement(h, &wp0)) {
                    item.zoomed = true;
                    item.normal = wp0.rcNormalPosition;
                }
            }
            c.items.push_back(item);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    std::unordered_map<HWND, size_t> byHwnd;
    byHwnd.reserve(ctx.items.size() + ctx.followers.size());
    for (size_t i = 0; i < ctx.items.size(); ++i) {
        byHwnd[ctx.items[i].hwnd] = i;
    }
    for (HWND f : ctx.followers) {
        size_t mainIdx = static_cast<size_t>(-1);
        HWND o = GetWindow(f, GW_OWNER);
        for (int i = 0; i < 8 && o && mainIdx == static_cast<size_t>(-1); ++i) {
            if (auto it = byHwnd.find(o); it != byHwnd.end()) {
                mainIdx = it->second;
            }
            o = GetWindow(o, GW_OWNER);
        }
        if (mainIdx == static_cast<size_t>(-1)) {
            if (auto it = byHwnd.find(GetAncestor(f, GA_ROOTOWNER)); it != byHwnd.end()) {
                mainIdx = it->second;
            }
        }
        if (mainIdx == static_cast<size_t>(-1)) {
            continue;
        }
        RECT fr{};
        if (!GetWindowRect(f, &fr)) {
            continue;
        }
        RevealItem fi;
        fi.hwnd = f;
        fi.x = fr.left;
        fi.y = fr.top;
        fi.toX = fr.left + (ctx.items[mainIdx].toX - ctx.items[mainIdx].x);
        fi.toY = fr.top + (ctx.items[mainIdx].toY - ctx.items[mainIdx].y);
        fi.w = fr.right - fr.left;
        fi.h = fr.bottom - fr.top;
        byHwnd[f] = ctx.items.size();
        ctx.items.push_back(fi);
    }
    return ctx.items;
}

} // namespace

DesktopReveal::~DesktopReveal()
{
    stop();
}

void DesktopReveal::start()
{
    if (m_started.exchange(true)) {
        return;
    }
    m_stopWorker = false;
    m_workerThread = std::thread(&DesktopReveal::workerThreadMain, this);
    if (fileExists(stateFilePath())) {
        enqueueAction(PendingAction::RevealOff);
    }
    if (m_enabled.load(std::memory_order_acquire)) {
        startHookThread();
    }
}

void DesktopReveal::stop()
{
    if (!m_started.exchange(false)) {
        return;
    }
    stopHookThread();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopWorker = true;
        m_pending = PendingAction::None;
        m_generation.fetch_add(1, std::memory_order_acq_rel);
    }
    m_cv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
    restoreEmergency();
    m_revealed.store(false, std::memory_order_release);
}

void DesktopReveal::setEnabled(bool enabled)
{
    if (m_enabled.exchange(enabled) == enabled) {
        return;
    }
    if (m_started.load(std::memory_order_acquire)) {
        if (enabled) {
            startHookThread();
        } else {
            stopHookThread();
            if (isRevealed() || fileExists(stateFilePath())) {
                enqueueAction(PendingAction::RevealOff);
            }
        }
    }
}

void DesktopReveal::toggle()
{
    if (m_started.load(std::memory_order_acquire)) {
        enqueueAction(PendingAction::Toggle);
    }
}

void DesktopReveal::revealOn()
{
    if (m_started.load(std::memory_order_acquire)) {
        enqueueAction(PendingAction::RevealOn);
    }
}

void DesktopReveal::revealOff()
{
    if (m_started.load(std::memory_order_acquire)) {
        enqueueAction(PendingAction::RevealOff);
    }
}

void DesktopReveal::onForegroundChanged(HWND hwnd)
{
    if (!m_revealed.load(std::memory_order_acquire) || !hwnd || !IsWindow(hwnd)) {
        return;
    }
    if (classifyWindow(hwnd, GetCurrentProcessId()) != 0) {
        enqueueAction(PendingAction::RevealOff);
    }
}

void DesktopReveal::reinstallHook()
{
    const DWORD tid = m_hookThreadId.load(std::memory_order_acquire);
    if (tid != 0 && tid != GetCurrentThreadId()) {
        PostThreadMessageW(tid, kWmReinstallHook, 0, 0);
    }
}

void DesktopReveal::restoreEmergency()
{
    static std::atomic_flag restoring = ATOMIC_FLAG_INIT;
    if (restoring.test_and_set(std::memory_order_acq_rel)) {
        return;
    }
    if (fileExists(stateFilePath())) {
        const auto items = loadAndRemoveStateFile();
        if (!items.empty()) {
            snapItems(items);
            restoreZoomed(items);
            restoreSizesInstant(items);
        }
    }
    restoring.clear(std::memory_order_release);
}

void DesktopReveal::startHookThread()
{
    if (m_hookThread.joinable()) {
        return;
    }
    m_hookThreadId.store(0, std::memory_order_release);
    s_instance = this;
    m_hookThread = std::thread(&DesktopReveal::hookThreadMain, this);
}

void DesktopReveal::stopHookThread()
{
    if (!m_hookThread.joinable()) {
        return;
    }
    for (int i = 0; i < 100 && m_hookThreadId.load(std::memory_order_acquire) == 0; ++i) {
        Sleep(1);
    }
    const DWORD tid = m_hookThreadId.load(std::memory_order_acquire);
    if (tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    m_hookThread.join();
    m_hookThreadId.store(0, std::memory_order_release);
    if (s_instance == this) {
        s_instance = nullptr;
    }
}

void DesktopReveal::hookThreadMain()
{
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    m_hookThreadId.store(GetCurrentThreadId(), std::memory_order_release);

    auto installHook = [this]() -> bool {
        if (m_hook) {
            UnhookWindowsHookEx(m_hook);
            m_hook = nullptr;
        }
        m_lArmed = false;
        m_lDownLv = nullptr;
        m_hook = SetWindowsHookExW(WH_MOUSE_LL, &DesktopReveal::mouseHookProc, GetModuleHandleW(nullptr), 0);
        return m_hook != nullptr;
    };

    auto ensureHookWithRetry = [&]() -> bool {
        while (!installHook()) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 500, QS_ALLINPUT);
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    return false;
                }
                if (msg.hwnd == nullptr && msg.message == kWmReinstallHook) {
                    continue;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        return true;
    };

    if (!ensureHookWithRetry()) {
        return;
    }

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == nullptr && msg.message == kWmReinstallHook) {
            if (!ensureHookWithRetry()) {
                break;
            }
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (m_hook) {
        UnhookWindowsHookEx(m_hook);
        m_hook = nullptr;
    }
}

LRESULT CALLBACK DesktopReveal::mouseHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    DesktopReveal* self = s_instance;
    if (code >= 0 && self && (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONUP)) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        const bool isSelfInjected = (ms->flags & LLMHF_INJECTED) != 0
            && static_cast<uintptr_t>(ms->dwExtraInfo) == kSelfInjectedMark;
        if (!isSelfInjected) {
            if (wParam == WM_LBUTTONDOWN) {
                self->m_lArmed = false;
                self->m_lDownLv = nullptr;
                HWND lv = nullptr;
                if (self->m_enabled.load(std::memory_order_acquire)
                    && !hasOpenPopupMenu()
                    && desktopHitAt(ms->pt, lv)) {
                    self->m_lArmed = true;
                    self->m_lDownLv = lv;
                    self->m_lDownPt = ms->pt;
                    self->m_lDownTime = ms->time;
                }
            } else if (wParam == WM_LBUTTONUP && self->m_lArmed) {
                self->m_lArmed = false;
                const int dx = ms->pt.x - self->m_lDownPt.x;
                const int dy = ms->pt.y - self->m_lDownPt.y;
                const DWORD heldMs = ms->time - self->m_lDownTime;
                const DWORD sinceLastMs = ms->time - self->m_lastClickTime;
                if (dx * dx + dy * dy <= 25 && heldMs < 500 && (!self->m_hasLastClick || sinceLastMs > 450)) {
                    self->m_lastClickTime = ms->time;
                    self->m_hasLastClick = true;
                    const ClickCandidate cand{self->m_lDownLv, self->m_lDownPt};
                    self->enqueueAction(PendingAction::CheckClick, &cand);
                }
            }
        }
    }
    return CallNextHookEx(self ? self->m_hook : nullptr, code, wParam, lParam);
}

void DesktopReveal::startKbHookThread()
{
    if (m_kbHookThread.joinable()) {
        return;
    }
    m_kbHookThreadId.store(0, std::memory_order_release);
    s_kbInstance = this;
    m_kbHookThread = std::thread(&DesktopReveal::kbHookThreadMain, this);
}

void DesktopReveal::stopKbHookThread()
{
    if (!m_kbHookThread.joinable()) {
        return;
    }
    for (int i = 0; i < 100 && m_kbHookThreadId.load(std::memory_order_acquire) == 0; ++i) {
        Sleep(1);
    }
    const DWORD tid = m_kbHookThreadId.load(std::memory_order_acquire);
    if (tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    m_kbHookThread.join();
    m_kbHookThreadId.store(0, std::memory_order_release);
    if (s_kbInstance == this) {
        s_kbInstance = nullptr;
    }
}

void DesktopReveal::kbHookThreadMain()
{
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    m_kbHookThreadId.store(GetCurrentThreadId(), std::memory_order_release);

    m_spaceSwallowed = false;
    m_kbHook = SetWindowsHookExW(WH_KEYBOARD_LL, &DesktopReveal::keyboardHookProc, GetModuleHandleW(nullptr), 0);
    if (!m_kbHook) {
        return;
    }

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(m_kbHook);
    m_kbHook = nullptr;
    m_spaceSwallowed = false;
}

LRESULT CALLBACK DesktopReveal::keyboardHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    DesktopReveal* self = s_kbInstance;
    if (code >= 0 && self) {
        const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        if (isDown || isUp) {
            const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            const bool isInjected = (kb->flags & LLKHF_INJECTED) != 0;
            if (!isInjected && kb->vkCode == VK_SPACE) {
                if (isDown) {
                    if (self->m_spaceSwallowed) {
                        return 1;
                    }
                    if (self->m_revealed.load(std::memory_order_acquire)
                        && !isAnyModifierHeld(kb->flags)
                        && !hasOpenPopupMenu()
                        && !hasActiveTextInput()) {
                        self->m_spaceSwallowed = true;
                        self->enqueueAction(PendingAction::RevealOff);
                        return 1;
                    }
                } else if (self->m_spaceSwallowed) {
                    self->m_spaceSwallowed = false;
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(self ? self->m_kbHook : nullptr, code, wParam, lParam);
}

void DesktopReveal::enqueueAction(PendingAction action, const ClickCandidate* click)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopWorker) {
            return;
        }
        m_pending = action;
        if (click) {
            m_pendingClick = *click;
        }
        m_generation.fetch_add(1, std::memory_order_acq_rel);
    }
    m_cv.notify_one();
}

bool DesktopReveal::interruptibleSleep(int ms, uint64_t expectedGen)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    const bool interrupted = m_cv.wait_for(
        lock, std::chrono::milliseconds(ms),
        [this, expectedGen]() {
            return m_stopWorker || m_generation.load(std::memory_order_acquire) != expectedGen;
        });
    return !interrupted;
}

bool DesktopReveal::isEmptyDesktopSpot(HWND lv, POINT screenPt)
{
    if (!lv || !IsWindow(lv)) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(lv, &pid);
    if (pid == 0) {
        return false;
    }
    if (pid != m_remotePid || !m_remoteBuf) {
        cleanupRemoteBuffer();
        m_remoteProc = OpenProcess(PROCESS_VM_OPERATION | PROCESS_VM_READ | PROCESS_VM_WRITE, FALSE, pid);
        if (m_remoteProc) {
            m_remoteBuf = VirtualAllocEx(m_remoteProc, nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        }
        m_remotePid = pid;
        if (!m_remoteBuf) {
            cleanupRemoteBuffer();
            return false;
        }
    }
    POINT c = screenPt;
    if (!ScreenToClient(lv, &c)) {
        return false;
    }
    LVHITTESTINFO info{};
    info.pt = c;
    info.iItem = -1;
    SIZE_T written = 0;
    if (!WriteProcessMemory(m_remoteProc, m_remoteBuf, &info, sizeof(info), &written)) {
        cleanupRemoteBuffer();
        return false;
    }
    DWORD_PTR res = 0;
    if (SendMessageTimeoutW(lv, LVM_HITTEST, 0, reinterpret_cast<LPARAM>(m_remoteBuf), SMTO_ABORTIFHUNG, 120, &res) == 0) {
        return false;
    }
    return static_cast<intptr_t>(res) < 0;
}

void DesktopReveal::cleanupRemoteBuffer()
{
    if (m_remoteProc) {
        if (m_remoteBuf) {
            VirtualFreeEx(m_remoteProc, m_remoteBuf, 0, MEM_RELEASE);
            m_remoteBuf = nullptr;
        }
        CloseHandle(m_remoteProc);
        m_remoteProc = nullptr;
    }
    m_remotePid = 0;
}

void DesktopReveal::workerThreadMain()
{
    for (;;) {
        PendingAction action = PendingAction::None;
        ClickCandidate click{};
        uint64_t gen = 0;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait(lock, [this]() { return m_stopWorker || m_pending != PendingAction::None; });
            if (m_stopWorker) {
                break;
            }
            action = m_pending;
            click = m_pendingClick;
            m_pending = PendingAction::None;
            gen = m_generation.load(std::memory_order_acquire);
        }

        if (action == PendingAction::CheckClick) {
            if (!m_enabled.load(std::memory_order_acquire) || isFullscreenGameActive()) {
                continue;
            }
            if (click.listView && !isEmptyDesktopSpot(click.listView, click.pt)) {
                continue;
            }
            action = PendingAction::Toggle;
        }

        if (action == PendingAction::Toggle) {
            action = (m_revealed.load(std::memory_order_acquire) || fileExists(stateFilePath()))
                ? PendingAction::RevealOff
                : PendingAction::RevealOn;
        }

        if (action == PendingAction::RevealOn) {
            if (fileExists(stateFilePath())) {
                m_revealed.store(true, std::memory_order_release);
                startKbHookThread();
                continue;
            }
            auto items = collectRevealItems();
            if (items.empty()) {
                m_revealed.store(false, std::memory_order_release);
                stopKbHookThread();
                continue;
            }
            if (!writeStateFile(items)) {
                continue;
            }
            m_revealed.store(true, std::memory_order_release);
            startKbHookThread();
            animateItems(items, true);

            if (!interruptibleSleep(150, gen)) {
                continue;
            }
            bool anyMin = false;
            for (auto& it : items) {
                if (!IsWindow(it.hwnd) || IsIconic(it.hwnd) || IsHungAppWindow(it.hwnd)) {
                    continue;
                }
                RECT r{};
                if (!GetWindowRect(it.hwnd, &r)) {
                    continue;
                }
                const int need = std::abs(it.toX - it.x) + std::abs(it.toY - it.y);
                const int got = std::abs(r.left - it.x) + std::abs(r.top - it.y);
                if (need < 40 || got * 2 >= need) {
                    continue;
                }
                it.mined = true;
                anyMin = true;
                ShowWindowAsync(it.hwnd, SW_SHOWMINNOACTIVE);
            }
            if (anyMin) {
                writeStateFile(items);
                if (!interruptibleSleep(450, gen)) {
                    continue;
                }
                for (auto& it : items) {
                    if (it.mined && IsWindow(it.hwnd) && !IsWindowVisible(it.hwnd)) {
                        it.minToTray = true;
                    }
                }
                writeStateFile(items);
            }
        } else if (action == PendingAction::RevealOff) {
            stopKbHookThread();
            auto items = loadAndRemoveStateFile();
            m_revealed.store(false, std::memory_order_release);
            if (items.empty()) {
                continue;
            }
            animateItems(items, false);
            restoreZoomed(items);
            restoreSizesInstant(items);
            for (int delayMs : {150, 350}) {
                if (!interruptibleSleep(delayMs, gen)) {
                    break;
                }
                restoreSizesInstant(items);
            }
        }
    }

    stopKbHookThread();
    cleanupRemoteBuffer();
}
