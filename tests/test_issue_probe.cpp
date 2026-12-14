// Unit tests for the issue-probe analysis: the sharing verdict, the two
// steps of a mix (the box search of the ceiling and the map of the patterns
// near it), coexistence, and the run-time assembly of mixed kernels.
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

void test_margin_and_grid_start()
{
    check(std::fabs(issue_near_margin(5.0, 0.5, 0.1) - 0.5) < 1e-12, "0.5 at W = 5");
    check(std::fabs(issue_near_margin(0.44, 0.5, 0.1) - 0.044) < 1e-12,
        "10% of a slow ceiling, never negative");
    check(issue_near_margin(0.0, 0.5, 0.1) == 0.0, "zero at no ceiling");
    // An M4 Pro peak pattern 8:3:3 is outside the grid a + b + c <= 6.
    std::vector<std::vector<int>> grid;
    for (int a = 1; a <= 6; ++a)
        for (int b = 1; a + b <= 6; ++b)
            for (int c = 1; a + b + c <= 6; ++c)
                if (issue_reduce_counts({a, b, c}) == std::vector<int>({a, b, c}))
                    grid.push_back({a, b, c});
    check(issue_nearest_pattern(grid, {8, 3, 3}) == std::vector<int>({3, 1, 1}),
        "the grid start nearest to 8:3:3 is 3:1:1");
    check(issue_nearest_pattern({}, {8, 3, 3}) == std::vector<int>({8, 3, 3}),
        "no grid: the target itself");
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

// Coexistence, from measurements of the pilot runs: s at the balanced
// pattern, and whether one fixed sharing explains a second pattern.
void test_coexistence()
{
    check(issue_balanced_pattern(2.0, 3.0, 64) == std::vector<int>({2, 3}), "2:3 for 2 and 3");
    check(issue_balanced_pattern(0.0624, 1.999, 64) == std::vector<int>({1, 32}),
        "an AMX product against 32 zmm FMAs");
    check(issue_balanced_pattern(1.0, 2.0, 64) == std::vector<int>({1, 2}), "1:2");
    check(issue_balanced_pattern(2.0, 2.93, 64) == std::vector<int>({2, 3}),
        "2 against 2.93 stays 2:3, not 15:22");
    // Zen 4: 256-bit FMA (2) + FADD (2), 1:1 in one cycle: separate.
    const IssuePoint sep = {1, 1, 0.5};
    check(std::fabs(issue_sharing_degree(2.0, 2.0, sep)) < 1e-12, "s = 0 for separate pipes");
    // SVE + NEON fmla on one pair of pipes: 1:1 at 2 IPC, 2:1 at 2 IPC.
    const IssuePoint same = {1, 1, 1.0}, same_off = {2, 1, 1.5};
    check(std::fabs(issue_sharing_degree(2.0, 2.0, same) - 1.0) < 1e-12, "s = 1 for one pipe pair");
    check(issue_occupancy_fits(2.0, 2.0, {same, same_off}, 0.02), "one shared resource fits");
    // Zen 4 legacy mulps with dirty upper state (1 IPC) + ymm FMA (2): 1:2 in
    // 2 cycles, 1:1 in 1.5: mulps takes two FMA slots, a fixed sharing.
    check(issue_occupancy_fits(1.0, 2.0, {{1, 2, 2.0}, {1, 1, 1.5}}, 0.02),
        "a double-cost class is still linear");
    // Zen 4 shuffle (3) + FMA (2): 2:3 at 30.88 / 24, 4:3 at the FMA bound.
    check(issue_occupancy_fits(2.0, 3.0, {{48, 72, 30.88}, {69, 51, 34.66}}, 0.02),
        "partial sharing fits");
    // Granite Rapids AMX (1/16) + zmm FMA (2): 1:32 in 32.02 cycles (s = 1),
    // 2:32 in 32.09, at the AMX bound: no occupancy explains both.
    const IssuePoint amx = {1, 32, 32.02}, amx_off = {2, 32, 32.09};
    check(std::fabs(issue_sharing_degree(0.0624, 1.999, amx) - 1.0) < 0.01, "AMX reads s = 1");
    check(!issue_occupancy_fits(0.0624, 1.999, {amx, amx_off}, 0.02),
        "AMX closing an FMA port is nonlinear");
    // Kunpeng 920F FP64 fmopa (1) + fmla (2): 1:2 in 2 cycles, 1:1 in 1.063.
    check(!issue_occupancy_fits(1.0, 2.0, {{1, 2, 2.0}, {1, 1, 1.063}}, 0.02),
        "FMOPA holding a vector pipe is nonlinear");
    check(issue_occupancy_fits(2.0, 2.0, {sep, {2, 1, 1.0}}, 0.02), "separate pipes fit");
    // At the probe's tolerance of 10%: Granite Rapids ymm FMA (2) + load (3),
    // 2:3 in 1.163 cycles and 4:3 in 2.37 (FMA at its own peak, eight chains),
    // fits; the AMX and FMOPA cases stay nonlinear.
    check(issue_occupancy_fits(2.0, 3.0, {{2, 3, 1.163}, {4, 3, 2.37}}, 0.1),
        "a class at its own peak losing 15% is not read as nonlinear");
    check(!issue_occupancy_fits(0.0624, 1.999, {amx, amx_off}, 0.1), "AMX at 10%");
    check(!issue_occupancy_fits(1.0, 2.0, {{1, 2, 2.0}, {1, 1, 1.063}}, 0.1), "FMOPA at 10%");
    check(issue_balanced_pattern(0.0624, 1.999, 8) == std::vector<int>({1, 8}),
        "a ratio beyond the capacity is cut to it");
}

// Run-time assembly, the parts that need no kernels: register partition,
// pattern order, blocks, loop control.
void test_jit_layout()
{
    const int VEC = 1, GPR = 0, ZA = 2, ZA64 = 3;
    const IssueJitLayout arm = {8, 16, 16, 4, 8, 8, 16, 24, 8, {8, 16, 24}, {8, 8, 8}};
    const IssueJitLayout x86 = {0, 16, 8, 4, 8, 8, 8, 0, 8, {0, 8, 12}, {8, 4, 4}};
    auto slots = issue_jit_partition(arm, {VEC, VEC}, {2, 3});
    check(slots[1] == std::make_pair(8, 16) && slots[0] == std::make_pair(24, 8),
        "pair: the class with more instructions takes v8-v23");
    slots = issue_jit_partition(arm, {VEC, VEC}, {3, 3});
    check(slots[0] == std::make_pair(8, 16), "a tie goes to the first class");
    slots = issue_jit_partition(arm, {GPR, VEC, VEC}, {2, 1, 1});
    check(slots[0] == std::make_pair(0, 16) && slots[1] == std::make_pair(8, 16) &&
            slots[2] == std::make_pair(24, 8),
        "triple with two vector classes splits them");
    slots = issue_jit_partition(arm, {VEC, VEC, VEC}, {1, 1, 1});
    check(slots[2] == std::make_pair(24, 8), "three vector classes take 8 each");
    slots = issue_jit_partition(arm, {ZA64, VEC}, {1, 1});
    check(slots[0] == std::make_pair(0, 8) && slots[1] == std::make_pair(8, 16),
        "ZA64 and one vector class keep their defaults");
    slots = issue_jit_partition(x86, {VEC, VEC}, {1, 1});
    check(slots[0] == std::make_pair(8, 8) && slots[1] == std::make_pair(0, 8),
        "x86 pair: 8-15 and 0-7");
    slots = issue_jit_partition(x86, {ZA, ZA}, {1, 1});
    check(slots[0] == std::make_pair(0, 2) && slots[1] == std::make_pair(2, 2),
        "two tile classes take two tiles each");
    slots = issue_jit_partition(x86, {ZA, VEC}, {1, 32});
    check(slots[0] == std::make_pair(0, 4) && slots[1] == std::make_pair(0, 16),
        "AMX and a vector class keep their defaults");

    // Records "n 0 0 0 bytes": class A two bytes 0xA0 i, class B one byte.
    std::vector<unsigned char> rec_a, rec_b;
    for (int i = 0; i < 32; ++i) {
        rec_a.insert(rec_a.end(), {2, 0, 0, 0, 0xA0, static_cast<unsigned char>(i)});
        rec_b.insert(rec_b.end(), {1, 0, 0, 0, static_cast<unsigned char>(0xB0 + (i & 15))});
    }
    const std::vector<IssueCode> enc_a = issue_jit_decode(rec_a.data());
    const std::vector<IssueCode> enc_b = issue_jit_decode(rec_b.data());
    check(enc_a[5] == IssueCode({0xA0, 5}) && enc_b[3] == IssueCode({0xB3}), "records decode");
    const std::vector<const std::vector<IssueCode> *> enc = {&enc_a, &enc_b};
    const std::vector<int> counts = {2, 1};
    const auto pair_slots = issue_jit_partition(arm, {VEC, VEC}, counts);
    const IssueCode body = issue_jit_body(enc, pair_slots, counts, false);
    check(body.size() == static_cast<size_t>(ISSUE_MIX_REPEATS(3) * 5), "body length");
    check(body[0] == 0xA0 && body[1] == 8 && body[2] == 0xB0 + (24 & 15) &&
            body[3] == 0xA0 && body[4] == 9,
        "2:1 interleaves A, B, A and each class rotates over its registers");
    const IssueCode blocks = issue_jit_body(enc, pair_slots, counts, true);
    check(blocks.size() == body.size() && blocks[14] == 0xA0 && blocks[15] == 15 &&
            blocks[16] == 0xB0 + (24 & 15),
        "blocks of eight A then four B");

#if defined(__x86_64__) || defined(_M_X64)
    const IssueCode tpl = {0x55, 0x48, 0xFF, 0xCE, 0x75, 0xFB, 0x5D, 0xC3};
    IssueCode entry, exit_code;
    check(issue_jit_split_template(tpl.data(), tpl.size(), &entry, &exit_code) &&
            entry == IssueCode({0x55}) && exit_code == IssueCode({0x5D, 0xC3}),
        "template split at dec/jne");
    const IssueCode kernel = issue_jit_kernel(entry, IssueCode(4, 0x90), exit_code);
    check(kernel[5] == 0x48 && kernel[8] == 0x75 && kernel[9] == 0xF7,
        "jne rel8 back over the body and the dec");
    const IssueCode far = issue_jit_kernel(entry, IssueCode(300, 0x90), exit_code);
    check(far[304] == 0x0F && far[305] == 0x85 && far[306] == 0xCB && far[309] == 0xFF,
        "jne rel32 for a long body");
#else
    const IssueCode tpl = {0x11, 0x11, 0x11, 0x11, 0x21, 0x04, 0x00, 0xF1,
        0xE1, 0xFF, 0xFF, 0x54, 0x22, 0x22, 0x22, 0x22, 0xC0, 0x03, 0x5F, 0xD6};
    IssueCode entry, exit_code;
    check(issue_jit_split_template(tpl.data(), tpl.size(), &entry, &exit_code) &&
            entry.size() == 4 && exit_code.size() == 8,
        "template split at the loop");
    const IssueCode kernel = issue_jit_kernel(entry, IssueCode(8, 0x1F), exit_code);
    check(kernel[16] == 0xA1 && kernel[17] == 0xFF && kernel[19] == 0x54,
        "b.ne back over the body and the subs");
#endif
}

// Where the build can assemble at run time, a loop of NOPs runs.
void test_jit_runs()
{
    if (!issue_jit_supported()) return;
    IssueJitArena arena;
#if defined(__x86_64__) || defined(_M_X64)
    const IssueCode fn_code = issue_jit_kernel({}, IssueCode(64, 0x90), {0xC3});
#else
    IssueCode nops;
    for (int i = 0; i < 64; ++i) nops.insert(nops.end(), {0x1F, 0x20, 0x03, 0xD5});
    const IssueCode fn_code = issue_jit_kernel({}, nops, {0xC0, 0x03, 0x5F, 0xD6});
#endif
    const IssueKernelFn fn = arena.install(fn_code);
    check(fn != nullptr, "executable memory");
    if (fn != nullptr) fn(nullptr, 1000);
}

} // namespace

int main()
{
    test_verdicts();
    test_box_and_start();
    test_margin_and_grid_start();
    test_feasibility();
    test_pair_replays_a_neoverse_v2();
    test_triple_against_brute_force();
    test_coexistence();
    test_jit_layout();
    test_jit_runs();
    if (failures == 0) std::printf("issue probe analysis: all tests passed\n");
    return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
