# Doc notes for issue 526

[[entry]]
title = I526 - Low-4 GiB virtual cushion reserved before D3D12 device creation (Issue #526, n/i526-low4g-cushion
doc = docs/AAA_READINESS.md
section = aaa-readiness/phase-e
order = 28
text <<BLACKWALL_TEXT
- [x] **I526 - Low-4 GiB virtual cushion reserved before D3D12 device creation ([Issue #526](https://github.com/Blackwall-xs/blackwall-core/issues/526), `n/i526-low4g-cushion`):** a 512 MiB virtual-only range is reserved below 4 GiB before the host D3D12 device is created (`D3D12XboxCreateDevice`, `D3D12XsCreateDevice`, `D3D12Backend::Initialize`, plus the `XboxBvhBuilder` and `bcpack_gpu` host device creations) so the driver's shader compiler cannot exhaust the low address space the title's 32-bit pool allocations need. One process-wide state holds the cushion across the runner executable and every shim module that links the static core (a named mapping keyed by the process id, the same pattern as the boot and API trace pages); the reservation happens once per process however many device entries run. The guest `VirtualAlloc` hook's below-4 GiB fallback releases the cushion when a request finds no free run, checks that the free succeeded, keeps the base on failure, and retries the placement; one line is logged on reserve and one on the first no-room path of the process. Behind `BLACKWALL_LOW4G_CUSHION` (on by default; exact `0`, `off`, `false`, `OFF` or `FALSE` turns it off). Verified in `test_low4g_cushion`: the switch and log text, reserve once, release on pressure, a failed free keeping the base and the single no-room line over an injected backend, plus a real host reservation below 4 GiB that is `MEM_RESERVE` only and not committed, released on pressure and not reserved again; and in `test_low4g_cushion_split`, a separate DLL and the test executable each linking the static core, reserving through the DLL and releasing through the executable's own copy, with both sides seeing the same held base, the release, and no re-reserve. *(not yet counted in the Phase E percentage)*

BLACKWALL_TEXT
