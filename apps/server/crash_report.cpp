#include "crash_report.hpp"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <dbghelp.h>

#include <crtdbg.h>
#include <intrin.h>
#include <io.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <exception>
#include <initializer_list>
#include <string>
#include <system_error>
#include <vector>

namespace mediaserver::app {
namespace {

// Exit codes for the faults that carry none of their own. They follow the
// shape Windows gives application-defined exception codes.
constexpr DWORD terminate_code = 0xE0505301UL;
constexpr DWORD abort_code = 0xE0505302UL;
constexpr DWORD invalid_parameter_code = 0xE0505303UL;
constexpr DWORD pure_call_code = 0xE0505304UL;

// How long a faulting thread waits for the dump before giving up on it, and
// how long the writer leaves the log's reader to pick up its last line.
constexpr DWORD dump_wait_ms = 30'000UL;
constexpr DWORD log_drain_ms = 250UL;

constexpr std::size_t path_capacity = 1024U;

// Everything the fault path touches. It is filled in once at install and
// only read afterwards, because the heap may be unusable by the time it is
// needed.
struct State final {
    wchar_t prefix[path_capacity]{};
    char prefix_utf8[path_capacity]{};
    bool dumps{};
    bool quiet{};
    HANDLE request{};
    HANDLE done{};
    EXCEPTION_POINTERS *pointers{};
    DWORD thread{};
    // The thread that faulted first; zero until one has.
    std::atomic<DWORD> owner{};
    std::terminate_handler previous_terminate{};
};

State state;

void say(const char *text, int length) noexcept {
    if (length > 0) {
        static_cast<void>(::_write(2, text, static_cast<unsigned>(length)));
    }
}

// Runs on its own thread for the life of the process and writes the one dump.
DWORD WINAPI dump_writer(LPVOID) noexcept {
    if (::WaitForSingleObject(state.request, INFINITE) != WAIT_OBJECT_0) {
        return 0UL;
    }
    SYSTEMTIME now{};
    ::GetLocalTime(&now);
    const DWORD process = ::GetCurrentProcessId();
    wchar_t path[path_capacity + 64U]{};
    static_cast<void>(::swprintf_s(
        path, L"%ls%04u%02u%02u-%02u%02u%02u-%lu.dmp", state.prefix,
        static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
        static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
        static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond),
        static_cast<unsigned long>(process)));

    DWORD failure = 0UL;
    const HANDLE file =
        ::CreateFileW(path, GENERIC_WRITE, 0UL, nullptr, CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        failure = ::GetLastError();
    } else {
        MINIDUMP_EXCEPTION_INFORMATION exception{};
        exception.ThreadId = state.thread;
        exception.ExceptionPointers = state.pointers;
        exception.ClientPointers = FALSE;
        const auto type = static_cast<MINIDUMP_TYPE>(
            MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
            MiniDumpWithIndirectlyReferencedMemory |
            MiniDumpWithProcessThreadData);
        if (::MiniDumpWriteDump(
                ::GetCurrentProcess(), process, file, type,
                state.pointers != nullptr ? &exception : nullptr, nullptr,
                nullptr) == FALSE) {
            failure = ::GetLastError();
            if (failure == 0UL) {
                failure = ERROR_WRITE_FAULT;
            }
        }
        static_cast<void>(::FlushFileBuffers(file));
        ::CloseHandle(file);
    }

    char line[path_capacity + 160U]{};
    const int length =
        failure == 0UL
            ? ::sprintf_s(line,
                          "pixelsoup crash: wrote "
                          "%s%04u%02u%02u-%02u%02u%02u-%lu.dmp\n",
                          state.prefix_utf8, static_cast<unsigned>(now.wYear),
                          static_cast<unsigned>(now.wMonth),
                          static_cast<unsigned>(now.wDay),
                          static_cast<unsigned>(now.wHour),
                          static_cast<unsigned>(now.wMinute),
                          static_cast<unsigned>(now.wSecond),
                          static_cast<unsigned long>(process))
            : ::sprintf_s(line,
                          "pixelsoup crash: could not write a dump "
                          "(Windows error %lu)\n",
                          static_cast<unsigned long>(failure));
    say(line, length);
    // The log reads this process's stderr through a pipe on another thread.
    ::Sleep(log_drain_ms);
    ::SetEvent(state.done);
    return 0UL;
}

// Hands the fault to the writer and waits for it. Only the first faulting
// thread gets a dump: the same thread arriving again (terminate, then abort)
// returns at once, and any other thread is parked while the first finishes.
void write_dump(EXCEPTION_POINTERS *pointers) noexcept {
    const DWORD self = ::GetCurrentThreadId();
    DWORD expected = 0UL;
    if (!state.owner.compare_exchange_strong(expected, self)) {
        if (expected == self) {
            return;
        }
        ::Sleep(INFINITE);
    }
    if (!state.dumps) {
        if (state.quiet) {
            constexpr char line[] = "pixelsoup crash: no dump folder\n";
            say(line, static_cast<int>(sizeof(line) - 1U));
        }
        return;
    }
    state.pointers = pointers;
    state.thread = self;
    ::SetEvent(state.request);
    static_cast<void>(::WaitForSingleObject(state.done, dump_wait_ms));
}

[[noreturn]] void end_process(DWORD code) noexcept {
    ::TerminateProcess(::GetCurrentProcess(), code);
    for (;;) {
        ::Sleep(INFINITE);
    }
}

// A fault with no exception record of its own: the dump names this thread
// and where it stood.
void dump_here(DWORD code) noexcept {
    CONTEXT context{};
    ::RtlCaptureContext(&context);
    EXCEPTION_RECORD record{};
    record.ExceptionCode = code;
    record.ExceptionFlags = EXCEPTION_NONCONTINUABLE;
#if defined(_M_X64)
    record.ExceptionAddress = reinterpret_cast<PVOID>(context.Rip);
#elif defined(_M_ARM64)
    record.ExceptionAddress = reinterpret_cast<PVOID>(context.Pc);
#endif
    EXCEPTION_POINTERS pointers{&record, &context};
    write_dump(&pointers);
}

LONG WINAPI on_unhandled_exception(EXCEPTION_POINTERS *pointers) noexcept {
    write_dump(pointers);
    if (state.quiet) {
        end_process(pointers != nullptr && pointers->ExceptionRecord != nullptr
                        ? pointers->ExceptionRecord->ExceptionCode
                        : terminate_code);
    }
    // Windows carries on as it would have without us.
    return EXCEPTION_CONTINUE_SEARCH;
}

void on_terminate() noexcept {
    dump_here(terminate_code);
    if (state.quiet) {
        end_process(terminate_code);
    }
    if (state.previous_terminate != nullptr) {
        state.previous_terminate();
    }
    std::abort();
}

void on_abort(int) noexcept {
    dump_here(abort_code);
    if (state.quiet) {
        end_process(abort_code);
    }
    // Back in abort(), which finishes the way it always has.
    static_cast<void>(std::signal(SIGABRT, SIG_DFL));
}

void on_invalid_parameter(const wchar_t *, const wchar_t *, const wchar_t *,
                          unsigned int, uintptr_t) noexcept {
    dump_here(invalid_parameter_code);
    if (state.quiet) {
        end_process(invalid_parameter_code);
    }
    // What the C runtime does when nobody has asked to be told.
    __fastfail(FAST_FAIL_INVALID_ARG);
}

void on_pure_call() noexcept {
    dump_here(pure_call_code);
    if (state.quiet) {
        end_process(pure_call_code);
    }
    std::abort();
}

// Removes this name's oldest dumps so that, with one more written, `keep`
// remain. The names carry their time, so they sort by age.
void prune(const std::filesystem::path &directory, const std::wstring &stem,
           std::size_t keep) {
    std::error_code error;
    std::vector<std::filesystem::path> dumps;
    for (std::filesystem::directory_iterator entry{directory, error}, end;
         !error && entry != end; entry.increment(error)) {
        const std::wstring file = entry->path().filename().wstring();
        if (entry->path().extension() == L".dmp" &&
            file.starts_with(stem)) {
            dumps.push_back(entry->path());
        }
    }
    std::sort(dumps.begin(), dumps.end());
    const std::size_t room = keep == 0U ? 0U : keep - 1U;
    for (std::size_t index = 0U; index + room < dumps.size(); ++index) {
        std::filesystem::remove(dumps[index], error);
    }
}

// Prepares the dump's path and its writer. False leaves dumps off.
[[nodiscard]] bool prepare_dumps(const CrashReportConfig &config) {
    if (config.directory.empty()) {
        return false;
    }
    std::error_code error;
    std::filesystem::create_directories(config.directory, error);
    const std::wstring stem =
        std::filesystem::path{config.name.empty() ? std::string{"pixelsoup"}
                                                  : config.name}
            .wstring() +
        L"-crash-";
    const std::filesystem::path prefix = config.directory / stem;
    const std::wstring wide = prefix.wstring();
    const std::u8string narrow = prefix.u8string();
    if (wide.size() >= path_capacity || narrow.size() >= path_capacity) {
        std::fputs("pixelsoup crash dumps: off (the log folder's path is too "
                   "long)\n",
                   stderr);
        return false;
    }
    std::copy(wide.begin(), wide.end(), state.prefix);
    std::copy(narrow.begin(), narrow.end(), state.prefix_utf8);
    prune(config.directory, stem, config.keep);

    state.request = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    state.done = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (state.request == nullptr || state.done == nullptr) {
        return false;
    }
    const HANDLE writer =
        ::CreateThread(nullptr, 0U, dump_writer, nullptr, 0UL, nullptr);
    if (writer == nullptr) {
        std::fputs("pixelsoup crash dumps: off (could not start the dump "
                   "thread)\n",
                   stderr);
        return false;
    }
    ::CloseHandle(writer);
    return true;
}

} // namespace

void install_crash_reporting(const CrashReportConfig &config) {
    static std::atomic_flag installed;
    if (installed.test_and_set()) {
        return;
    }
    try {
        state.dumps = prepare_dumps(config);
    } catch (...) {
        state.dumps = false;
    }
    state.quiet = config.quiet;

    if (config.quiet) {
        ::SetErrorMode(::GetErrorMode() | SEM_FAILCRITICALERRORS |
                       SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        // abort() says nothing in a window and does not fail fast past the
        // handler below.
        static_cast<void>(
            ::_set_abort_behavior(0U, _WRITE_ABORT_MSG | _CALL_REPORTFAULT));
#if defined(_DEBUG)
        // A debug build's assertion goes to the log, not to a window with
        // Abort, Retry and Ignore on it.
        for (const int kind : {_CRT_WARN, _CRT_ERROR, _CRT_ASSERT}) {
            static_cast<void>(::_CrtSetReportMode(kind, _CRTDBG_MODE_FILE));
            static_cast<void>(::_CrtSetReportFile(kind, _CRTDBG_FILE_STDERR));
        }
#endif
    }

    ::SetUnhandledExceptionFilter(on_unhandled_exception);
    state.previous_terminate = std::set_terminate(on_terminate);
    static_cast<void>(std::signal(SIGABRT, on_abort));
    static_cast<void>(::_set_invalid_parameter_handler(on_invalid_parameter));
    static_cast<void>(::_set_purecall_handler(on_pure_call));
}

} // namespace mediaserver::app

#else

namespace mediaserver::app {

void install_crash_reporting(const CrashReportConfig &) {}

} // namespace mediaserver::app

#endif
