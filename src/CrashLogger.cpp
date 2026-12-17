#include "CrashLogger.h"

#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

#ifndef APP_VERSION
#define APP_VERSION "1.0.0"
#endif

namespace {

constexpr size_t kMaxCrashLogs = 10;

CrashLogger::CleanupFn g_cleanup = nullptr;
std::atomic_flag g_handling = ATOMIC_FLAG_INIT;

void runCleanupOnce()
{
    static std::atomic_flag cleaned = ATOMIC_FLAG_INIT;
    if (!cleaned.test_and_set(std::memory_order_acq_rel) && g_cleanup) {
        try {
            g_cleanup();
        } catch (...) {
        }
    }
}

const char* exceptionCodeName(DWORD code)
{
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "EXCEPTION_ACCESS_VIOLATION";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "EXCEPTION_ARRAY_BOUNDS_EXCEEDED";
    case EXCEPTION_BREAKPOINT: return "EXCEPTION_BREAKPOINT";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "EXCEPTION_DATATYPE_MISALIGNMENT";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "EXCEPTION_FLT_DIVIDE_BY_ZERO";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case EXCEPTION_IN_PAGE_ERROR: return "EXCEPTION_IN_PAGE_ERROR";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
    case EXCEPTION_PRIV_INSTRUCTION: return "EXCEPTION_PRIV_INSTRUCTION";
    case EXCEPTION_STACK_OVERFLOW: return "EXCEPTION_STACK_OVERFLOW";
    default: return "UNKNOWN_EXCEPTION";
    }
}

std::string wideToUtf8(const wchar_t* ws)
{
    if (!ws || !*ws) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) {
        return {};
    }
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed - 1, nullptr, nullptr);
    return out;
}

std::string queryOsVersion()
{
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOEXW*);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        auto fn = reinterpret_cast<RtlGetVersionFn>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
        if (fn) {
            OSVERSIONINFOEXW vi{};
            vi.dwOSVersionInfoSize = sizeof(vi);
            if (fn(&vi) == 0) {
                char buf[96]{};
                std::snprintf(buf, sizeof(buf), "Windows %lu.%lu.%lu",
                              vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber);
                return buf;
            }
        }
    }
    return "Windows (unknown)";
}

std::string formatAddress(uintptr_t addr)
{
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) && mod) {
        wchar_t path[MAX_PATH * 2]{};
        const DWORD n = GetModuleFileNameW(mod, path, static_cast<DWORD>(std::size(path)));
        const wchar_t* base = path;
        if (n > 0) {
            if (const wchar_t* slash = std::wcsrchr(path, L'\\')) {
                base = slash + 1;
            }
        }
        const uintptr_t off = addr - reinterpret_cast<uintptr_t>(mod);
        char buf[320]{};
        std::snprintf(buf, sizeof(buf), "0x%016llX (%s+0x%llX)",
                      static_cast<unsigned long long>(addr),
                      wideToUtf8(base).c_str(),
                      static_cast<unsigned long long>(off));
        return buf;
    }
    char buf[40]{};
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(addr));
    return buf;
}

std::wstring ensureCrashDir()
{
    wchar_t localApp[MAX_PATH * 2]{};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, static_cast<DWORD>(std::size(localApp)));
    std::wstring base;
    if (n > 0 && n < std::size(localApp)) {
        base.assign(localApp, n);
    } else {
        wchar_t tmp[MAX_PATH + 1]{};
        const DWORD tn = GetTempPathW(MAX_PATH, tmp);
        base.assign(tmp, tn);
    }
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) {
        base.pop_back();
    }
    const std::wstring appDir = base + L"\\DesktopReveal";
    const std::wstring crashDir = appDir + L"\\crashes";
    CreateDirectoryW(appDir.c_str(), nullptr);
    CreateDirectoryW(crashDir.c_str(), nullptr);
    return crashDir;
}

void pruneOldLogs(const std::wstring& dir)
{
    const std::wstring pattern = dir + L"\\crash-*.log";
    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    std::vector<std::wstring> names;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            names.emplace_back(fd.cFileName);
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);

    if (names.size() <= kMaxCrashLogs) {
        return;
    }
    // 文件名含 YYYYMMDD-HHMMSS-mmm，按字典序升序即按时间升序
    std::sort(names.begin(), names.end());
    const size_t removeCount = names.size() - kMaxCrashLogs;
    for (size_t i = 0; i < removeCount; ++i) {
        DeleteFileW((dir + L"\\" + names[i]).c_str());
    }
}

void writeAll(HANDLE fh, const std::string& s)
{
    if (fh == INVALID_HANDLE_VALUE || s.empty()) {
        return;
    }
    DWORD written = 0;
    WriteFile(fh, s.data(), static_cast<DWORD>(s.size()), &written, nullptr);
}

LONG WINAPI sehFilter(EXCEPTION_POINTERS* ep)
{
    CrashLogger::writeCrashLog("Unhandled SEH Exception", ep);
    return EXCEPTION_CONTINUE_SEARCH;
}

void terminateHandler()
{
    std::string detail = "std::terminate";
    if (const std::exception_ptr ep = std::current_exception()) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& e) {
            detail = std::string("Uncaught C++ exception: ") + (e.what() ? e.what() : "(null)");
        } catch (...) {
            detail = "Uncaught unknown C++ exception";
        }
    }
    CrashLogger::writeCrashLog(detail.c_str(), nullptr);
    std::abort();
}

} // namespace

void CrashLogger::install(CleanupFn emergencyCleanup)
{
    g_cleanup = emergencyCleanup;
    SetUnhandledExceptionFilter(sehFilter);
    std::set_terminate(terminateHandler);
}

void CrashLogger::writeCrashLog(const char* reason, EXCEPTION_POINTERS* ep)
{
    runCleanupOnce();
    if (g_handling.test_and_set(std::memory_order_acq_rel)) {
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);

    const std::wstring dir = ensureCrashDir();
    wchar_t fileName[64]{};
    std::swprintf(fileName, std::size(fileName), L"crash-%04u%02u%02u-%02u%02u%02u-%03u.log",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    const std::wstring fullPath = dir + L"\\" + fileName;

    HANDLE fh = CreateFileW(fullPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (fh == INVALID_HANDLE_VALUE) {
        g_handling.clear(std::memory_order_release);
        return;
    }

    std::string out;
    out.reserve(16384);
    char line[512]{};

    std::snprintf(line, sizeof(line),
                  "DesktopReveal Crash Log\r\n"
                  "Time:    %04u-%02u-%02u %02u:%02u:%02u.%03u\r\n"
                  "Version: %s\r\n"
                  "OS:      %s\r\n"
                  "PID/TID: %lu / %lu\r\n"
                  "Reason:  %s\r\n",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                  APP_VERSION,
                  queryOsVersion().c_str(),
                  GetCurrentProcessId(), GetCurrentThreadId(),
                  reason ? reason : "unknown");
    out += line;

    // 异常上下文
    if (ep && ep->ExceptionRecord) {
        const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
        std::snprintf(line, sizeof(line),
                      "\r\n[Exception]\r\n"
                      "Code:    0x%08lX (%s)\r\n"
                      "Flags:   0x%08lX\r\n"
                      "Address: %s\r\n",
                      rec->ExceptionCode, exceptionCodeName(rec->ExceptionCode),
                      rec->ExceptionFlags,
                      formatAddress(reinterpret_cast<uintptr_t>(rec->ExceptionAddress)).c_str());
        out += line;

        if ((rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || rec->ExceptionCode == EXCEPTION_IN_PAGE_ERROR)
            && rec->NumberParameters >= 2) {
            const char* op = rec->ExceptionInformation[0] == 0 ? "read"
                : (rec->ExceptionInformation[0] == 1 ? "write" : "execute");
            std::snprintf(line, sizeof(line), "Detail:  failed to %s 0x%016llX\r\n",
                          op, static_cast<unsigned long long>(rec->ExceptionInformation[1]));
            out += line;
        }
    }

#if defined(_M_X64) || defined(__x86_64__)
    if (ep && ep->ContextRecord) {
        const CONTEXT* c = ep->ContextRecord;
        std::snprintf(line, sizeof(line),
                      "\r\n[Registers (x64)]\r\n"
                      "RIP=0x%016llX  RSP=0x%016llX  RBP=0x%016llX  EFLAGS=0x%08lX\r\n"
                      "RAX=0x%016llX  RBX=0x%016llX  RCX=0x%016llX  RDX=0x%016llX\r\n"
                      "RSI=0x%016llX  RDI=0x%016llX  R8 =0x%016llX  R9 =0x%016llX\r\n"
                      "R10=0x%016llX  R11=0x%016llX  R12=0x%016llX  R13=0x%016llX\r\n"
                      "R14=0x%016llX  R15=0x%016llX\r\n",
                      c->Rip, c->Rsp, c->Rbp, c->EFlags,
                      c->Rax, c->Rbx, c->Rcx, c->Rdx,
                      c->Rsi, c->Rdi, c->R8, c->R9,
                      c->R10, c->R11, c->R12, c->R13,
                      c->R14, c->R15);
        out += line;
    }
#endif

    // 当前线程调用栈
    out += "\r\n[Thread Stack]\r\n";
    int frameIdx = 0;
#if defined(_M_X64) || defined(__x86_64__)
    if (ep && ep->ContextRecord) {
        std::snprintf(line, sizeof(line), "#%02d %s [faulting RIP]\r\n",
                      frameIdx++, formatAddress(ep->ContextRecord->Rip).c_str());
        out += line;
    }
#endif
    void* frames[64]{};
    const USHORT captured = CaptureStackBackTrace(0, 64, frames, nullptr);
    for (USHORT i = 0; i < captured; ++i) {
        std::snprintf(line, sizeof(line), "#%02d %s\r\n",
                      frameIdx++, formatAddress(reinterpret_cast<uintptr_t>(frames[i])).c_str());
        out += line;
    }

    // 已加载模块列表（仅记录基址/大小/路径，不转储任何数据段）
    out += "\r\n[Modules]\r\n";
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                std::snprintf(line, sizeof(line), "0x%016llX  size=0x%08lX  %s\r\n",
                              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(me.modBaseAddr)),
                              me.modBaseSize,
                              wideToUtf8(me.szExePath).c_str());
                out += line;
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }

    writeAll(fh, out);
    FlushFileBuffers(fh);
    CloseHandle(fh);

    pruneOldLogs(dir);
    g_handling.clear(std::memory_order_release);
}
