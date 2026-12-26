// Files the VST2 scanner has to survive: BAD_CRASH has a "main" which is not a
// VST entry (like a bridge of Carla), BAD_HANG never returns.

#include <unistd.h>

extern "C" __attribute__((visibility("default")))
#ifdef BAD_CRASH
void* bad_entry(int, char** argv) __asm__("main");
void* bad_entry(int, char** argv) { *static_cast<volatile char*>(nullptr) = argv[0][0]; return nullptr; }
#else
void* VSTPluginMain(void*) { for (;;) pause(); }
#endif
