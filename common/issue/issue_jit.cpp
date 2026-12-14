#include "issue/issue_jit.hpp"

#include <cstring>

#include "issue/issue_layout.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__) && defined(__aarch64__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif
#endif

namespace cpufb {

namespace {

#if defined(__x86_64__) || defined(_M_X64)
// dec %rsi; jne .-3 (the empty body), and ret.
const uint8_t kLoopEmpty[] = {0x48, 0xFF, 0xCE, 0x75, 0xFB};
const uint8_t kRet[] = {0xC3};

void put_loop(IssueCode &code, size_t body_bytes)
{
    code.insert(code.end(), kLoopEmpty, kLoopEmpty + 3);
    const long short_disp = -static_cast<long>(body_bytes) - 5;
    if (short_disp >= -128) {
        code.push_back(0x75);
        code.push_back(static_cast<uint8_t>(short_disp & 0xFF));
        return;
    }
    const uint32_t disp = static_cast<uint32_t>(-static_cast<long>(body_bytes) - 9);
    code.push_back(0x0F);
    code.push_back(0x85);
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(disp >> (8 * i)));
}
#else
// subs x1, x1, #1; b.ne .-4 (the empty body), and ret, little-endian.
const uint8_t kLoopEmpty[] = {0x21, 0x04, 0x00, 0xF1, 0xE1, 0xFF, 0xFF, 0x54};
const uint8_t kRet[] = {0xC0, 0x03, 0x5F, 0xD6};

void put_loop(IssueCode &code, size_t body_bytes)
{
    code.insert(code.end(), kLoopEmpty, kLoopEmpty + 4);
    // b.ne back over the body and the subs, in words.
    const long delta = -static_cast<long>(body_bytes / 4) - 1;
    const uint32_t word = 0x54000001u | ((static_cast<uint32_t>(delta) & 0x7FFFFu) << 5);
    for (int i = 0; i < 4; ++i) code.push_back(static_cast<uint8_t>(word >> (8 * i)));
}
#endif

bool matches(const uint8_t *code, const uint8_t *pattern, size_t n)
{
    return std::memcmp(code, pattern, n) == 0;
}

} // namespace

std::vector<IssueCode> issue_jit_decode(const unsigned char *records)
{
    std::vector<IssueCode> out(32);
    if (records == nullptr) return out;
    for (int i = 0; i < 32; ++i) {
        const size_t n = records[0];
        out[i].assign(records + 4, records + 4 + n);
        records += 4 + n;
    }
    return out;
}

std::vector<std::pair<int, int>> issue_jit_partition(const IssueJitLayout &layout,
    const std::vector<int> &banks, const std::vector<int> &counts)
{
    const size_t k = banks.size();
    std::vector<std::pair<int, int>> slots(k);
    for (size_t i = 0; i < k; ++i) {
        switch (banks[i]) {
        case ISSUE_BANK_VEC: slots[i] = std::make_pair(layout.vec_base, layout.vec_chains); break;
        case ISSUE_BANK_GPR: slots[i] = std::make_pair(0, layout.gpr_chains); break;
        case ISSUE_BANK_ZA64: slots[i] = std::make_pair(0, layout.za64_chains); break;
        default: slots[i] = std::make_pair(0, layout.za_chains); break;
        }
    }
    std::vector<size_t> vec, za;
    for (size_t i = 0; i < k; ++i) {
        if (banks[i] == ISSUE_BANK_VEC) vec.push_back(i);
        if (banks[i] == ISSUE_BANK_ZA) za.push_back(i);
    }
    if (vec.size() == 3) {
        for (size_t j = 0; j < 3; ++j)
            slots[vec[j]] = std::make_pair(layout.triple_base[j], layout.triple_chains[j]);
    } else if (vec.size() == 2) {
        const size_t a = vec[0], b = vec[1];
        const size_t major = counts[a] >= counts[b] ? a : b;
        slots[major] = std::make_pair(layout.major_base, layout.major_chains);
        slots[major == a ? b : a] = std::make_pair(layout.minor_base, layout.minor_chains);
    }
    if (za.size() == 2) {
        slots[za[0]] = std::make_pair(0, layout.za_chains / 2);
        slots[za[1]] = std::make_pair(layout.za_chains / 2, layout.za_chains / 2);
    }
    return slots;
}

IssueCode issue_jit_body(const std::vector<const std::vector<IssueCode> *> &encodings,
    const std::vector<std::pair<int, int>> &slots, const std::vector<int> &counts,
    bool blocked)
{
    const size_t k = counts.size();
    int n = 0;
    for (int c : counts) n += c;
    IssueCode body;
    if (n <= 0) return body;
    std::vector<int> ctr(k, 0);
    auto step = [&](size_t i) {
        const IssueCode &ins = (*encodings[i])[slots[i].first + ctr[i]];
        body.insert(body.end(), ins.begin(), ins.end());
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

bool issue_jit_split_template(const uint8_t *code, size_t max_bytes,
    IssueCode *entry, IssueCode *exit_code)
{
    if (code == nullptr) return false;
    const size_t loop = sizeof(kLoopEmpty), ret = sizeof(kRet);
    for (size_t i = 0; i + loop <= max_bytes; i += ret) {
        if (!matches(code + i, kLoopEmpty, loop)) continue;
        entry->assign(code, code + i);
        for (size_t j = i + loop; j + ret <= max_bytes; j += ret)
            if (matches(code + j, kRet, ret)) {
                exit_code->assign(code + i + loop, code + j + ret);
                return true;
            }
        return false;
    }
    return false;
}

IssueCode issue_jit_kernel(const IssueCode &entry, const IssueCode &body,
    const IssueCode &exit_code)
{
    IssueCode code(entry);
    code.insert(code.end(), body.begin(), body.end());
    put_loop(code, body.size());
    code.insert(code.end(), exit_code.begin(), exit_code.end());
    return code;
}

bool issue_jit_supported()
{
#if defined(__aarch64__) || defined(_M_ARM64) || defined(__x86_64__) || defined(_M_X64)
    return true;
#else
    return false;
#endif
}

IssueKernelFn IssueJitArena::install(const IssueCode &code)
{
    if (!issue_jit_supported() || code.empty()) return nullptr;
    const size_t bytes = code.size();
#if defined(_WIN32)
    void *p = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (p == nullptr) return nullptr;
    std::memcpy(p, code.data(), bytes);
    DWORD old = 0;
    if (!VirtualProtect(p, bytes, PAGE_EXECUTE_READ, &old)) {
        VirtualFree(p, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), p, bytes);
#elif defined(__APPLE__) && defined(__aarch64__)
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
        MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    pthread_jit_write_protect_np(0);
    std::memcpy(p, code.data(), bytes);
    pthread_jit_write_protect_np(1);
    sys_icache_invalidate(p, bytes);
#else
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    std::memcpy(p, code.data(), bytes);
    if (mprotect(p, bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(p, bytes);
        return nullptr;
    }
    __builtin___clear_cache(static_cast<char *>(p), static_cast<char *>(p) + bytes);
#endif
    blocks_.push_back(std::make_pair(p, bytes));
    IssueKernelFn fn;
    std::memcpy(&fn, &p, sizeof(fn));
    return fn;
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
