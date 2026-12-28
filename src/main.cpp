#include "CrashLogger.h"
#include "DesktopReveal.h"
#include "MacKeymap.h"

#include <shellapi.h>
#include <wtsapi32.h>

#include <cstdint>
#include <string>

namespace {

constexpr wchar_t kAppName[] = L"DesktopReveal";
constexpr wchar_t kWindowClass[] = L"DesktopRevealTrayWindowClass";
constexpr wchar_t kMutexName[] = L"Local\\DesktopReveal.SingleInstance";
constexpr wchar_t kRegConfigKey[] = L"Software\\DesktopReveal";
constexpr wchar_t kAutoStartTaskName[] = L"DesktopReveal";

constexpr UINT kAppIconResId = 1;
constexpr UINT kTrayIconId = 1;
constexpr UINT kWmTrayIcon = WM_APP + 1;
constexpr UINT_PTR kTimerInitRetry = 1;
constexpr UINT kInitRetryIntervalMs = 1500;

constexpr UINT kCmdToggleEnable = 1001;
constexpr UINT kCmdToggleSwapWinCtrl = 1002;
constexpr UINT kCmdToggleCapsLockIme = 1003;
constexpr UINT kCmdToggleAutoStart = 1004;
constexpr UINT kCmdToggleNow = 1005;
constexpr UINT kCmdExit = 1006;

DesktopReveal* g_reveal = nullptr;
MacKeymap* g_keymap = nullptr;
HICON g_trayIcon = nullptr;
UINT g_taskbarCreatedMsg = 0;
HWINEVENTHOOK g_fgHook = nullptr;
bool g_trayAdded = false;
bool g_wtsRegistered = false;

void emergencyCleanup()
{
    MacKeymap::restoreEmergency();
    DesktopReveal::restoreEmergency();
}

std::wstring selfExePath()
{
    wchar_t buf[MAX_PATH * 2] = {};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    return n > 0 ? std::wstring(buf, n) : std::wstring();
}

bool readBoolSetting(const wchar_t* name, bool defaultVal)
{
    DWORD val = defaultVal ? 1 : 0;
    DWORD sz = sizeof(val);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegConfigKey, name, RRF_RT_REG_DWORD, nullptr, &val, &sz) == ERROR_SUCCESS) {
        return val != 0;
    }
    return defaultVal;
}

void writeBoolSetting(const wchar_t* name, bool enabled)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegConfigKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS) {
        const DWORD val = enabled ? 1 : 0;
        RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
        RegCloseKey(key);
    }
}

bool runHiddenCommand(std::wstring cmdLine, DWORD& exitCode)
{
    exitCode = static_cast<DWORD>(-1);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 8000);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

std::wstring xmlEscape(const std::wstring& s)
{
    std::wstring out;
    out.reserve(s.size() + 16);
    for (wchar_t ch : s) {
        switch (ch) {
        case L'&': out += L"&amp;"; break;
        case L'<': out += L"&lt;"; break;
        case L'>': out += L"&gt;"; break;
        case L'"': out += L"&quot;"; break;
        case L'\'': out += L"&apos;"; break;
        default: out.push_back(ch); break;
        }
    }
    return out;
}

bool isAutoStartEnabled()
{
    DWORD code = 1;
    std::wstring cmd = std::wstring(L"schtasks.exe /Query /TN \"") + kAutoStartTaskName + L"\"";
    return runHiddenCommand(std::move(cmd), code) && code == 0;
}

void setAutoStartEnabled(bool enabled)
{
    if (!enabled) {
        DWORD code = 0;
        std::wstring cmd = std::wstring(L"schtasks.exe /Delete /TN \"") + kAutoStartTaskName + L"\" /F";
        runHiddenCommand(std::move(cmd), code);
        return;
    }

    const std::wstring exe = selfExePath();
    if (exe.empty()) {
        return;
    }

    // 使用计划任务 XML 注册最高权限登录自启：免 UAC 弹窗、允许笔记本使用电池启动、取消 72 小时运行上限
    const std::wstring xml =
        L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
        L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
        L"  <Triggers>\r\n"
        L"    <LogonTrigger>\r\n"
        L"      <Enabled>true</Enabled>\r\n"
        L"      <Delay>PT3S</Delay>\r\n"
        L"    </LogonTrigger>\r\n"
        L"  </Triggers>\r\n"
        L"  <Principals>\r\n"
        L"    <Principal id=\"Author\">\r\n"
        L"      <LogonType>InteractiveToken</LogonType>\r\n"
        L"      <RunLevel>HighestAvailable</RunLevel>\r\n"
        L"    </Principal>\r\n"
        L"  </Principals>\r\n"
        L"  <Settings>\r\n"
        L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
        L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
        L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
        L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
        L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
        L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
        L"    <Enabled>true</Enabled>\r\n"
        L"    <Hidden>false</Hidden>\r\n"
        L"    <RunOnlyIfIdle>false</RunOnlyIfIdle>\r\n"
        L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
        L"  </Settings>\r\n"
        L"  <Actions Context=\"Author\">\r\n"
        L"    <Exec>\r\n"
        L"      <Command>" + xmlEscape(exe) + L"</Command>\r\n"
        L"    </Exec>\r\n"
        L"  </Actions>\r\n"
        L"</Task>\r\n";

    wchar_t tmpDir[MAX_PATH + 1]{};
    const DWORD n = GetTempPathW(MAX_PATH, tmpDir);
    if (n == 0 || n > MAX_PATH) {
        return;
    }
    std::wstring xmlPath(tmpDir, n);
    if (!xmlPath.empty() && xmlPath.back() != L'\\' && xmlPath.back() != L'/') {
        xmlPath.push_back(L'\\');
    }
    xmlPath += L"DesktopReveal-task.xml";

    HANDLE fh = CreateFileW(xmlPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        return;
    }
    const uint16_t bom = 0xFEFF;
    DWORD written = 0;
    WriteFile(fh, &bom, sizeof(bom), &written, nullptr);
    WriteFile(fh, xml.data(), static_cast<DWORD>(xml.size() * sizeof(wchar_t)), &written, nullptr);
    CloseHandle(fh);

    DWORD code = 0;
    std::wstring cmd = std::wstring(L"schtasks.exe /Create /TN \"") + kAutoStartTaskName
        + L"\" /XML \"" + xmlPath + L"\" /F";
    runHiddenCommand(std::move(cmd), code);
    DeleteFileW(xmlPath.c_str());
}

HICON loadTrayIcon(HINSTANCE hInstance)
{
    const int cx = GetSystemMetrics(SM_CXSMICON);
    const int cy = GetSystemMetrics(SM_CYSMICON);
    HICON icon = static_cast<HICON>(LoadImageW(
        hInstance, MAKEINTRESOURCEW(kAppIconResId), IMAGE_ICON,
        cx > 0 ? cx : 32, cy > 0 ? cy : 32, LR_DEFAULTCOLOR));
    return icon ? icon : LoadIconW(hInstance, MAKEINTRESOURCEW(kAppIconResId));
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

void allowTaskbarCreatedMessage(HWND hwnd)
{
    if (g_taskbarCreatedMsg == 0) {
        return;
    }
    // 本进程以管理员权限运行，必须放行 UIPI 过滤才能收到中等权限 Explorer 广播的 TaskbarCreated
    CHANGEFILTERSTRUCT cfs{};
    cfs.cbSize = sizeof(cfs);
    if (!ChangeWindowMessageFilterEx(hwnd, g_taskbarCreatedMsg, MSGFLT_ALLOW, &cfs)) {
        ChangeWindowMessageFilter(g_taskbarCreatedMsg, MSGFLT_ADD);
    }
}

void CALLBACK fgWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG idChild, DWORD, DWORD);

void ensureShellAndSessionHooks(HWND hwnd)
{
    if (!g_wtsRegistered) {
        g_wtsRegistered = WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_THIS_SESSION) != FALSE;
    }
    if (!g_fgHook) {
        g_fgHook = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
            nullptr, fgWinEventProc, 0, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }
    if (!g_trayAdded) {
        addTrayIcon(hwnd);
    }
    if (g_trayAdded && g_wtsRegistered && g_fgHook) {
        KillTimer(hwnd, kTimerInitRetry);
    } else {
        SetTimer(hwnd, kTimerInitRetry, kInitRetryIntervalMs, nullptr);
    }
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
    const bool swapWinCtrl = g_keymap && g_keymap->isSwapWinCtrlEnabled();
    const bool capsLockIme = g_keymap && g_keymap->isCapsLockImeEnabled();
    const bool autoStart = isAutoStartEnabled();
    const bool revealed = g_reveal && g_reveal->isRevealed();

    AppendMenuW(menu, MF_STRING | (enabled ? MF_CHECKED : MF_UNCHECKED), kCmdToggleEnable, L"单击壁纸以显示桌面");
    AppendMenuW(menu, MF_STRING | (swapWinCtrl ? MF_CHECKED : MF_UNCHECKED), kCmdToggleSwapWinCtrl, L"Win ↔ Ctrl 互换");
    AppendMenuW(menu, MF_STRING | (capsLockIme ? MF_CHECKED : MF_UNCHECKED), kCmdToggleCapsLockIme, L"CapsLock 切换输入法");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (autoStart ? MF_CHECKED : MF_UNCHECKED), kCmdToggleAutoStart, L"开机自动启动（管理员）");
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
        g_trayAdded = false;
        ensureShellAndSessionHooks(hwnd);
        if (g_reveal) {
            g_reveal->reinstallHook();
        }
        if (g_keymap) {
            g_keymap->reinstallHook();
        }
        return 0;
    }

    switch (msg) {
    case WM_TIMER:
        if (wParam == kTimerInitRetry) {
            ensureShellAndSessionHooks(hwnd);
        }
        return 0;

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
                writeBoolSetting(L"Enabled", next);
            }
            break;
        case kCmdToggleSwapWinCtrl:
            if (g_keymap) {
                const bool next = !g_keymap->isSwapWinCtrlEnabled();
                g_keymap->setSwapWinCtrlEnabled(next);
                writeBoolSetting(L"SwapWinCtrl", next);
            }
            break;
        case kCmdToggleCapsLockIme:
            if (g_keymap) {
                const bool next = !g_keymap->isCapsLockImeEnabled();
                g_keymap->setCapsLockImeEnabled(next);
                writeBoolSetting(L"CapsLockSwitchIme", next);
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

    case WM_WTSSESSION_CHANGE:
        if (wParam == WTS_SESSION_LOCK && g_keymap) {
            g_keymap->releaseAll();
        } else if (wParam == WTS_SESSION_UNLOCK) {
            if (g_keymap) {
                g_keymap->reinstallHook();
            }
            if (g_reveal) {
                g_reveal->reinstallHook();
            }
            ensureShellAndSessionHooks(hwnd);
        }
        return 0;

    case WM_ENDSESSION:
        if (wParam) {
            if (g_keymap) {
                g_keymap->stop();
            }
            if (g_reveal) {
                g_reveal->stop();
            }
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(hwnd, kTimerInitRetry);
        if (g_wtsRegistered) {
            WTSUnRegisterSessionNotification(hwnd);
            g_wtsRegistered = false;
        }
        if (g_fgHook) {
            UnhookWinEvent(g_fgHook);
            g_fgHook = nullptr;
        }
        if (g_keymap) {
            g_keymap->stop();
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
    CrashLogger::install(emergencyCleanup);

    HANDLE mutex = CreateMutexW(nullptr, TRUE, kMutexName);
    if (!mutex) {
        return 1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(mutex);
        return 0;
    }

    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
    g_trayIcon = loadTrayIcon(hInstance);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(kAppIconResId));
    wc.hIconSm = g_trayIcon;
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

    allowTaskbarCreatedMessage(hwnd);

    DesktopReveal reveal;
    g_reveal = &reveal;
    reveal.setEnabled(readBoolSetting(L"Enabled", true));
    reveal.start();

    MacKeymap keymap;
    g_keymap = &keymap;
    keymap.setSwapWinCtrlEnabled(readBoolSetting(L"SwapWinCtrl", true));
    keymap.setCapsLockImeEnabled(readBoolSetting(L"CapsLockSwitchIme", true));
    keymap.start();

    ensureShellAndSessionHooks(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_keymap = nullptr;
    g_reveal = nullptr;
    if (g_trayIcon) {
        DestroyIcon(g_trayIcon);
        g_trayIcon = nullptr;
    }
    CloseHandle(mutex);
    return static_cast<int>(msg.wParam);
}
