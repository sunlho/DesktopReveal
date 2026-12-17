#include "MacKeymap.h"

#include <array>

#ifndef LLKHF_INJECTED
#define LLKHF_INJECTED 0x00000010
#endif

MacKeymap* MacKeymap::s_instance = nullptr;

namespace {

constexpr uintptr_t kInjectedMark = 0x44524B4D; // "DRKM"
constexpr UINT kWmReleaseAll = WM_APP + 10;

struct SwapEntry {
    WORD source;
    WORD target;
};

constexpr SwapEntry kSwapTable[4] = {
    {VK_LWIN, VK_LCONTROL},
    {VK_RWIN, VK_RCONTROL},
    {VK_LCONTROL, VK_LWIN},
    {VK_RCONTROL, VK_RWIN},
};

bool isExtendedKey(WORD vk)
{
    return vk == VK_LWIN || vk == VK_RWIN || vk == VK_RCONTROL;
}

INPUT makeKeyInput(WORD vk, bool keyUp)
{
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = (keyUp ? KEYEVENTF_KEYUP : 0) | (isExtendedKey(vk) ? KEYEVENTF_EXTENDEDKEY : 0);
    in.ki.dwExtraInfo = kInjectedMark;
    return in;
}

void sendKey(WORD vk, bool keyUp)
{
    INPUT in = makeKeyInput(vk, keyUp);
    SendInput(1, &in, sizeof(INPUT));
}

void sendCtrlSpace(bool ctrlAlreadyDown)
{
    INPUT inputs[4]{};
    UINT count = 0;
    if (!ctrlAlreadyDown) {
        inputs[count++] = makeKeyInput(VK_LCONTROL, false);
    }
    inputs[count++] = makeKeyInput(VK_SPACE, false);
    inputs[count++] = makeKeyInput(VK_SPACE, true);
    if (!ctrlAlreadyDown) {
        inputs[count++] = makeKeyInput(VK_LCONTROL, true);
    }
    SendInput(count, inputs, sizeof(INPUT));
}

int findSwapIndex(WORD vk)
{
    for (int i = 0; i < 4; ++i) {
        if (kSwapTable[i].source == vk) {
            return i;
        }
    }
    return -1;
}

void releaseActiveMappedTargets(bool forceAll)
{
    for (const auto& entry : kSwapTable) {
        if (forceAll || (GetAsyncKeyState(entry.target) & 0x8000) != 0) {
            sendKey(entry.target, true);
        }
    }
}

} // namespace

MacKeymap::~MacKeymap()
{
    stop();
}

void MacKeymap::start()
{
    if (m_started.exchange(true)) {
        return;
    }
    // 清理可能由旧实例残留的合成修饰键状态
    releaseActiveMappedTargets(false);
    syncHookState();
}

void MacKeymap::stop()
{
    if (!m_started.exchange(false)) {
        return;
    }
    stopHookThread();
}

void MacKeymap::setSwapWinCtrlEnabled(bool enabled)
{
    if (m_swapWinCtrl.exchange(enabled) == enabled) {
        return;
    }
    if (m_started.load(std::memory_order_acquire)) {
        if (!enabled) {
            releaseAll();
        }
        syncHookState();
    }
}

void MacKeymap::setCapsLockImeEnabled(bool enabled)
{
    if (m_capsLockIme.exchange(enabled) == enabled) {
        return;
    }
    if (m_started.load(std::memory_order_acquire)) {
        syncHookState();
    }
}

void MacKeymap::releaseAll()
{
    const DWORD tid = m_hookThreadId.load(std::memory_order_acquire);
    if (tid != 0 && tid != GetCurrentThreadId()) {
        PostThreadMessageW(tid, kWmReleaseAll, 0, 0);
    } else {
        releaseActiveMappedTargets(false);
    }
}

void MacKeymap::restoreEmergency()
{
    static std::atomic_flag restoring = ATOMIC_FLAG_INIT;
    if (restoring.test_and_set(std::memory_order_acq_rel)) {
        return;
    }
    releaseActiveMappedTargets(false);
    restoring.clear(std::memory_order_release);
}

void MacKeymap::syncHookState()
{
    const bool needHook = m_swapWinCtrl.load(std::memory_order_acquire)
        || m_capsLockIme.load(std::memory_order_acquire);
    if (needHook) {
        startHookThread();
    } else {
        stopHookThread();
    }
}

void MacKeymap::startHookThread()
{
    if (m_hookThread.joinable()) {
        return;
    }
    m_hookThreadId.store(0, std::memory_order_release);
    s_instance = this;
    m_hookThread = std::thread(&MacKeymap::hookThreadMain, this);
}

void MacKeymap::stopHookThread()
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

void MacKeymap::hookThreadMain()
{
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    m_hookThreadId.store(GetCurrentThreadId(), std::memory_order_release);

    for (bool& d : m_modDown) {
        d = false;
    }
    m_capsDown = false;

    m_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &MacKeymap::keyboardHookProc, GetModuleHandleW(nullptr), 0);
    if (!m_hook) {
        return;
    }

    auto flushHeld = [this]() {
        for (int i = 0; i < 4; ++i) {
            if (m_modDown[i]) {
                m_modDown[i] = false;
                sendKey(kSwapTable[i].target, true);
            }
        }
        m_capsDown = false;
    };

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.hwnd == nullptr && msg.message == kWmReleaseAll) {
            flushHeld();
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(m_hook);
    m_hook = nullptr;
    flushHeld();
}

LRESULT CALLBACK MacKeymap::keyboardHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    MacKeymap* self = s_instance;
    if (code >= 0 && self) {
        const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        if (isDown || isUp) {
            const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            const bool isSelfInjected = (kb->flags & LLKHF_INJECTED) != 0
                && static_cast<uintptr_t>(kb->dwExtraInfo) == kInjectedMark;
            if (!isSelfInjected) {
                const WORD vk = static_cast<WORD>(kb->vkCode);

                // 1. Win <-> Ctrl 双向互换
                if (self->m_swapWinCtrl.load(std::memory_order_acquire)) {
                    const int idx = findSwapIndex(vk);
                    if (idx >= 0) {
                        if (isDown) {
                            if (!self->m_modDown[idx]) {
                                self->m_modDown[idx] = true;
                                sendKey(kSwapTable[idx].target, false);
                            }
                            return 1;
                        }
                        if (self->m_modDown[idx]) {
                            self->m_modDown[idx] = false;
                            sendKey(kSwapTable[idx].target, true);
                            return 1;
                        }
                        // 按键在启用前就已按下：放行原始 KEYUP，避免物理键卡住
                        return CallNextHookEx(self->m_hook, code, wParam, lParam);
                    }
                }

                // 2. CapsLock：单按 Ctrl+Space 切输入法；Shift+CapsLock 切换一次大小写
                if (vk == VK_CAPITAL && self->m_capsLockIme.load(std::memory_order_acquire)) {
                    if (isDown) {
                        if (!self->m_capsDown) {
                            self->m_capsDown = true;
                            const bool shiftHeld = ((GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0)
                                || ((GetAsyncKeyState(VK_RSHIFT) & 0x8000) != 0);
                            if (shiftHeld) {
                                INPUT toggle[2] = {makeKeyInput(VK_CAPITAL, false), makeKeyInput(VK_CAPITAL, true)};
                                SendInput(2, toggle, sizeof(INPUT));
                            } else {
                                const bool ctrlAlreadyDown = self->m_modDown[0] || self->m_modDown[1]
                                    || ((GetAsyncKeyState(VK_LCONTROL) & 0x8000) != 0)
                                    || ((GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0);
                                sendCtrlSpace(ctrlAlreadyDown);
                            }
                        }
                        return 1;
                    }
                    if (self->m_capsDown) {
                        self->m_capsDown = false;
                        return 1;
                    }
                }
            }
        }
    }
    return CallNextHookEx(self ? self->m_hook : nullptr, code, wParam, lParam);
}
