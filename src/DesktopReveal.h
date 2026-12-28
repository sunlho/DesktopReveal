#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include <windows.h>

class DesktopReveal {
public:
    DesktopReveal() = default;
    ~DesktopReveal();

    DesktopReveal(const DesktopReveal&) = delete;
    DesktopReveal& operator=(const DesktopReveal&) = delete;

    void start();
    void stop();

    bool isRevealed() const { return m_revealed.load(std::memory_order_acquire); }
    bool isEnabled() const { return m_enabled.load(std::memory_order_acquire); }
    void setEnabled(bool enabled);

    void toggle();
    void revealOn();
    void revealOff();

    void onForegroundChanged(HWND hwnd);
    void reinstallHook();

    static void restoreEmergency();

private:
    enum class PendingAction {
        None,
        CheckClick,
        Toggle,
        RevealOn,
        RevealOff,
    };

    struct ClickCandidate {
        HWND listView = nullptr;
        POINT pt{0, 0};
    };

    void startHookThread();
    void stopHookThread();
    void hookThreadMain();
    void startKbHookThread();
    void stopKbHookThread();
    void kbHookThreadMain();
    void workerThreadMain();

    void enqueueAction(PendingAction action, const ClickCandidate* click = nullptr);
    bool interruptibleSleep(int ms, uint64_t expectedGen);
    bool isEmptyDesktopSpot(HWND lv, POINT screenPt);
    void cleanupRemoteBuffer();

    static LRESULT CALLBACK mouseHookProc(int code, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK keyboardHookProc(int code, WPARAM wParam, LPARAM lParam);
    static DesktopReveal* s_instance;
    static DesktopReveal* s_kbInstance;

    std::thread m_hookThread;
    std::atomic<DWORD> m_hookThreadId{0};
    HHOOK m_hook = nullptr;
    bool m_lArmed = false;
    HWND m_lDownLv = nullptr;
    POINT m_lDownPt{0, 0};
    DWORD m_lDownTime = 0;
    DWORD m_lastClickTime = 0;
    bool m_hasLastClick = false;

    std::thread m_kbHookThread;
    std::atomic<DWORD> m_kbHookThreadId{0};
    HHOOK m_kbHook = nullptr;
    bool m_spaceSwallowed = false;

    std::thread m_workerThread;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    PendingAction m_pending = PendingAction::None;
    ClickCandidate m_pendingClick{};
    bool m_stopWorker = false;

    DWORD m_remotePid = 0;
    HANDLE m_remoteProc = nullptr;
    void* m_remoteBuf = nullptr;

    std::atomic<bool> m_started{false};
    std::atomic<bool> m_enabled{true};
    std::atomic<bool> m_revealed{false};
    std::atomic<uint64_t> m_generation{0};
};
