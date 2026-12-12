// Linked into the instrumented library only: the server never exits by itself, so SIGTERM writes
// the profile (to LLVM_PROFILE_FILE). Call sites are idle by then: the client is gone.
#include <signal.h>
#include <unistd.h>

int __llvm_profile_write_file(void);

static void dump(int signal_number) {
    (void)signal_number;
    _exit(__llvm_profile_write_file() ? 1 : 0);
}

__attribute__((constructor)) static void install(void) { signal(SIGTERM, dump); }
