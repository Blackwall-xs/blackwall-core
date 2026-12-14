// Blackwall - experimental Xbox Series X|S (Scarlett / Gen9) title runner.
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "blackwall/gpu/dxil_validator.h"

namespace blackwall::dxil {

// ---------------------------------------------------------------------------
// #356: the offline batch validator.
//
// The runtime path used to load dxil.dll and let it refuse our own emitted
// modules at pipeline creation, which turned every emitter defect into a boot
// blocker and made a refusal class cost a boot per module.  The validator runs
// in one place now - this batch - which walks many lifted modules in one pass,
// groups the refusals by the class the validator's own message names, and keeps
// a capped set of examples per class for study.  The runtime path keeps the
// container hash it already computes as its contract (dxil_bitcode.h's
// BuildDxbcContainer writes it, dxil_validator.h's kRuntimeValidateEnv is the
// debug switch that puts the in-process verdict back, off by default).
//
// The classes are the ones the boot's own dumps measured, kept distinguishable
// so a class the emitter fixes shows up as a drop in its own bucket:
//   compare form    i351: an FCmp predicate the ISA spells and DXIL does not
//                   accept as emitted ("Invalid predicate in FCmp instruction!")
//   flag mismatch   the container's shader flags or feature info disagree with
//                   the module's own declarations ("Flags must match usage",
//                   "Container part ... does not match expected for module")
//   loop            #354: a constructed loop the validator cannot see a break
//                   in ("Loop must have break")
//   mixed-use       #355: one descriptor register declared as both a texture
//                   and a buffer ("buffer load/store only works on ...")
//   invalid record  i318: the bitcode or metadata the module carries does not
//                   parse ("Module bitcode is invalid.", "Invalid record")
//   truncated       the file is not a whole container: its header claims more
//                   bytes, parts or part table than the file carries, so it
//                   never reaches dxil.dll at all (DxilContainerShapeError is
//                   the guard, and it is what keeps a file cut short of a
//                   write from walking the validator off its buffer)
//   call failed     the Validate call itself failed: no verdict on the module
//   unavailable     no validator answered (no dxil.dll on the host)
//   other           a refusal text none of the classes above claims, kept
//                   separate so a new class is visible instead of absorbed
// ---------------------------------------------------------------------------

/// The class one validator verdict belongs to.
enum class DxilRefusalClass : uint8_t {
    kValidated = 0,
    kCompareForm = 1,
    kFlagMismatch = 2,
    kLoop = 3,
    kMixedUse = 4,
    kInvalidRecord = 5,
    kTruncated = 6,
    kCallFailed = 7,
    kUnavailable = 8,
    kOther = 9,
};

/// The class's short name, as the report and a log line want it.
const char* DxilRefusalClassName(DxilRefusalClass klass) noexcept;

/// The class the validator's error text names.  Pure, over the text alone: the
/// verdict's own shape (a failed call, no validator) is classified before its
/// text, because those two carry no judgement of the module.
DxilRefusalClass ClassifyDxilRefusalText(const std::string& error) noexcept;

/// One module the batch runs: a name the report can print (the dump's own file
/// name), and the container bytes.
struct DxilBatchModule {
    std::string name;
    std::vector<uint8_t> container;
};

/// Why these bytes cannot be handed to dxil.dll at all, or an empty string when
/// they can.
///
/// A dump is written while a title runs, so a `fopen` interrupted mid-write
/// leaves a file holding the first bytes of a container and nothing else.  The
/// validator has no length guard of its own: it parses the header, walks the
/// part table and reads parts to the offsets the header names, so a file cut
/// short of what its header claims takes the whole process down (measured: 32
/// and 40-byte prefixes of a 1752-byte container, exit 139).  This is that
/// guard, and it is the batch's, because the runtime only ever validated
/// containers it had just built itself.
///
/// What it requires, all of it from the container's own header:
///  - the 32-byte header is present (`DXBC`, digest, version, total, part
///    count), and the whole claimed container - bytes 20..total, which is the
///    region the header digest covers - lies inside the buffer;
///  - the part-count table of 4-byte offsets fits inside the claimed container;
///  - every part's own header (`fourcc` and length) and its length worth of
///    bytes fit inside it too.
///
/// It says nothing about the parts' contents: a container that is whole but
/// malformed is dxil.dll's to refuse, and the batch reports that refusal by the
/// class its message names.
std::string DxilContainerShapeError(const std::vector<uint8_t>& container);

/// What the batch keeps.  `example_cap` is how many modules of one class are
/// kept with their bytes and error text; the count of the class is exact
/// whether or not the examples were capped.  `dump_dir`, when non-empty, is
/// where WriteDxilBatchReport puts the examples.
struct DxilBatchOptions {
    size_t example_cap = 8;
    std::string dump_dir;
};

/// One kept module: what it is called, what the validator said, and the bytes
/// a reader needs to lift a reproduction from.
struct DxilBatchExample {
    std::string name;
    std::string error;
    std::vector<uint8_t> container;
};

/// One class's share of the batch.
struct DxilBatchClassReport {
    DxilRefusalClass klass = DxilRefusalClass::kOther;
    /// Every module of the batch that landed in this class.
    uint32_t count = 0;
    /// The first `example_cap` of them, in the order the batch met them.
    std::vector<DxilBatchExample> examples;
    /// True when `count` is past the examples kept: the class is bigger than
    /// what the report carries, and the report says so rather than pretending
    /// the examples are the whole class.
    bool examples_capped = false;
};

/// The whole batch's account.
struct DxilBatchReport {
    uint32_t total = 0;
    uint32_t validated = 0;
    /// Files that were not whole containers, so no validator saw them.  Its own
    /// count, apart from `refused`: nothing judged these bytes, and a batch
    /// whose dump was written by a dying boot is mostly this class.
    uint32_t truncated = 0;
    uint32_t refused = 0;
    uint32_t unjudged = 0;
    /// One entry per class that met at least one module, in class order.
    std::vector<DxilBatchClassReport> classes;
    /// The same account as text, one line per class plus one per kept example.
    std::string summary;

    /// The bucket for one class, or nullptr when the batch met none.
    const DxilBatchClassReport* Find(DxilRefusalClass klass) const noexcept;
    /// How many modules landed in one class (0 when the class is absent).
    uint32_t CountOf(DxilRefusalClass klass) const noexcept;
};

/// Files the verdict into the report's buckets.  Pure apart from the vectors it
/// grows, so a test can state the grouping without a dxil.dll: it takes a
/// verdict the caller built and a module, and adds one to the class the verdict
/// names.  `summary` is rebuilt from the counts on every call, so the text a
/// caller reads is always the account the buckets hold.
void AddDxilBatchVerdict(DxilBatchReport* report, const DxilBatchModule& module,
                         const DxilValidationResult& verdict,
                         const DxilBatchOptions& options);

/// Validates every module in one pass over the real validator and groups the
/// refusals.  The only caller of ValidateDxbcContainer on a batch: the tool and
/// the tests hand it modules, the runtime path does not.
///
/// Every module is checked with DxilContainerShapeError first and filed as
/// `truncated` without a call when it is not a whole container, so a dump
/// holding one half-written file still produces the report for every class.
DxilBatchReport ValidateDxilBatch(const std::vector<DxilBatchModule>& modules,
                                  const DxilBatchOptions& options);

/// Writes `report.summary` as `dxil-batch-report.txt` under `dir`, and each kept
/// example as `<dir>/<class>/<index>-<name>.bin` beside a `<...>.txt` holding
/// the validator's words for it.  `dir` is created when it does not exist.
/// Answers false and states why in `error` when nothing could be written.
bool WriteDxilBatchReport(const DxilBatchReport& report, const std::string& dir,
                          std::string* error);

}  // namespace blackwall::dxil
