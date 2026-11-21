#pragma once

#include <cstddef>
#include <filesystem>
#include <string>

namespace mediaserver::app {

// What a process leaves behind when it dies of a fault, and whether the
// operating system is allowed to put a window up about it.
struct CrashReportConfig final {
    // Where the dump goes: beside the process's logs. Empty writes none.
    std::filesystem::path directory;
    // Leads the dump's file name, as it leads the log's: "director",
    // "node-0", "agent-0".
    std::string name;
    // A render machine's desktop is the wall. With this set the process ends
    // at once on a fault: no Windows error window, no C runtime assertion or
    // abort window, nothing waiting for a click that nobody is there to
    // give, so the lifecycle agent can start the next one. Off, a dump is
    // still written and Windows then does whatever it would have done.
    bool quiet{};
    // Dumps of this name kept in the folder, the new one included. Older
    // ones are removed when the process starts.
    std::size_t keep{5U};
};

// Arranges for a minidump named
// `<name>-crash-<yyyymmdd>-<hhmmss>-<process id>.dmp` to be written when
// this process faults: an unhandled structured exception (an access
// violation, a stack overflow), std::terminate, abort(), a C runtime invalid
// parameter, or a pure virtual call. The dump holds every thread's stack and
// opens against the PDB shipped beside the executable.
//
// The dump is written by a thread started here, so a fault on an exhausted
// stack or with a damaged heap still gets one. A fail-fast the operating
// system raises itself (a stack-cookie failure, heap corruption it detects)
// ends the process without passing through here; `quiet` still keeps its
// window off the screen.
//
// Does its work once; later calls change nothing. Does nothing on platforms
// other than Windows.
void install_crash_reporting(const CrashReportConfig &config);

} // namespace mediaserver::app
