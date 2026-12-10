// Preloaded by `make smoke` (LD_PRELOAD) into hyprtester and the Hyprland it
// starts. It lets any process of this user ptrace them, so the smoke test can
// attach gdb to a hung Hyprland (hyprtail_smoke.cpp captureBacktrace). Under
// Yama ptrace_scope 1 only an ancestor could otherwise, and the gdb the test
// starts is Hyprland's sibling. Test-only: never part of the plugin.

#include <sys/prctl.h>

__attribute__((constructor)) static void allowPtrace(void) {
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
}
