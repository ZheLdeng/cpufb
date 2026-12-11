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
//
// For a pair (A, B) the probe measures the total IPC T(x) of a stream whose
// fraction of class-A instructions is x, on the Farey grid of small-integer
// ratios.  T is unimodal in x on every core measured: to the left of its
// maximum the stream is B-bound, to the right A-bound.  The maximum is found
// with a golden-section (Fibonacci) search, which needs O(log n) kernel runs
// instead of the whole grid, and the near-optimal interval is the set of
// ratios whose IPC is within epsilon of the maximum, found by bisection on
// either side.  The maximum T* against the pure peaks P_A and P_B tells how
// the classes share the core: T* ~ max(P_A, P_B) means one shared set of
// issue ports, T* ~ P_A + P_B means independent ones, and anything between is
// a shared budget of P_A + P_B - T* instructions per cycle.
//
// Where the mixed kernels can be assembled at run time (ARM64, see
// issue_jit.hpp), a mix of two or three classes is measured in two steps over
// integer patterns c, c_i instructions of class i per pattern, of any size:
//
// First step, the ceiling W.  From the pattern c_i = round(P_i) that joins
// every class at its own peak, move one instruction at a time (c_i +/- 1) to
// the fastest neighbour while it gains more than the noise tolerance, inside
// the box 1 <= c_i <= ceil(P_i): a class cannot issue more than its peak per
// cycle.  W is the highest total IPC run.
//
// Second step, the map.  A pattern with shares x_i = c_i / sum(c) reaches a
// total t only if x_i * t <= P_i for every class.  Every pattern of the box
// that passes this at t = W - 0.5 is run (patterns run before are reused) and
// reported in two bands: within the noise tolerance of W, and within 0.5 IPC
// of it.  The test is necessary, not sufficient; the bands come from
// measurements only, a pattern above W raises W, and no unimodality is
// assumed.  Without run-time assembly the same steps use the patterns of the
// assembled grid only.

namespace cpufb {

typedef void (CPUFB_SYSV_ABI *IssueKernelFn)(void *l1_buffer, int64_t loops);

struct IssueClass
{
    const char *name;        // token used in symbols and mix definitions
    const char *instruction; // display form of the instruction
    const char *unit;        // "ALU", "FSU", "LSU", "SME"
    int bank;                // ISSUE_BANK_*
    int mode;                // ISSUE_MODE_*
    const char *feature;     // runtime feature token, "" when always present
    IssueKernelFn pure_half; // rotating over half of the class's registers
    IssueKernelFn pure_full; // rotating over all of them
    int attr;                // architecture attribute (ARM64: SVE set-up)
};

// What run-time assembly needs from the architecture: for every class, in
// the order of IssueProbeInput::classes, one encoded instruction for each
// chain index 0..31 of its bank (as the assembler emits it into the
// kernels), and kernels with an empty body whose entry and exit wrap a
// run-time body.  nullptr where the architecture has none.
struct IssueJitSpec
{
    const uint32_t *const *encodings;
    IssueKernelFn tpl_normal;     // normal mode, no SVE set-up
    IssueKernelFn tpl_normal_sve; // normal mode with predicates and zeroed Z
    IssueKernelFn tpl_streaming;  // streaming mode
};

struct IssueMixKernel
{
    int counts[3];            // instructions of each class in one pattern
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

struct IssueSearchResult
{
    size_t best;    // the evaluated candidate with the largest value
    double value;   // that value: the largest observed, not a proven optimum
    size_t low;     // first candidate with value >= (1 - epsilon) * value
    size_t high;    // last such candidate
    int evaluations;
};

// Maximum of a unimodal function over candidates 0 .. count-1, ordered along
// the mixing fraction.  evaluate(i) is called at most once per candidate;
// two values within `tolerance` of each other count as equal, which keeps
// measurement noise from steering the search.  The interval [low, high]
// is read against the largest value observed over every candidate that was
// run, the interval bisections included: if a bisection sample exceeds the
// bracket's maximum, the maximum moves and the interval is redone.  With a
// function that is not unimodal the result is still the best of what was
// sampled, not a guarantee about the candidates never run.
IssueSearchResult search_unimodal_maximum(size_t count,
    const std::function<double(size_t)> &evaluate, double tolerance,
    double epsilon);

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

// Candidates whose instruction shares are nearest (L1 distance) to the
// peak-proportional mix, best first.
std::vector<size_t> nearest_proportional_mixes(
    const std::vector<std::vector<int>> &counts,
    const std::vector<double> &peaks, size_t take);

// Counts divided by their greatest common divisor: 2:2 and 1:1 are one
// pattern.
std::vector<int> issue_reduce_counts(const std::vector<int> &counts);

// The search box and start from the peaks: box[i] = ceil(P_i (1 - noise)),
// at least 1 and cut to `capacity` (*truncated set when cut); the start is
// c_i = round(P_i) inside the box.
std::vector<int> issue_peak_pattern(const std::vector<double> &peaks,
    int capacity, double noise, std::vector<int> *box, bool *truncated);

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

// Fraction of class A in a pattern of a A's and b B's.
inline double issue_mix_fraction(int a, int b)
{
    return static_cast<double>(a) / (a + b);
}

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
// appends its rows to `table`: one row per available class, one per mix, and
// a final row naming the cycle source.  The table has five columns: Item,
// Classes, IPC, Frontier, Verdict.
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
