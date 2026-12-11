// Unit tests for the issue-probe analysis: the sharing verdict, the two
// steps of a mix (the box search of the ceiling and the map of the patterns
// near it), and the run-time assembly of mixed kernels.
// No hardware is involved; the "measurements" are synthetic curves built from
// the resource model the probe assumes.

#include "issue/issue_jit.hpp"
#include "issue/issue_layout.h"
#include "issue/issue_probe.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <vector>

using namespace cpufb;

namespace {

int failures = 0;

void check(bool condition, const std::string &what)
{
    if (condition) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
}

void test_verdicts()
{
    check(classify_joint_ceiling(4.0, 4.0, 4.05).sharing == ISSUE_SHARED,
        "SVE+NEON on one set of pipes is shared");
    check(classify_joint_ceiling(4.0, 3.0, 6.9).sharing == ISSUE_INDEPENDENT,
        "FSU+ALU adding up is independent");
    const IssueVerdict partial = classify_joint_ceiling(4.0, 3.0, 5.0);
    check(partial.sharing == ISSUE_PARTIAL, "F+L at 5 of 7 is partial");
    check(std::fabs(partial.shared_budget - 2.0) < 1e-9,
        "shared budget is P_A + P_B - T*");
    check(!describe_issue_verdict(partial).empty(), "verdict has text");
}

void test_box_and_start()
{
    std::vector<int> box;
    bool cut = false;
    std::vector<int> start = issue_peak_pattern({4.0, 3.0}, 16, 0.01, &box, &cut);
    check(start == std::vector<int>({4, 3}) && box == std::vector<int>({4, 3}) && !cut,
        "peaks 4 and 3: start 4:3 in a 4x3 box");
    start = issue_peak_pattern({4.30, 3.999, 3.03}, 16, 0.01, &box, &cut);
    check(box == std::vector<int>({5, 4, 3}) && start == std::vector<int>({4, 4, 3}),
        "box rounds up past the noise only");
    issue_peak_pattern({20.0, 1.0}, 16, 0.01, &box, &cut);
    check(cut && box[0] == 16, "a peak above the capacity is cut and reported");
    check(issue_reduce_counts({4, 2}) == std::vector<int>({2, 1}), "4:2 is 2:1");
    check(issue_box_patterns({4, 3}).size() == 9, "the 4x3 box holds nine patterns");
    check(issue_box_patterns({2, 2, 2}).size() == 7, "the 2x2x2 box holds seven");
}

void test_feasibility()
{
    check(issue_mix_feasible({0.4, 0.6}, {4.0, 3.0}, 5.0, 0.01), "2:3 can reach 5");
    check(!issue_mix_feasible({0.2, 0.8}, {4.0, 3.0}, 5.0, 0.01), "1:4 cannot");
}

// SVE fmla:ld1w on an AWS Graviton 4 core, medians of ten runs: the example
// of the paper, from start to bands.
void test_pair_replays_a_neoverse_v2()
{
    const std::map<std::vector<int>, double> ipc = {{{1, 1}, 4.9245},
        {{1, 2}, 4.5001}, {{1, 3}, 4.0001}, {{2, 1}, 4.9747}, {{2, 3}, 5.0002},
        {{3, 1}, 4.9979}, {{3, 2}, 5.0000}, {{4, 1}, 4.9992}, {{4, 3}, 4.9897}};
    const std::vector<double> peaks = {4.0, 3.0};
    std::vector<int> box;
    const std::vector<int> start = issue_peak_pattern(peaks, 16, 0.01, &box, nullptr);
    std::map<std::vector<int>, double> run;
    auto measured = [&](const std::vector<int> &c) {
        check(!run.count(c), "pattern run twice");
        return run[c] = ipc.at(c);
    };
    const IssueBoxResult first = search_box_maximum(start, box, measured, 0.01);
    check(first.best == std::vector<int>({4, 3}) && first.evaluations == 3,
        "step one stays at 4:3 after three patterns");
    const std::vector<std::vector<int>> patterns = issue_box_patterns(box);
    std::vector<std::vector<double>> shares;
    std::vector<double> values;
    for (const std::vector<int> &c : patterns) {
        shares.push_back({c[0] / double(c[0] + c[1]), c[1] / double(c[0] + c[1])});
        values.push_back(run.count(c) ? run[c] : -1.0);
    }
    const IssueBands bands = map_mix_ratios(shares, peaks, values,
        [&](size_t i) { return measured(patterns[i]); }, first.value, 0.01, 0.5, 0.01);
    check(std::fabs(bands.ceiling - 5.0002) < 1e-12 &&
            patterns[bands.best] == std::vector<int>({2, 3}),
        "step two raises the ceiling to 2:3 at 5.00");
    check(run.size() == 8 && !run.count({1, 3}), "eight of nine run, 1:3 screened out");
    std::vector<std::vector<int>> at;
    for (size_t i : bands.at_ceiling) at.push_back(patterns[i]);
    std::sort(at.begin(), at.end());
    check(at == std::vector<std::vector<int>>({{2, 1}, {2, 3}, {3, 1}, {3, 2},
                    {4, 1}, {4, 3}}),
        "six patterns within 1% of the ceiling");
    check(bands.near.size() == 7, "1:1 within 0.5, 1:2 just outside");
}

// Three classes: every class at most its peak, the stream at most `width`,
// and patterns longer than four instructions 1 IPC slower.  The climb from
// the peak pattern ends on the long patterns; step two finds the short ones.
void test_triple_against_brute_force()
{
    const std::vector<double> peaks = {4.3, 4.0, 3.0};
    auto model = [&](const std::vector<int> &c) {
        int n = 0;
        for (int v : c) n += v;
        double t = 7.4;
        for (size_t i = 0; i < c.size(); ++i) t = std::min(t, peaks[i] * n / c[i]);
        return n > 4 ? t - 1.0 : t;
    };
    std::vector<int> box;
    const std::vector<int> start = issue_peak_pattern(peaks, 16, 0.01, &box, nullptr);
    const IssueBoxResult first = search_box_maximum(start, box, model, 0.01);
    const std::vector<std::vector<int>> patterns = issue_box_patterns(box);
    std::vector<std::vector<double>> shares;
    std::vector<double> values;
    for (const std::vector<int> &c : patterns) {
        const double n = c[0] + c[1] + c[2];
        shares.push_back({c[0] / n, c[1] / n, c[2] / n});
        values.push_back(-1.0);
    }
    const IssueBands bands = map_mix_ratios(shares, peaks, values,
        [&](size_t i) { return model(patterns[i]); }, first.value, 0.01, 0.5, 0.01);
    double best = 0.0;
    for (const std::vector<int> &c : patterns) best = std::max(best, model(c));
    check(first.value < best, "the climb alone stops below the ceiling");
    check(std::fabs(bands.ceiling - best) < 1e-12, "step two finds the ceiling");
    std::vector<size_t> at;
    for (size_t i = 0; i < patterns.size(); ++i)
        if (model(patterns[i]) >= 0.99 * best) at.push_back(i);
    check(bands.at_ceiling == at, "every pattern at the ceiling reported");
}

// Run-time assembly, the parts that need no kernels: register partition,
// pattern order, blocks, loop control.
void test_jit_layout()
{
    const int VEC = 1, GPR = 0, ZA64 = 3;
    auto slots = issue_jit_partition({VEC, VEC}, {2, 3});
    check(slots[1] == std::make_pair(8, 16) && slots[0] == std::make_pair(24, 8),
        "pair: the class with more instructions takes v8-v23");
    slots = issue_jit_partition({VEC, VEC}, {3, 3});
    check(slots[0] == std::make_pair(8, 16), "a tie goes to the first class");
    slots = issue_jit_partition({GPR, VEC, VEC}, {2, 1, 1});
    check(slots[0] == std::make_pair(0, 16) && slots[1] == std::make_pair(8, 16) &&
            slots[2] == std::make_pair(24, 8),
        "triple with two vector classes splits them");
    slots = issue_jit_partition({VEC, VEC, VEC}, {1, 1, 1});
    check(slots[2] == std::make_pair(24, 8), "three vector classes take 8 each");
    slots = issue_jit_partition({ZA64, VEC}, {1, 1});
    check(slots[0] == std::make_pair(0, 8) && slots[1] == std::make_pair(8, 16),
        "ZA64 and one vector class keep their defaults");

    // Encodings that name class and index: 0xC0II.
    std::vector<uint32_t> enc_a(32), enc_b(32);
    for (int i = 0; i < 32; ++i) {
        enc_a[i] = 0xA000u | i;
        enc_b[i] = 0xB000u | i;
    }
    const std::vector<const uint32_t *> enc = {enc_a.data(), enc_b.data()};
    const std::vector<int> counts = {2, 1};
    const auto pair_slots = issue_jit_partition({VEC, VEC}, counts);
    const std::vector<uint32_t> body = issue_jit_body(enc, pair_slots, counts, false);
    check(body.size() == static_cast<size_t>(ISSUE_MIX_REPEATS(3) * 3), "body length");
    check(body[0] == 0xA008u && body[1] == 0xB018u && body[2] == 0xA009u &&
            body[3] == 0xA00Au,
        "2:1 interleaves A, B, A and each class rotates over its registers");
    int a = 0;
    for (uint32_t w : body) a += (w >> 12) == 0xA ? 1 : 0;
    check(a == 2 * ISSUE_MIX_REPEATS(3), "two A per pattern");
    const std::vector<uint32_t> blocks = issue_jit_body(enc, pair_slots, counts, true);
    check(blocks.size() == body.size() && blocks[7] == 0xA00Fu && blocks[8] == 0xB018u,
        "blocks of eight A then four B");

    const std::vector<uint32_t> tpl = {0x11111111u, 0xF1000421u, 0x54FFFFE1u,
        0x22222222u, 0xD65F03C0u};
    std::vector<uint32_t> entry, exit_words;
    check(issue_jit_split_template(tpl.data(), tpl.size(), &entry, &exit_words) &&
            entry.size() == 1 && exit_words.size() == 2,
        "template split at the loop");
    const std::vector<uint32_t> kernel =
        issue_jit_kernel(entry, {0xD503201Fu, 0xD503201Fu}, exit_words);
    check(kernel[4] == 0x54FFFFA1u, "b.ne back over the body and the subs");
    std::vector<uint32_t> read;
    check(issue_jit_read_kernel(kernel.data(), kernel.size(), &read) && read == kernel,
        "an assembled kernel is read up to its ret");
}

// Where the build can assemble at run time, a loop of NOPs runs.
void test_jit_runs()
{
    if (!issue_jit_supported()) return;
    IssueJitArena arena;
    const std::vector<uint32_t> nops(64, 0xD503201Fu);
    const IssueKernelFn fn = arena.install(issue_jit_kernel({}, nops, {0xD65F03C0u}));
    check(fn != nullptr, "executable memory");
    if (fn != nullptr) fn(nullptr, 1000);
}

} // namespace

int main()
{
    test_verdicts();
    test_box_and_start();
    test_feasibility();
    test_pair_replays_a_neoverse_v2();
    test_triple_against_brute_force();
    test_jit_layout();
    test_jit_runs();
    if (failures == 0) std::printf("issue probe analysis: all tests passed\n");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
