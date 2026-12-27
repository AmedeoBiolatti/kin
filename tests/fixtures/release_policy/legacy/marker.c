#ifdef _WIN32
__declspec(dllexport)
#endif
int kin_release_marker(void) { return 42; }

#ifdef _WIN32
__declspec(dllexport)
#endif
const char* kin_release_file(void) { return __FILE__; }
