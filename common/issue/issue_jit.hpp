#ifndef CPUFB_ISSUE_JIT_HPP
#define CPUFB_ISSUE_JIT_HPP

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "issue/issue_probe.hpp"

// Run-time assembly of mixed issue-probe kernels (ARM64 and x86-64).  The
// assembler emits, per class, the instruction for every chain index of its
// bank (IssueJitSpec::encodings) and kernels with an empty body; a kernel for
// any pattern c is then their entry, the pattern's instructions in the order
// the assembled kernels use (each class rotating over its own registers,
// classes evenly interleaved or in blocks), the loop control back to the body
// and their exit.  The probe compares the result with assembled kernels byte
// by byte before it trusts it.
//
// Loop control is the only architecture-specific code:
//   ARM64   subs x1, x1, #1; b.ne <body>
//   x86-64  dec %rsi; jne <body>   (rel8 when it reaches, else rel32)

namespace cpufb {

typedef std::vector<uint8_t> IssueCode;

// The 32 instructions of one class, one per chain index, from the records of
// IssueJitSpec::encodings (a four-byte header whose first byte is the length,
// then the instruction; length 0 where the bank has no register).
std::vector<IssueCode> issue_jit_decode(const unsigned char *records);

// Chain base and count of every class of a mix, by the rules of the
// architecture's _ISSUE_.S (IssueJitLayout): a class alone in its bank takes
// the bank's default; two vector classes split the bank major:minor, the
// class with more instructions per pattern being the major one (the first on
// a tie); three vector classes take a third each; two tile classes take half
// of the tiles each.
std::vector<std::pair<int, int>> issue_jit_partition(const IssueJitLayout &layout,
    const std::vector<int> &banks, const std::vector<int> &counts);

// The body of the kernel of pattern `counts`: ISSUE_MIX_REPEATS(n) patterns,
// interleaved (each slot to the class furthest behind its share, the first
// on a tie) or, for `blocked`, in runs of 4 c_i instructions of each class.
IssueCode issue_jit_body(const std::vector<const std::vector<IssueCode> *> &encodings,
    const std::vector<std::pair<int, int>> &slots, const std::vector<int> &counts,
    bool blocked);

// Entry and exit of an empty-body kernel: the bytes before and after its loop
// control, the exit ending at the first return; false if the kernel does not
// have that shape within max_bytes.
bool issue_jit_split_template(const uint8_t *code, size_t max_bytes,
    IssueCode *entry, IssueCode *exit_code);

// A whole kernel: entry, body, loop control back to the body, exit.
IssueCode issue_jit_kernel(const IssueCode &entry, const IssueCode &body,
    const IssueCode &exit_code);

// Executable copies of run-time kernels, freed with the arena.
class IssueJitArena
{
public:
    IssueJitArena() {}
    ~IssueJitArena();
    IssueJitArena(const IssueJitArena &) = delete;
    IssueJitArena &operator=(const IssueJitArena &) = delete;
    // nullptr when the system refuses executable memory.
    IssueKernelFn install(const IssueCode &code);

private:
    std::vector<std::pair<void *, size_t>> blocks_;
};

// Whether this build can assemble kernels at run time at all.
bool issue_jit_supported();

} // namespace cpufb

#endif
