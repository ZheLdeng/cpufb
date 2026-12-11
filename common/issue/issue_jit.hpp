#ifndef CPUFB_ISSUE_JIT_HPP
#define CPUFB_ISSUE_JIT_HPP

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "issue/issue_probe.hpp"

// Run-time assembly of mixed issue-probe kernels (ARM64).  The assembler
// emits, per class, the instruction for every chain index of its bank
// (IssueJitSpec::encodings) and kernels with an empty body; a kernel for any
// pattern c is then their entry, the pattern's instructions in the order the
// assembled kernels use (each class rotating over its own registers, classes
// evenly interleaved or in blocks), "subs x1, x1, #1; b.ne" back to the body,
// and their exit.  issue_jit_matches_static() checks the result against the
// assembled kernels word by word before the probe trusts it.

namespace cpufb {

// Chain base and count of every class of a mix, by the rules of
// arm64/asm/_ISSUE_.S: a class alone in its bank takes its default (vector
// 16 from v8, general 16, ZA 4, ZA64 8); two vector classes split v8-v31
// 16:8, the class with more instructions per pattern taking 16 (the first
// on a tie); three vector classes take 8 each.
std::vector<std::pair<int, int>> issue_jit_partition(
    const std::vector<int> &banks, const std::vector<int> &counts);

// The body of the kernel of pattern `counts`: ISSUE_MIX_REPEATS(n) patterns,
// interleaved (each slot to the class furthest behind its share, the first
// on a tie) or, for `blocked`, in runs of 4 c_i instructions of each class.
std::vector<uint32_t> issue_jit_body(
    const std::vector<const uint32_t *> &encodings,
    const std::vector<std::pair<int, int>> &slots,
    const std::vector<int> &counts, bool blocked);

// Entry and exit of an empty-body kernel: the words before and after its
// "subs x1, x1, #1; b.ne .-4"; false if the kernel does not have that shape.
bool issue_jit_split_template(const uint32_t *words, size_t max_words,
    std::vector<uint32_t> *entry, std::vector<uint32_t> *exit_words);

// A whole kernel: entry, body, loop control, exit.
std::vector<uint32_t> issue_jit_kernel(const std::vector<uint32_t> &entry,
    const std::vector<uint32_t> &body, const std::vector<uint32_t> &exit_words);

// The words of an assembled kernel, from its entry to the "ret" after its
// loop; false if no loop or "ret" is found within max_words.
bool issue_jit_read_kernel(const uint32_t *words, size_t max_words,
    std::vector<uint32_t> *out);

// Executable copies of run-time kernels, freed with the arena.
class IssueJitArena
{
public:
    IssueJitArena() {}
    ~IssueJitArena();
    IssueJitArena(const IssueJitArena &) = delete;
    IssueJitArena &operator=(const IssueJitArena &) = delete;
    // nullptr when the system refuses executable memory.
    IssueKernelFn install(const std::vector<uint32_t> &words);

private:
    std::vector<std::pair<void *, size_t>> blocks_;
};

// Whether this build can assemble kernels at run time at all.
bool issue_jit_supported();

} // namespace cpufb

#endif
