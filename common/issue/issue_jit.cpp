#include "issue/issue_jit.hpp"

#include <cstring>

#include "issue/issue_layout.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#endif

namespace cpufb {

namespace {

// "subs x1, x1, #1" and "b.ne .-4", the loop control of an empty body, and
// "ret".
const uint32_t kSubsX1 = 0xF1000421u;
const uint32_t kBneBack1 = 0x54FFFFE1u;
const uint32_t kRet = 0xD65F03C0u;

bool is_bne(uint32_t word) { return (word & 0xFF00001Fu) == 0x54000001u; }

// b.ne to a word `delta` words away (negative: backwards).
uint32_t encode_bne(long delta)
{
    return 0x54000001u | ((static_cast<uint32_t>(delta) & 0x7FFFFu) << 5);
}

} // namespace

std::vector<std::pair<int, int>> issue_jit_partition(
    const std::vector<int> &banks, const std::vector<int> &counts)
{
    const size_t k = banks.size();
    std::vector<std::pair<int, int>> slots(k);
    for (size_t i = 0; i < k; ++i) {
        switch (banks[i]) {
        case ISSUE_BANK_VEC: slots[i] = std::make_pair(8, 16); break;
        case ISSUE_BANK_GPR: slots[i] = std::make_pair(0, 16); break;
        case ISSUE_BANK_ZA64: slots[i] = std::make_pair(0, 8); break;
        default: slots[i] = std::make_pair(0, 4); break;
        }
    }
    // Two vector classes: the major one v8-v23, the minor one v24-v31.
    auto split = [&](size_t a, size_t b) {
        const size_t major = counts[a] >= counts[b] ? a : b;
        const size_t minor = major == a ? b : a;
        slots[major] = std::make_pair(8, 16);
        slots[minor] = std::make_pair(24, 8);
    };
    std::vector<size_t> vec;
    for (size_t i = 0; i < k; ++i)
        if (banks[i] == ISSUE_BANK_VEC) vec.push_back(i);
    if (k == 2 && vec.size() == 2) split(0, 1);
    if (k == 3) {
        if (vec.size() == 3) {
            slots[0] = std::make_pair(8, 8);
            slots[1] = std::make_pair(16, 8);
            slots[2] = std::make_pair(24, 8);
        } else if (vec.size() == 2) {
            split(vec[0], vec[1]);
        }
    }
    return slots;
}

std::vector<uint32_t> issue_jit_body(
    const std::vector<const uint32_t *> &encodings,
    const std::vector<std::pair<int, int>> &slots,
    const std::vector<int> &counts, bool blocked)
{
    const size_t k = counts.size();
    int n = 0;
    for (int c : counts) n += c;
    std::vector<uint32_t> body;
    if (n <= 0) return body;
    std::vector<int> ctr(k, 0);
    auto step = [&](size_t i) {
        body.push_back(encodings[i][slots[i].first + ctr[i]]);
        if (++ctr[i] >= slots[i].second) ctr[i] = 0;
    };
    const int repeats = ISSUE_MIX_REPEATS(n);
    if (blocked) {
        for (int r = 0; r < repeats / 4; ++r)
            for (size_t i = 0; i < k; ++i)
                for (int j = 0; j < 4 * counts[i]; ++j) step(i);
        return body;
    }
    for (int r = 0; r < repeats; ++r) {
        std::vector<int> err(counts.begin(), counts.end());
        for (int slot = 0; slot < n; ++slot) {
            size_t pick = 0;
            for (size_t i = 1; i < k; ++i)
                if (err[i] > err[pick]) pick = i;
            step(pick);
            err[pick] -= n;
            for (size_t i = 0; i < k; ++i) err[i] += counts[i];
        }
    }
    return body;
}

bool issue_jit_split_template(const uint32_t *words, size_t max_words,
    std::vector<uint32_t> *entry, std::vector<uint32_t> *exit_words)
{
    if (words == nullptr) return false;
    for (size_t i = 0; i + 1 < max_words; ++i) {
        if (words[i] != kSubsX1 || words[i + 1] != kBneBack1) continue;
        entry->assign(words, words + i);
        exit_words->clear();
        for (size_t j = i + 2; j < max_words; ++j) {
            exit_words->push_back(words[j]);
            if (words[j] == kRet) return true;
        }
        return false;
    }
    return false;
}

std::vector<uint32_t> issue_jit_kernel(const std::vector<uint32_t> &entry,
    const std::vector<uint32_t> &body, const std::vector<uint32_t> &exit_words)
{
    std::vector<uint32_t> words(entry);
    words.insert(words.end(), body.begin(), body.end());
    words.push_back(kSubsX1);
    words.push_back(encode_bne(-static_cast<long>(body.size()) - 1));
    words.insert(words.end(), exit_words.begin(), exit_words.end());
    return words;
}

bool issue_jit_read_kernel(const uint32_t *words, size_t max_words,
    std::vector<uint32_t> *out)
{
    if (words == nullptr) return false;
    for (size_t i = 0; i + 1 < max_words; ++i) {
        if (words[i] != kSubsX1 || !is_bne(words[i + 1])) continue;
        for (size_t j = i + 2; j < max_words; ++j)
            if (words[j] == kRet) {
                out->assign(words, words + j + 1);
                return true;
            }
        return false;
    }
    return false;
}

bool issue_jit_supported()
{
#if defined(__aarch64__) || defined(_M_ARM64)
    return true;
#else
    return false;
#endif
}

IssueKernelFn IssueJitArena::install(const std::vector<uint32_t> &words)
{
#if defined(__aarch64__) || defined(_M_ARM64)
    const size_t bytes = words.size() * sizeof(uint32_t);
    if (bytes == 0) return nullptr;
#if defined(_WIN32)
    void *p = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (p == nullptr) return nullptr;
    std::memcpy(p, words.data(), bytes);
    DWORD old = 0;
    if (!VirtualProtect(p, bytes, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(p, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), p, bytes);
    blocks_.push_back(std::make_pair(p, bytes));
#elif defined(__APPLE__)
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    pthread_jit_write_protect_np(0);
    std::memcpy(p, words.data(), bytes);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(p, bytes);
    blocks_.push_back(std::make_pair(p, bytes));
#else
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    std::memcpy(p, words.data(), bytes);
    if (mprotect(p, bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(p, bytes);
        return nullptr;
    }
    __builtin___clear_cache(static_cast<char *>(p), static_cast<char *>(p) + bytes);
    blocks_.push_back(std::make_pair(p, bytes));
#endif
    IssueKernelFn fn;
    std::memcpy(&fn, &p, sizeof(fn));
    return fn;
#else
    (void)words;
    return nullptr;
#endif
}

IssueJitArena::~IssueJitArena()
{
    for (const auto &block : blocks_) {
#if defined(_WIN32)
        VirtualFree(block.first, 0, MEM_RELEASE);
#else
        munmap(block.first, block.second);
#endif
    }
}

} // namespace cpufb
