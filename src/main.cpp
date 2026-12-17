#include "DesktopReveal.h"

#include <shellapi.h>

#include <cmath>
#include <cstdint>
#include <string>

namespace {

constexpr wchar_t kAppName[] = L"DesktopReveal";
constexpr wchar_t kWindowClass[] = L"DesktopRevealTrayWindowClass";
constexpr wchar_t kMutexName[] = L"Local\\DesktopReveal.SingleInstance";
constexpr wchar_t kRegConfigKey[] = L"Software\\DesktopReveal";
constexpr wchar_t kRegRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

constexpr UINT kTrayIconId = 1;
constexpr UINT kWmTrayIcon = WM_APP + 1;

constexpr UINT kCmdToggleEnable = 1001;
constexpr UINT kCmdToggleAutoStart = 1002;
constexpr UINT kCmdToggleNow = 1003;
constexpr UINT kCmdExit = 1004;

DesktopReveal* g_reveal = nullptr;
HICON g_trayIcon = nullptr;
UINT g_taskbarCreatedMsg = 0;
HWINEVENTHOOK g_fgHook = nullptr;
bool g_trayAdded = false;

LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS*)
{
    DesktopReveal::restoreEmergency();
    return EXCEPTION_CONTINUE_SEARCH;
}

std::wstring selfExePath()
{
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return n > 0 ? std::wstring(buf, n) : std::wstring();
}

bool readEnabledSetting()
{
    DWORD val = 1;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegConfigKey, L"Enabled", RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val != 0;
    }
    return true;
}

void writeEnabledSetting(bool enabled)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegConfigKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
        const DWORD val = enabled ? 1 : 0;
        RegSetValueExW(key, L"Enabled", 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(key);
    }
}

bool isAutoStartEnabled()
{
    DWORD type = 0;
    return RegGetValueW(HKEY_CURRENT_USER, kRegRunKey, kAppName, RRF_RT_REG_SZ, &type, nullptr, nullptr) == ERROR_SUCCESS;
}

void setAutoStartEnabled(bool enabled)
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRegRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS) {
        return;
    }
    if (enabled) {
        const std::wstring exe = selfExePath();
        if (!exe.empty()) {
            const std::wstring cmd = L"\"" + exe + L"\"";
            RegSetValueExW(key, kAppName, 0, REG_SZ,
                           reinterpret_cast<const BYTE*>(cmd.c_str()),
                           static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(key, kAppName);
    }
    RegCloseKey(key);
}

// 运行时绘制一枚 32x32 32-bit ARGB 极简「窗口向两侧推开」托盘图标（无需外部 .ico 文件）
HICON createTrayIcon()
{
    constexpr int kSize = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = kSize;
    bi.bV5Height = -kSize; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    uint32_t* pixels = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP colorBmp = CreateDIBSection(hdc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS,
                                        reinterpret_cast<void**>(&pixels), nullptr, 0);
    ReleaseDC(nullptr, hdc);
    if (!colorBmp || !pixels) {
        return LoadIconW(nullptr, IDI_APPLICATION);
    }

    auto setPx = [&](int x, int y, uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
        if (x < 0 || x >= kSize || y < 0 || y >= kSize) {
            return;
        }
        pixels[y * kSize + x] = (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
    };

    auto inRoundRect = [](double x, double y, double l, double t, double r, double b, double rad) {
        const double cx = (x < l + rad) ? (l + rad) : (x > r - rad ? r - rad : x);
        const double cy = (y < t + rad) ? (t + rad) : (y > b - rad ? b - rad : y);
        const double dx = x - cx;
        const double dy = y - cy;
        return dx * dx + dy * dy <= rad * rad;
    };

    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            const double px = x + 0.5;
            const double py = y + 0.5;
            if (!inRoundRect(px, py, 2.0, 4.0, 30.0, 28.0, 6.0)) {
                setPx(x, y, 0, 0, 0, 0);
                continue;
            }
            // 深蓝灰圆角底板（浅/深色任务栏均清晰）
            const bool isBorder = !inRoundRect(px, py, 3.6, 5.6, 28.4, 26.4, 4.6);
            if (isBorder) {
                setPx(x, y, 255, 226, 232, 240);
                continue;
            }
            // 左右两个向边缘避让的白色窗口条
            const bool leftPane = inRoundRect(px, py, 6.0, 9.0, 11.2, 23.0, 2.0);
            const bool rightPane = inRoundRect(px, py, 20.8, 9.0, 26.0, 23.0, 2.0);
            if (leftPane || rightPane) {
                setPx(x, y, 255, 255, 255, 255);
            } else {
                // 中心渐变蓝底
                const double t = (py - 4.0) / 24.0;
                const uint8_t r = static_cast<uint8_t>(28 + t * 18);
                const uint8_t g = static_cast<uint8_t>(118 + t * 28);
                const uint8_t b = static_cast<uint8_t>(224 - t * 22);
                setPx(x, y, 255, r, g, b);
            }
        }
    }

    HBITMAP maskBmp = CreateBitmap(kSize, kSize, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = colorBmp;
    ii.hbmMask = maskBmp;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(colorBmp);
    DeleteObject(maskBmp);
    return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}

void addTrayIcon(HWND hwnd)
{
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kWmTrayIcon;
    nid.hIcon = g_trayIcon;
    lstrcpynW(nid.szTip, L"DesktopReveal - 单击壁纸显示桌面", static_cast<int>(std::size(nid.szTip)));
    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

void removeTrayIcon(HWND hwnd)
{
    if (!g_trayAdded) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd;
    nid.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    g_trayAdded = false;
}

void showContextMenu(HWND hwnd)
{
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }
    const bool enabled = g_reveal && g_reveal->isEnabled();
    const bool autoStart = isAutoStartEnabled();
    const bool revealed = g_reveal && g_reveal->isRevealed();

    AppendMenuW(menu, MF_STRING | (enabled ? MF_CHECKED : MF_UNCHECKED), kCmdToggleEnable, L"单击壁纸以显示桌面");
    AppendMenuW(menu, MF_STRING | (autoStart ? MF_CHECKED : MF_UNCHECKED), kCmdToggleAutoStart, L"开机自动启动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdToggleNow, revealed ? L"恢复所有窗口" : L"立即显示桌面");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kCmdExit, L"退出");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenuEx(menu, TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

void CALLBACK fgWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD)
{
    if (event == EVENT_SYSTEM_FOREGROUND && idObject == OBJID_WINDOW && idChild == CHILDID_SELF && g_reveal) {
        g_reveal->onForegroundChanged(hwnd);
    }
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (g_taskbarCreatedMsg != 0 && msg == g_taskbarCreatedMsg) {
        addTrayIcon(hwnd);
        return 0;
    }

    switch (msg) {
    case kWmTrayIcon:
        if (LOWORD(lParam) == WM_LBUTTONUP && g_reveal) {
            g_reveal->toggle();
        } else if (LOWORD(lParam) == WM_RBUTTONUP || LOWORD(lParam) == WM_CONTEXTMENU) {
            showContextMenu(hwnd);
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case kCmdToggleEnable:
            if (g_reveal) {
                const bool next = !g_reveal->isEnabled();
                g_reveal->setEnabled(next);
                writeEnabledSetting(next);
            }
            break;
        case kCmdToggleAutoStart:
            setAutoStartEnabled(!isAutoStartEnabled());
            break;
        case kCmdToggleNow:
            if (g_reveal) {
                g_reveal->toggle();
            }
            break;
        case kCmdExit:
            DestroyWindow(hwnd);
            break;
        default:
            break;
        }
        return 0;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wParam && g_reveal) {
            g_reveal->stop();
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_fgHook) {
            UnhookWinEvent(g_fgHook);
            g_fgHook = nullptr;
        }
        if (g_reveal) {
            g_reveal->stop();
        }
        removeTrayIcon(hwnd);
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
    SetUnhandledExceptionFilter(unhandledExceptionFilter);

    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (!mutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }

    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    g_trayIcon = createTrayIcon();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) {
        DestroyIcon(g_trayIcon);
        CloseHandle(mutex);
        return 1;
    }

    // 使用隐藏的顶层窗口（而非 HWND_MESSAGE），确保 Explorer 重启时能收到 TaskbarCreated 广播
    HWND hwnd = CreateWindowExW(
        0, kWindowClass, kAppName, WS_OVERLAPPED,
        0, 0, 0, 0, nullptr, nullptr, hInstance, nullptr);
    if (!hwnd) {
        DestroyIcon(g_trayIcon);
        CloseHandle(mutex);
        return 1;
    }

    DesktopReveal reveal;
    g_reveal = &reveal;
    reveal.setEnabled(readEnabledSetting());
    reveal.start();

    g_fgHook = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, fgWinEventProc, 0, 0,
        WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    addTrayIcon(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_reveal = nullptr;
    if (g_trayIcon) {
        DestroyIcon(g_trayIcon);
        g_trayIcon = nullptr;
    }
    CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
