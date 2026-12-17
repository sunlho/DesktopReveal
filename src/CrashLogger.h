#pragma once

#include <windows.h>

class CrashLogger {
public:
    using CleanupFn = void (*)();

    // 安装未处理 SEH 异常与 std::terminate 处理器；平时不创建任何目录或文件
    static void install(CleanupFn emergencyCleanup);

    // 主动写入一条崩溃日志（内部自动先执行一次 emergencyCleanup）
    static void writeCrashLog(const char* reason, EXCEPTION_POINTERS* ep = nullptr);
};
