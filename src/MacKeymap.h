#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

#include <windows.h>

// 1:1 复刻 mac.ahk：
//   - 物理 Win <-> Ctrl 双向互换（LWin<->LCtrl, RWin<->RCtrl），按各自按下状态精确配对 Down/Up
//   - CapsLock：单按发送 Ctrl+Space 切换输入法；Shift+CapsLock 切换一次大小写（按住不连发）
class MacKeymap {
public:
    MacKeymap() = default;
    ~MacKeymap();

    MacKeymap(const MacKeymap&) = delete;
    MacKeymap& operator=(const MacKeymap&) = delete;

    void start();
    void stop();

    bool isSwapWinCtrlEnabled() const { return m_swapWinCtrl.load(std::memory_order_acquire); }
    bool isCapsLockImeEnabled() const { return m_capsLockIme.load(std::memory_order_acquire); }
    void setSwapWinCtrlEnabled(bool enabled);
    void setCapsLockImeEnabled(bool enabled);

    void releaseAll();
    void reinstallHook();
    static void restoreEmergency();

    struct KeyHookOps {
        void (*sendInputs)(UINT count, const INPUT* inputs, void* ctx) = nullptr;
        bool (*isKeyDown)(WORD vk, void* ctx) = nullptr;
        void* ctx = nullptr;
    };

    // 返回 true 表示吞掉该按键事件，false 表示放行
    bool handleKeyEvent(WORD vk, bool isDown, DWORD flags, const KeyHookOps& ops);

private:
    void syncHookState();
    void startHookThread();
    void stopHookThread();
    void hookThreadMain();

    static LRESULT CALLBACK keyboardHookProc(int code, WPARAM wParam, LPARAM lParam);
    static MacKeymap* s_instance;

    std::thread m_hookThread;
    std::atomic<DWORD> m_hookThreadId{0};
    HHOOK m_hook = nullptr;

    // 仅在钩子线程读写（stopHookThread 会 join 后统一释放）
    // 0: LWin, 1: RWin, 2: LCtrl, 3: RCtrl
    bool m_modDown[4] = {false, false, false, false};
    bool m_capsDown = false;

    std::atomic<bool> m_started{false};
    std::atomic<bool> m_swapWinCtrl{true};
    std::atomic<bool> m_capsLockIme{true};
};
