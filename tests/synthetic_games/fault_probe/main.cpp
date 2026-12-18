// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

// Issue #569: the faulted synthetic guest. Entered through its exported entry
// point it writes through a null pointer at once, so a boot with --report
// exercises the guest-fault path of the boot report end to end: the report is
// written with exit class guest-fault and the access-violation fault class,
// and carries no guest address.

extern "C" __declspec(dllexport) int ScarlettGuestMain() {
    volatile int* null_pointer = nullptr;
    *null_pointer = 42;
    return 0;
}

int main() { return ScarlettGuestMain(); }
