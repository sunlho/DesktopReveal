#include "MacKeymap.h"

#include <array>

#ifndef LLKHF_INJECTED
#define LLKHF_INJECTED 0x00000010
#endif

MacKeymap* MacKeymap::s_instance = nullptr;

namespace {

constexpr uintptr_t kInjectedMark = 0x44524B4D; // "DRKM"
constexpr UINT kWmReleaseAll = WM_APP + 10;
constexpr UINT kWmReinstallHook = WM_APP + 11;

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

void sendKeyWithOps(WORD vk, bool keyUp, const MacKeymap::KeyHookOps& ops)
{
    INPUT in = makeKeyInput(vk, keyUp);
    ops.sendInputs(1, &in, ops.ctx);
}

void sendCtrlSpaceWithOps(bool ctrlAlreadyDown, const MacKeymap::KeyHookOps& ops)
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
    ops.sendInputs(count, inputs, ops.ctx);
}

void osSendInputs(UINT count, const INPUT* inputs, void*)
{
    SendInput(count, const_cast<INPUT*>(inputs), sizeof(INPUT));
}

bool osIsKeyDown(WORD vk, void*)
{
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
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

void MacKeymap::reinstallHook()
{
    const DWORD tid = m_hookThreadId.load(std::memory_order_acquire);
    if (tid != 0 && tid != GetCurrentThreadId()) {
        PostThreadMessageW(tid, kWmReinstallHook, 0, 0);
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

    auto flushHeld = [this]() {
        for (int i = 0; i < 4; ++i) {
            if (m_modDown[i]) {
                m_modDown[i] = false;
                sendKey(kSwapTable[i].target, true);
            }
        }
        m_capsDown = false;
    };

    auto installHook = [this, &flushHeld]() -> bool {
        if (m_hook) {
            UnhookWindowsHookEx(m_hook);
            m_hook = nullptr;
        }
        flushHeld();
        m_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &MacKeymap::keyboardHookProc, GetModuleHandleW(nullptr), 0);
        return m_hook != nullptr;
    };

    auto ensureHookWithRetry = [&]() -> bool {
        while (!installHook()) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 500, QS_ALLINPUT);
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    return false;
                }
                if (msg.hwnd == nullptr && msg.message == kWmReleaseAll) {
                    flushHeld();
                    continue;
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
        if (msg.hwnd == nullptr && msg.message == kWmReleaseAll) {
            flushHeld();
            continue;
        }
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
    flushHeld();
}

bool MacKeymap::handleKeyEvent(WORD vk, bool isDown, DWORD flags, const KeyHookOps& ops)
{
    // 忽略所有软件合成按键（包括自身与其他工具的 SendInput），防止劫持其他软件快捷键或与外部改键工具死循环互吞
    if ((flags & LLKHF_INJECTED) != 0) {
        return false;
    }

    // 1. Win <-> Ctrl 双向互换
    if (m_swapWinCtrl.load(std::memory_order_acquire)) {
        const int idx = findSwapIndex(vk);
        if (idx >= 0) {
            const WORD target = kSwapTable[idx].target;
            if (isDown) {
                // 若 m_modDown 因 UAC / 安全桌面漏收 KEYUP 而失步，根据系统实际按键状态自愈重发
                if (!m_modDown[idx] || !ops.isKeyDown(target, ops.ctx)) {
                    m_modDown[idx] = true;
                    sendKeyWithOps(target, false, ops);
                }
                return true;
            }
            if (m_modDown[idx]) {
                m_modDown[idx] = false;
                sendKeyWithOps(target, true, ops);
                return true;
            }
            // 按键在启用前就已按下：放行原始 KEYUP，避免物理键卡住
            return false;
        }
    }

    // 2. CapsLock：单按 Ctrl+Space 切输入法；Shift+CapsLock 切换一次大小写
    if (vk == VK_CAPITAL && m_capsLockIme.load(std::memory_order_acquire)) {
        if (isDown) {
            if (!m_capsDown) {
                m_capsDown = true;
                const bool shiftHeld = ops.isKeyDown(VK_LSHIFT, ops.ctx) || ops.isKeyDown(VK_RSHIFT, ops.ctx);
                if (shiftHeld) {
                    INPUT toggle[2] = {makeKeyInput(VK_CAPITAL, false), makeKeyInput(VK_CAPITAL, true)};
                    ops.sendInputs(2, toggle, ops.ctx);
                } else {
                    // 以系统真实 Ctrl 状态为准，避免 m_modDown 失步导致只发送纯空格
                    const bool ctrlAlreadyDown = ops.isKeyDown(VK_LCONTROL, ops.ctx)
                        || ops.isKeyDown(VK_RCONTROL, ops.ctx);
                    sendCtrlSpaceWithOps(ctrlAlreadyDown, ops);
                }
            }
            return true;
        }
        if (m_capsDown) {
            m_capsDown = false;
            return true;
        }
    }

    return false;
}

LRESULT CALLBACK MacKeymap::keyboardHookProc(int code, WPARAM wParam, LPARAM lParam)
{
    MacKeymap* self = s_instance;
    if (code >= 0 && self) {
        const bool isDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool isUp = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        if (isDown || isUp) {
            const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            const KeyHookOps ops{&osSendInputs, &osIsKeyDown, nullptr};
            if (self->handleKeyEvent(static_cast<WORD>(kb->vkCode), isDown, kb->flags, ops)) {
                return 1;
            }
        }
    }
    return CallNextHookEx(self ? self->m_hook : nullptr, code, wParam, lParam);
}
