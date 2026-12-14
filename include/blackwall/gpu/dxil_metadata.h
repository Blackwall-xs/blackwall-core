// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace blackwall::gpu {

struct DxbcLinkageReport;

// Issue #325: the DXIL bitcode metadata editor for pass-through console SM6
// modules.  The i314 container repair widens the vertex stage's OSG1 so the
// declared interface covers every pixel input row, and a host that validates
// the container against the module refuses the result: dxil.dll compares the
// container's signature parts against the module's own DXIL metadata
// ("Container part 'Program Output Signature' does not match expected for
// module", issue #322).  The lift-level fix (#324) declares the rows where a
// lift exists; a pass-through console module has no lift, so the rows have to
// be declared in the module's `dx.entryPoints` signature metadata itself.

// Repairs a pass-through SM6 vertex container so the module's DXIL metadata,
// the container's OSG1 and the PSV0 output table all state the same output
// interface, which is the interface the pixel stage reads: the consumer's
// missing rows (the same consumer-to-producer rule PR #315/#324 apply -
// same semantic name case-insensitive, same index, register equality, mask
// subset) are declared on the module's `dx.entryPoints` output signature
// metadata and on the container's PSV0 output table, beside the OSG1 rows the
// container repair already wrote.
//
// The module's instructions are never touched: the edit rewrites the module
// metadata block (appending records for the declared rows, amending the
// fields of rows the consumer reads differently), the constants block (only
// when a declared field needs a constant the module does not carry) and the
// enclosing block-length words; every other byte of the module is re-emitted
// as it was read.  The PSV0 keeps the console's own runtime-info bytes and
// rebuilds only the signature element tables the declared rows touch.  The
// result is validated with dxil.dll before it is returned: a container the
// validator still refuses is not a repair, and the caller keeps its own
// bytes.
//
// Refused, with `report->refusal_reason` named, when either container does
// not parse, when the vertex container carries no DXIL part (an SM5 container
// needs no module edit - the container repair alone holds there), when the
// module's metadata has a shape this editor does not rewrite (function-local
// metadata, an entry node that is not the DXIL entry shape), or when dxil.dll
// is unavailable or still refuses the edited container.
bool RepairGraphicsVsPsLinkageModule(const std::vector<uint8_t>& vs_container,
                                     const std::vector<uint8_t>& ps_container,
                                     std::vector<uint8_t>* out,
                                     DxbcLinkageReport* report);

// The same repair, with its answer cached per shader pair: a title that asks
// for the same state twice, or asks for many states built from the same two
// modules, pays for one parse and one edit.  Both positive answers (the
// edited bytes) and negative ones (the reason the edit was refused) are
// cached, each with the report its decision produced, so a hit reports the
// same answer a fresh run would.
bool RepairGraphicsVsPsLinkageModuleCached(
    const std::vector<uint8_t>& vs_container, const std::vector<uint8_t>& ps_container,
    std::vector<uint8_t>* out, DxbcLinkageReport* report);

}  // namespace blackwall::gpu
