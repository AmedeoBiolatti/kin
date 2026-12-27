#include <cstdio>
#include <source_location>

extern "C" int kin_release_marker(void);
extern "C"
#ifdef _WIN32
    __declspec(dllimport)
#endif
    const char* kin_release_file(void);

int main() {
    // The files' names as asserts and log lines have them: release_policy_tests.cmake looks for this machine's folders.
    std::printf("%s\n%s\n%s\n", __FILE__, std::source_location::current().file_name(), kin_release_file());
    return kin_release_marker() == 42 ? 0 : 1;
}
