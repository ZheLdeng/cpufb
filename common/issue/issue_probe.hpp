#ifndef CPUFB_ISSUE_PROBE_HPP
#define CPUFB_ISSUE_PROBE_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "sys/calling_convention.hpp"
#include "table.hpp"

// Issue-rate probe: how many instructions of one class a core sustains per
// cycle, and how two or three classes share the core when mixed.
//
// The kernels are generated at build time from <arch>/kernel/issue_classes.def
// (see issue_layout.h for the grid).  Every kernel is a straight-line stream
// of independent instructions: each class rotates over its own registers so
// that no instruction waits for another, and loop control is under one
// percent of the body.  Cycles are counted with the hardware counter around
// the kernel; when that is unavailable they are elapsed time times a clock.
// Where the kernels can be assembled at run time (issue_jit.hpp), a mix of
// any pattern is measured; otherwise the patterns of the assembled grid.
//
// Mix ratios.  A mix of two or three classes is measured in two steps over
// integer patterns c, c_i instructions of class i per pattern.
//
// First step, the ceiling W.  From the pattern c_i = round(P_i) that joins
// every class at its own peak P_i, move one instruction at a time (c_i +/- 1)
// to the fastest neighbour while it gains more than the noise tolerance,
// inside the box 1 <= c_i <= ceil(P_i): a class cannot issue more than its
// peak per cycle.  W is the highest total IPC run.
//
// Second step, the map.  A pattern with shares x_i = c_i / sum(c) reaches a
// total t only if x_i * t <= P_i for every class.  Every pattern of the box
// that passes this at t = W - 0.5 is run (patterns run before are reused) and
// reported in two bands: within the noise tolerance of W, and within 0.5 IPC
// of it (10% of W when that is smaller).  The test is necessary, not
// sufficient; the bands come from measurements only, and a pattern above W
// raises W.
//
// Coexistence.  For a pair (A, B), a stream of n_A and n_B instructions takes
// at least C_ind = max(n_A / P_A, n_B / P_B) cycles when the classes use
// separate resources and C_sh = n_A / P_A + n_B / P_B when they use the same
// one; the sharing degree of a measured C is s = (C - C_ind) / (C_sh - C_ind),
// 0 for separate resources and 1 for the same one.  It is measured at the
// balanced pattern n_A : n_B = P_A : P_B, where both bounds are furthest
// apart (C_sh = 2 C_ind), interleaved and in blocks.  A second pattern with
// twice the share of one class checks the reading: a fixed sharing means
// C = max(n_A / P_A, n_B / P_B, a_A n_A + a_B n_B) at both patterns for some
// occupancy 0 <= a_i <= 1 / P_i of the shared resource; when no such a_i
// fits, or s > 1, the classes interact in a way a fixed sharing does not
// explain (one stalls or switches off a resource of the other).

namespace cpufb {

typedef void (CPUFB_SYSV_ABI *IssueKernelFn)(void *l1_buffer, int64_t loops);

struct IssueClass
{
    const char *name;        // token used in symbols and mix definitions
    const char *instruction; // display form of the instruction
    const char *unit;        // "ALU", "FSU", "LSU", "SME", "AMX"
    int bank;                // ISSUE_BANK_*
    int mode;                // ISSUE_MODE_*
    const char *feature;     // runtime feature token, "" when always present
    IssueKernelFn pure_half; // rotating over half of the class's registers
    IssueKernelFn pure_full; // rotating over all of them
    int attr;                // kernel set-up (ARM64: SVE; x86-64: register width, AMX)
};

// Register partition of the architecture's _ISSUE_.S, for run-time assembly:
// chain base and count of a class alone in its bank, of two and of three
// vector classes.  Two tile classes take half of the tiles each.
struct IssueJitLayout
{
    int vec_base, vec_chains;
    int gpr_chains, za_chains, za64_chains;
    int major_base, major_chains, minor_base, minor_chains;
    int triple_base[3], triple_chains[3];
};

// What run-time assembly needs from the architecture: for every class, in
// the order of IssueProbeInput::classes, its 32 instructions (one per chain
// index, as the assembler emits them into the kernels, each a four-byte
// header whose first byte is the length, then the bytes; length 0 where the
// bank has no register); kernels with an
// empty body whose entry and exit wrap a run-time body, per mode and kernel
// attribute (nullptr where the architecture has none); the partition.
struct IssueJitSpec
{
    const unsigned char *const *encodings;
    IssueKernelFn templates[2][4];
    IssueJitLayout layout;
};

struct IssueMixKernel
{
    int counts[3];             // instructions of each class in one pattern
    IssueKernelFn interleaved; // classes evenly interleaved
    IssueKernelFn blocked;     // runs of one class, nullptr for triples
};

struct IssueMix
{
    const char *label;
    const char *classes[3]; // class names, nullptr when unused
    int class_count;
    const IssueMixKernel *kernels;
    size_t kernel_count;
};

struct IssueProbeInput
{
    const IssueClass *classes;
    size_t class_count;
    const IssueMix *mixes;
    size_t mix_count;
    int pure_body; // ISSUE_PURE_BODY
    bool (*feature_available)(const char *feature);
    const IssueJitSpec *jit; // run-time assembly, nullptr when unavailable
};

// ---------------------------------------------------------------------------
// Analysis, independent of any hardware (unit-tested in tests/).
// ---------------------------------------------------------------------------

enum IssueSharing { ISSUE_SHARED, ISSUE_INDEPENDENT, ISSUE_PARTIAL };

struct IssueVerdict
{
    IssueSharing sharing;
    double shared_budget; // P_A + P_B - T*, meaningful for ISSUE_PARTIAL
};

// How two classes share the core, from their pure peaks and the maximum
// total IPC of their mixes.
IssueVerdict classify_joint_ceiling(double peak_a, double peak_b, double joint);
std::string describe_issue_verdict(const IssueVerdict &verdict);

// Counts divided by their greatest common divisor: 2:2 and 1:1 are one
// pattern.
std::vector<int> issue_reduce_counts(const std::vector<int> &counts);

// The search box and start from the peaks: box[i] = ceil(P_i (1 - noise)),
// at least 1 and cut to `capacity` (*truncated set when cut); the start is
// c_i = round(P_i) inside the box.
std::vector<int> issue_peak_pattern(const std::vector<double> &peaks,
    int capacity, double noise, std::vector<int> *box, bool *truncated);

// The band below the ceiling W: `margin` IPC, but at most `share` of W (a
// slow mix keeps a positive band), never negative.
double issue_near_margin(double ceiling, double margin, double share);

// The pattern of `patterns` whose shares are nearest (L1) to those of
// `target`; `target` itself when `patterns` is empty.
std::vector<int> issue_nearest_pattern(
    const std::vector<std::vector<int>> &patterns, const std::vector<int> &target);

// Every reduced pattern of the box (each count 1 .. box[i], gcd 1).
std::vector<std::vector<int>> issue_box_patterns(const std::vector<int> &box);

struct IssueBoxResult
{
    std::vector<int> best; // reduced counts of the pattern with the largest value
    double value;          // that value
    int evaluations;       // distinct patterns run
};

// First step: from `start`, steepest ascent over c_i +/- 1 inside the box,
// a move taken only when it gains more than `tolerance`.  evaluate()
// receives reduced counts, is called at most once per pattern, and returns a
// value <= 0 for a pattern that cannot run.  The result is the best pattern
// run, not a guarantee about the others.
IssueBoxResult search_box_maximum(const std::vector<int> &start,
    const std::vector<int> &box,
    const std::function<double(const std::vector<int> &)> &evaluate,
    double tolerance);

// Whether a pattern with these shares can reach a total IPC of `target`:
// shares[i] * target <= peaks[i] * (1 + slack) for every class.
bool issue_mix_feasible(const std::vector<double> &shares,
    const std::vector<double> &peaks, double target, double slack);

struct IssueBands
{
    double ceiling;                 // W: the largest value run
    size_t best;                    // the candidate that reached it
    std::vector<size_t> at_ceiling; // value >= (1 - noise) * W
    std::vector<size_t> near;       // value >= W - margin (at_ceiling too)
};

// Second step: values[i] < 0 marks a candidate not run.  Every such candidate
// that is feasible at `ceiling` - margin is run, and the bands are read from
// the values; a value above `ceiling` raises W, and the stricter test at the
// new W - margin only removes candidates that were run.
IssueBands map_mix_ratios(const std::vector<std::vector<double>> &shares,
    const std::vector<double> &peaks, std::vector<double> &values,
    const std::function<double(size_t)> &evaluate, double ceiling,
    double noise, double margin, double slack);

// Coexistence (see the top of this file).  One measured pattern of a pair:
// n_A and n_B instructions in `cycles` cycles.
struct IssuePoint
{
    int a, b;
    double cycles;
};

// The pattern a:b nearest to P_A : P_B with a, b <= capacity, reduced.
std::vector<int> issue_balanced_pattern(double peak_a, double peak_b, int capacity);

// s = (C - C_ind) / (C_sh - C_ind) of one pattern.
double issue_sharing_degree(double peak_a, double peak_b, const IssuePoint &p);

// Whether occupancies 0 <= a_i <= 1 / P_i of one shared resource explain
// every point within `tolerance` (relative): a point whose cycles exceed
// max(n_A / P_A, n_B / P_B) is bound by the shared resource, the others only
// bound it from above.
bool issue_occupancy_fits(double peak_a, double peak_b,
    const std::vector<IssuePoint> &points, double tolerance);

// ---------------------------------------------------------------------------
// Measurement.
// ---------------------------------------------------------------------------

struct IssueProbeOptions
{
    double sample_seconds; // target length of one timed sample
    int samples;           // samples per kernel, minimum kept
    double clock_hz;       // fallback clock when no cycle counter; 0 = none
    std::string clock_source;

    IssueProbeOptions();
};

// Runs the whole probe on `cpu` (the calling thread is pinned there) and
// appends its rows to `table`: one row per available class, per mix its
// ratio row and, for pairs, its coexistence row, and final rows naming the
// cycle source and the kernels.  The table has five columns: Item, Classes,
// IPC, Frontier, Verdict.
bool run_issue_probe(const IssueProbeInput &input, int cpu,
    const IssueProbeOptions &options, Table &table);

// The header row of that table.
void issue_probe_table_header(Table &table);

// The `multi_issue` category as every backend runs it: the frequency table's
// clock (GHz, 0 when none) and its source name are the fallback for hosts
// without a cycle counter, and loop_scale shortens the samples for smoke
// runs.
bool run_issue_probe_category(const IssueProbeInput &input, int cpu,
    double clock_ghz, const std::string &clock_source, unsigned loop_scale,
    Table &table);

} // namespace cpufb

#endif
