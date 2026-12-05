#pragma once
#include <string>
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <mutex>
#include <share.h>

namespace so6vr {

// Simple thread-safe line logger writing to so6vr.log next to the game executable.
class Log {
public:
    static void Open(const wchar_t* path) {
        std::lock_guard<std::mutex> lk(mtx());
        if (file()) return;
        // Shared so the log can be read while the game is running.
        file() = _wfsopen(path, L"w", _SH_DENYNO);
        pathRef() = path;
    }
    // Current length of the log (to copy "everything from here on" later).
    static long Tell() {
        std::lock_guard<std::mutex> lk(mtx());
        if (!file()) return 0;
        fflush(file());
        return ftell(file());
    }
    // Copies the log from byte `from` to its end into `dst` (a capture's own log file).
    static bool CopyFrom(long from, const wchar_t* dst) {
        std::lock_guard<std::mutex> lk(mtx());
        if (!file() || pathRef().empty()) return false;
        fflush(file());
        FILE* in = _wfsopen(pathRef().c_str(), L"rb", _SH_DENYNO);
        if (!in) return false;
        FILE* out = _wfsopen(dst, L"wb", _SH_DENYNO);
        if (!out) { fclose(in); return false; }
        if (from < 0) { fseek(in, 0, SEEK_END); long sz = ftell(in); from = sz + from < 0 ? 0 : sz + from; }
        fseek(in, from, SEEK_SET);
        char buf[65536]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
        fclose(out); fclose(in);
        return true;
    }
    static void Close() {
        std::lock_guard<std::mutex> lk(mtx());
        if (file()) { fclose(file()); file() = nullptr; }
    }
    static void Write(const char* level, const char* fmt, ...) {
        char msg[2048];
        va_list ap; va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        SYSTEMTIME t; GetLocalTime(&t);
        char line[2200];
        snprintf(line, sizeof(line), "[%02u:%02u:%02u.%03u][%5lu][%s] %s\n",
                 t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentThreadId(), level, msg);
        std::lock_guard<std::mutex> lk(mtx());
        if (file()) { fputs(line, file()); fflush(file()); }
        OutputDebugStringA(line);
    }
private:
    static FILE*& file() { static FILE* f = nullptr; return f; }
    static std::wstring& pathRef() { static std::wstring p; return p; }
    static std::mutex& mtx() { static std::mutex m; return m; }
};

} // namespace so6vr

#define LOGI(...) ::so6vr::Log::Write("INFO", __VA_ARGS__)
#define LOGW(...) ::so6vr::Log::Write("WARN", __VA_ARGS__)
#define LOGE(...) ::so6vr::Log::Write("ERROR", __VA_ARGS__)
#define LOGD(...) do { if (::so6vr::g_config.verboseLog) ::so6vr::Log::Write("DEBUG", __VA_ARGS__); } while (0)
