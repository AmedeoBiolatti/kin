#include "eval_telemetry.hpp"

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#elif defined(__linux__)
#include <sys/resource.h>
#include <unistd.h>
#endif

namespace kin::detail {

u64 EvalTelemetry::resident_bytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return counters.WorkingSetSize;
#elif defined(__linux__)
    std::ifstream statm("/proc/self/statm");
    u64 total = 0, resident = 0;
    const long page = sysconf(_SC_PAGESIZE);
    if (page > 0 && statm >> total >> resident)
        return resident * static_cast<u64>(page);
#endif
    return 0;
}

// Use the process high-water mark to include short-lived allocations between frames.
u64 EvalTelemetry::peak_rss_bytes() {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters)))
        return counters.PeakWorkingSetSize;
#elif defined(__linux__)
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss > 0)
        return static_cast<u64>(usage.ru_maxrss) * 1024;
#endif
    return 0;
}

} // namespace kin::detail
