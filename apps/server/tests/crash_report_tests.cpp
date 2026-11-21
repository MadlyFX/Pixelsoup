#include "crash_report.hpp"

#include <iostream>

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <dbghelp.h>

#include <io.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

namespace app = mediaserver::app;
namespace fs = std::filesystem;

#define CHECK(condition)                                                    \
    do {                                                                    \
        if (!(condition)) {                                                 \
            throw std::runtime_error{"check failed: " #condition};         \
        }                                                                   \
    } while (false)

constexpr DWORD access_violation = 0xC0000005UL;
constexpr DWORD stack_overflow = 0xC00000FDUL;
// A child that has not ended by now is waiting on a window.
constexpr DWORD child_limit_ms = 60'000UL;

// ---- The child: installs crash reporting, then faults as asked. ----------

void throws() { throw std::runtime_error{"deliberate"}; }
void through_noexcept(void (*call)()) noexcept { call(); }

volatile int recursion_goes_on = 1;
int recurse(int depth) {
    volatile char frame[1024];
    frame[0] = static_cast<char>(depth);
    if (recursion_goes_on != 0) {
        return recurse(depth + 1) + frame[0];
    }
    return frame[0];
}

int run_child(std::wstring_view fault, const fs::path &directory, bool quiet,
              std::size_t keep) {
    app::CrashReportConfig config{};
    config.directory = directory;
    config.name = "node-7";
    config.quiet = quiet;
    config.keep = keep;
    app::install_crash_reporting(config);

    if (fault == L"access") {
        volatile int *const nowhere = nullptr;
        *nowhere = 42;
    } else if (fault == L"terminate") {
        through_noexcept(throws);
    } else if (fault == L"abort") {
        std::abort();
    } else if (fault == L"invalid") {
        volatile int no_such_file = -1;
        static_cast<void>(::_close(no_such_file));
    } else if (fault == L"overflow") {
        static_cast<void>(recurse(0));
    }
    // Reached only when the fault did not end the process.
    return 0;
}

// ---- The parent: starts children and looks at what they left. ------------

struct Outcome final {
    bool ended{};
    DWORD exit_code{};
    DWORD process{};
};

[[nodiscard]] std::wstring own_path() {
    std::wstring path(32'768U, L'\0');
    const DWORD length = ::GetModuleFileNameW(
        nullptr, path.data(), static_cast<DWORD>(path.size()));
    CHECK(length != 0UL && length < path.size());
    path.resize(length);
    return path;
}

[[nodiscard]] Outcome crash_a_child(std::wstring_view fault,
                                    const fs::path &directory, bool quiet,
                                    std::size_t keep = 5U) {
    const std::wstring program = own_path();
    std::wstring command = L"\"" + program + L"\" --fault ";
    command += fault;
    command += L" \"" + directory.wstring() + L"\" ";
    command += quiet ? L"quiet " : L"loud ";
    command += std::to_wstring(keep);

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    CHECK(::CreateProcessW(program.c_str(), command.data(), nullptr, nullptr,
                           FALSE, 0UL, nullptr, nullptr, &startup,
                           &child) != FALSE);
    Outcome outcome{};
    outcome.process = child.dwProcessId;
    if (::WaitForSingleObject(child.hProcess, child_limit_ms) ==
        WAIT_OBJECT_0) {
        outcome.ended = true;
        CHECK(::GetExitCodeProcess(child.hProcess, &outcome.exit_code) !=
              FALSE);
    } else {
        ::TerminateProcess(child.hProcess, 1U);
        static_cast<void>(::WaitForSingleObject(child.hProcess, 5'000UL));
    }
    ::CloseHandle(child.hThread);
    ::CloseHandle(child.hProcess);
    return outcome;
}

// A folder of its own for one test, removed afterwards.
class Scratch final {
public:
    explicit Scratch(std::string_view label)
        : path_(fs::temp_directory_path() /
                ("pixelsoup-crash-report-" +
                 std::to_string(::GetCurrentProcessId()) + "-" +
                 std::string{label})) {
        std::error_code error;
        fs::remove_all(path_, error);
        fs::create_directories(path_);
    }
    Scratch(const Scratch &) = delete;
    Scratch &operator=(const Scratch &) = delete;
    ~Scratch() {
        std::error_code error;
        fs::remove_all(path_, error);
    }
    [[nodiscard]] const fs::path &path() const noexcept { return path_; }

private:
    fs::path path_;
};

[[nodiscard]] std::vector<fs::path> files_named(const fs::path &directory,
                                                std::string_view prefix) {
    std::vector<fs::path> found;
    for (const auto &entry : fs::directory_iterator{directory}) {
        if (entry.path().filename().string().starts_with(prefix)) {
            found.push_back(entry.path());
        }
    }
    std::sort(found.begin(), found.end());
    return found;
}

[[nodiscard]] std::vector<char> bytes_of(const fs::path &file) {
    std::ifstream in{file, std::ios::binary};
    CHECK(in.good());
    return std::vector<char>{std::istreambuf_iterator<char>{in},
                             std::istreambuf_iterator<char>{}};
}

struct DumpFacts final {
    std::size_t bytes{};
    std::uint32_t exception_code{};
    std::uint32_t faulting_thread{};
    std::uint32_t threads{};
};

// Reads a dump the way a debugger does: its exception record and its thread
// list. Nullopt when the file is not a dump Windows can read.
[[nodiscard]] std::optional<DumpFacts> read_dump(const fs::path &file) {
    std::vector<char> bytes = bytes_of(file);
    if (bytes.size() < 4U ||
        std::string_view{bytes.data(), 4U} != std::string_view{"MDMP"}) {
        return std::nullopt;
    }
    DumpFacts facts{};
    facts.bytes = bytes.size();
    void *stream = nullptr;
    ULONG size = 0UL;
    if (::MiniDumpReadDumpStream(bytes.data(), ExceptionStream, nullptr,
                                 &stream, &size) == FALSE ||
        stream == nullptr || size < sizeof(MINIDUMP_EXCEPTION_STREAM)) {
        return std::nullopt;
    }
    const auto *const exception =
        static_cast<const MINIDUMP_EXCEPTION_STREAM *>(stream);
    facts.exception_code = exception->ExceptionRecord.ExceptionCode;
    facts.faulting_thread = exception->ThreadId;
    if (::MiniDumpReadDumpStream(bytes.data(), ThreadListStream, nullptr,
                                 &stream, &size) == FALSE ||
        stream == nullptr || size < sizeof(ULONG32)) {
        return std::nullopt;
    }
    facts.threads =
        static_cast<const MINIDUMP_THREAD_LIST *>(stream)->NumberOfThreads;
    return facts;
}

// The one dump a child left: named for the process that faulted, and
// readable.
[[nodiscard]] DumpFacts the_dump(const fs::path &directory,
                                 const Outcome &outcome) {
    const std::vector<fs::path> dumps = files_named(directory, "node-7-crash-");
    CHECK(dumps.size() == 1U);
    const std::string name = dumps.front().filename().string();
    CHECK(name.ends_with("-" + std::to_string(outcome.process) + ".dmp"));
    const auto facts = read_dump(dumps.front());
    CHECK(facts.has_value());
    CHECK(facts->faulting_thread != 0U);
    // The faulting thread and the one that wrote the dump, at least.
    CHECK(facts->threads >= 2U);
    return *facts;
}

void an_access_violation_leaves_a_dump_and_ends_with_its_code() {
    const Scratch scratch{"access"};
    const Outcome outcome = crash_a_child(L"access", scratch.path(), true);
    CHECK(outcome.ended);
    CHECK(outcome.exit_code == access_violation);
    CHECK(the_dump(scratch.path(), outcome).exception_code ==
          access_violation);
}

void a_stack_overflow_still_gets_its_dump() {
    const Scratch scratch{"overflow"};
    const Outcome outcome = crash_a_child(L"overflow", scratch.path(), true);
    CHECK(outcome.ended);
    CHECK(outcome.exit_code == stack_overflow);
    CHECK(the_dump(scratch.path(), outcome).exception_code == stack_overflow);
}

// The faults that are not Windows exceptions: each ends the process with a
// failure code and one dump, and none of them waits on a window.
void terminate_abort_and_a_bad_parameter_each_leave_a_dump() {
    for (const std::wstring_view fault :
         {std::wstring_view{L"terminate"}, std::wstring_view{L"abort"},
          std::wstring_view{L"invalid"}}) {
        const Scratch scratch{"runtime"};
        const Outcome outcome = crash_a_child(fault, scratch.path(), true);
        CHECK(outcome.ended);
        CHECK(outcome.exit_code != 0UL);
        // Not the access violation's code: each kind names itself.
        const DumpFacts facts = the_dump(scratch.path(), outcome);
        CHECK(facts.exception_code != 0U);
        CHECK(facts.exception_code != access_violation);
        CHECK(facts.exception_code == outcome.exit_code);
    }
}

void the_three_runtime_faults_have_different_codes() {
    std::array<DWORD, 3U> codes{};
    std::size_t index = 0U;
    for (const std::wstring_view fault :
         {std::wstring_view{L"terminate"}, std::wstring_view{L"abort"},
          std::wstring_view{L"invalid"}}) {
        const Scratch scratch{"codes"};
        const Outcome outcome = crash_a_child(fault, scratch.path(), true);
        CHECK(outcome.ended);
        codes[index++] = outcome.exit_code;
    }
    CHECK(codes[0] != codes[1] && codes[1] != codes[2] &&
          codes[0] != codes[2]);
}

// Windows keeps its own handling when the process is not quiet, and the dump
// is written first. The test turns the Windows error window off for itself,
// which a child inherits, so nothing appears while it runs.
void a_process_that_is_not_quiet_still_leaves_a_dump() {
    const UINT before = ::SetErrorMode(SEM_FAILCRITICALERRORS |
                                       SEM_NOGPFAULTERRORBOX);
    const Scratch scratch{"loud"};
    const Outcome outcome = crash_a_child(L"access", scratch.path(), false);
    ::SetErrorMode(before);
    CHECK(outcome.ended);
    CHECK(outcome.exit_code == access_violation);
    CHECK(the_dump(scratch.path(), outcome).exception_code ==
          access_violation);
}

void without_a_folder_the_process_still_ends() {
    const Outcome outcome = crash_a_child(L"access", fs::path{}, true);
    CHECK(outcome.ended);
    CHECK(outcome.exit_code == access_violation);
}

void write_text(const fs::path &file, std::string_view text) {
    std::ofstream out{file, std::ios::binary};
    out << text;
    CHECK(out.good());
}

// Old dumps of this name make room; other names and the log are not touched.
void old_dumps_of_the_same_name_make_room_for_the_new_one() {
    const Scratch scratch{"keep"};
    const std::array<std::string_view, 6U> stale{
        "node-7-crash-20200101-000000-11.dmp",
        "node-7-crash-20200102-000000-12.dmp",
        "node-7-crash-20200103-000000-13.dmp",
        "node-7-crash-20200104-000000-14.dmp",
        "node-7-crash-20200105-000000-15.dmp",
        "node-7-crash-20200106-000000-16.dmp"};
    for (const std::string_view name : stale) {
        write_text(scratch.path() / name, "stale");
    }
    const std::array<std::string_view, 3U> bystanders{
        "node-70-crash-20200101-000000-21.dmp",
        "director-crash-20200101-000000-22.dmp", "node-7.log"};
    for (const std::string_view name : bystanders) {
        write_text(scratch.path() / name, "bystander");
    }

    const Outcome outcome =
        crash_a_child(L"access", scratch.path(), true, 3U);
    CHECK(outcome.ended);

    const std::vector<fs::path> kept =
        files_named(scratch.path(), "node-7-crash-");
    CHECK(kept.size() == 3U);
    CHECK(kept[0].filename() == "node-7-crash-20200105-000000-15.dmp");
    CHECK(kept[1].filename() == "node-7-crash-20200106-000000-16.dmp");
    CHECK(read_dump(kept[2]).has_value());
    for (const std::string_view name : bystanders) {
        CHECK(fs::exists(scratch.path() / name));
    }
}

struct Test final {
    const char *name;
    void (*run)();
};

} // namespace

int wmain(int argc, wchar_t **argv) {
    if (argc == 6 && std::wstring_view{argv[1]} == L"--fault") {
        return run_child(argv[2], fs::path{argv[3]},
                         std::wstring_view{argv[4]} == L"quiet",
                         static_cast<std::size_t>(std::wcstoul(argv[5], nullptr,
                                                               10)));
    }
    const std::array<Test, 7U> cases{{
        {"an access violation leaves a dump and ends with its code",
         an_access_violation_leaves_a_dump_and_ends_with_its_code},
        {"a stack overflow still gets its dump",
         a_stack_overflow_still_gets_its_dump},
        {"terminate, abort and a bad parameter each leave a dump",
         terminate_abort_and_a_bad_parameter_each_leave_a_dump},
        {"the three runtime faults have different codes",
         the_three_runtime_faults_have_different_codes},
        {"a process that is not quiet still leaves a dump",
         a_process_that_is_not_quiet_still_leaves_a_dump},
        {"without a folder the process still ends",
         without_a_folder_the_process_still_ends},
        {"old dumps of the same name make room for the new one",
         old_dumps_of_the_same_name_make_room_for_the_new_one},
    }};
    std::size_t failures = 0U;
    for (const Test &test : cases) {
        try {
            test.run();
            std::cout << "[pass] " << test.name << '\n';
        } catch (const std::exception &error) {
            ++failures;
            std::cerr << "[fail] " << test.name << ": " << error.what()
                      << '\n';
        }
    }
    std::cout << cases.size() - failures << '/' << cases.size()
              << " tests passed\n";
    return failures == 0U ? 0 : 1;
}

#else

int main() {
    std::cout << "crash reporting is Windows-only; nothing to check here\n";
    return 0;
}

#endif
