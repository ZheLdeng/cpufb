#include "issue/issue_probe.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <limits>
#include <map>

#ifdef __linux__
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#ifdef _WIN32
#include "sys/windows_platform.hpp"
#endif

#include "sys/common.hpp"
#include "sys/aligned_memory.hpp"
#include "issue/issue_jit.hpp"
#include "issue/issue_layout.h"

namespace cpufb {

namespace {

// Two kernel samples closer than this are the same measurement: the
// fastest-of-n minimum of an L1-resident stream repeats to well under one
// percent on every core tried, and no search step may follow a difference it
// cannot trust.
const double kNoiseTolerance = 0.01;
// A mix whose ceiling stays this share below the faster class alone is
// blocking; an SME anchor is kept by a mix while it issues within this share
// of its pure rate.
const double kNearOptimal = 0.03;
// Pure peaks: half and full chain counts must agree this closely, otherwise
// the accumulator latency, not the issue width, bounded the kernel.
const double kChainAgreement = 0.02;
// Interleaved against blocked schedule at the optimum: a larger gap says the
// core needs the classes finely interleaved to overlap them.
const double kScheduleNote = 0.03;
// Joint ceiling against the pure peaks (classify_joint_ceiling).
const double kSharedSlack = 1.05;
const double kIndependentSlack = 0.95;
// A class peak below this share of its partner's is bounded off the issue ports.
const double kMinorPeakShare = 0.2;
// Second step: the band below the ceiling W, in IPC.  Absolute rather than a
// share of W: one instruction lost every other cycle, well above the noise of
// a measurement and a loss a kernel notices.
const double kNearCeiling = 0.5;
// ... but never more than this share of W, so that a slow mix (an SME outer
// product at 0.4 IPC) keeps a positive band.
const double kNearShare = 0.1;
// Run-time assembly: the most instructions of one class per pattern, far
// above any class peak (the box is 1 .. ceil(P_i)); a longer stream than this
// is not a pattern but a kernel of its own.
const int kJitCapacity = 16;
// Coexistence: the largest count of one class in the balanced pattern, enough
// for an AMX tile product against 32 vector FMAs.
const int kCoexCapacity = 64;
// Coexistence: sharing degrees at or below kSeparate read as separate
// resources, at or above kSame as one; blocks and interleaving differing by
// more than kOrderGap make the reading order-dependent.  Occupancies must
// explain the points within kCoexFit: a class driven to its own peak in a mix
// loses some percent to scheduling (eight chains of latency four leave no
// slack), while the interactions the check is for cost a third or more.
const double kSeparate = 0.1;
// The balanced pattern may miss P_A : P_B by this much (log ratio) to stay
// short; a grid pattern further than kGridSlack from it does not measure s.
const double kRatioSlack = 0.05;
const double kGridSlack = 0.25;
const double kSame = 0.9;
const double kCoexFit = 0.1;
const double kOrderGap = 0.1;
// Assembled kernels compared byte by byte with their run-time copies before
// run-time assembly is trusted, per mix.
const size_t kJitChecks = 3;
// L1-resident buffer handed to every kernel: the widest load or store form
// touches eight vectors of up to 256 bytes of it.
const size_t kBufferBytes = 8192;

double elapsed_seconds(const timespec &start, const timespec &end)
{
    return static_cast<double>(end.tv_sec - start.tv_sec) +
        static_cast<double>(end.tv_nsec - start.tv_nsec) * 1e-9;
}

std::string format_double(double value, int precision)
{
    // No "-0.00": a value that rounds to zero prints as zero.
    if (std::fabs(value) < 0.5 * std::pow(10.0, -precision)) value = 0.0;
    char text[64];
    std::snprintf(text, sizeof(text), "%.*f", precision, value);
    return text;
}

std::string format_percent(double fraction)
{
    char text[32];
    std::snprintf(text, sizeof(text), "%.0f%%", fraction * 100.0);
    return text;
}

// Cycles per loop of one kernel on the pinned core.
class IssueTimer
{
public:
    IssueTimer(int cpu, const IssueProbeOptions &options)
        : options_(options), counted_any_(false), estimated_any_(false)
    {
#ifdef __linux__
        cpu_set_t mask;
        CPU_ZERO(&mask);
        CPU_SET(cpu, &mask);
        if (sched_setaffinity(0, sizeof(mask), &mask) != 0)
            std::fprintf(
                stderr, "Warning: issue probe could not bind to CPU %d\n", cpu);
        counter_ = new PerfEventCycle(0, false);
#elif defined(_WIN32)
        if (!windows::pin_current_thread(cpu))
            std::fprintf(
                stderr, "Warning: issue probe could not bind to CPU %d\n", cpu);
#else
        (void)cpu;
#endif
    }

    ~IssueTimer()
    {
#ifdef __linux__
        delete counter_;
#endif
    }

    IssueTimer(const IssueTimer &) = delete;
    IssueTimer &operator=(const IssueTimer &) = delete;

    bool usable() const
    {
#ifdef __linux__
        if (counter_->available()) return true;
#endif
        return options_.clock_hz > 0.0;
    }

    // Returns 0 when nothing could be measured.
    double cycles_per_loop(IssueKernelFn kernel, void *buffer)
    {
        if (kernel == nullptr) return 0.0;
        // Calibrate the loop count to the sample length, then warm up.
        int64_t loops = 256;
        timespec start, end;
        clock_gettime(CLOCK_MONOTONIC_RAW, &start);
        kernel(buffer, loops);
        clock_gettime(CLOCK_MONOTONIC_RAW, &end);
        const double probe = elapsed_seconds(start, end);
        if (probe > 0.0) {
            const double wanted = options_.sample_seconds / probe * loops;
            loops = static_cast<int64_t>(
                std::min(std::max(wanted, 256.0), 1.0e8));
        }
        kernel(buffer, loops);

        double best = 0.0;
        for (int sample = 0; sample < options_.samples; ++sample) {
            double cycles = 0.0;
#ifdef __linux__
            if (counter_->available()) {
                counter_->start();
                kernel(buffer, loops);
                counter_->stop();
                cycles = static_cast<double>(counter_->get_cycle());
                if (cycles > 0.0) counted_any_ = true;
            }
#endif
            if (cycles <= 0.0) {
                // The event was denied, or opened but counts nothing (a
                // VM without a virtual PMU): fall back to time x clock.
                if (options_.clock_hz <= 0.0) return 0.0;
                clock_gettime(CLOCK_MONOTONIC_RAW, &start);
                kernel(buffer, loops);
                clock_gettime(CLOCK_MONOTONIC_RAW, &end);
                cycles = elapsed_seconds(start, end) * options_.clock_hz;
                estimated_any_ = true;
            }
            if (cycles > 0.0 && (best == 0.0 || cycles < best)) best = cycles;
        }
        return best > 0.0 ? best / static_cast<double>(loops) : 0.0;
    }

    std::string source() const
    {
        if (counted_any_ && !estimated_any_) return "perf_event cycles";
        // An estimated clock is the one measured by the frequency probe;
        // a kernel that lowers the core clock (an AVX-512 licence, a wide
        // SME unit) then runs fewer real cycles than charged and reads low.
        const std::string caveat =
            "; kernels that lower the core clock read low";
        if (counted_any_)
            return "perf_event cycles, some kernels time x " +
                options_.clock_source + caveat;
        return "time x " + options_.clock_source + " (no cycle counter)" +
            caveat;
    }

private:
    const IssueProbeOptions &options_;
#ifdef __linux__
    PerfEventCycle *counter_;
#endif
    bool counted_any_;
    bool estimated_any_;
};

struct ClassState
{
    const IssueClass *info;
    bool available;
    double peak_half;
    double peak_full;
    double peak; // the larger of the two
};

void add_row(Table &table, const std::string &item, const std::string &classes,
    const std::string &ipc, const std::string &frontier,
    const std::string &verdict)
{
    std::vector<std::string> row(table.getCol());
    row[0] = item;
    row[1] = classes;
    row[2] = ipc;
    row[3] = frontier;
    row[4] = verdict;
    table.addOneItem(row);
}

} // namespace

// ---------------------------------------------------------------------------
// Analysis.
// ---------------------------------------------------------------------------

IssueVerdict classify_joint_ceiling(double peak_a, double peak_b, double joint)
{
    IssueVerdict verdict = {ISSUE_PARTIAL, 0.0};
    const double larger = std::max(peak_a, peak_b);
    if (joint <= larger * kSharedSlack) {
        verdict.sharing = ISSUE_SHARED;
    } else if (joint >= (peak_a + peak_b) * kIndependentSlack) {
        verdict.sharing = ISSUE_INDEPENDENT;
    } else {
        verdict.shared_budget = peak_a + peak_b - joint;
    }
    return verdict;
}

std::string describe_issue_verdict(const IssueVerdict &verdict)
{
    switch (verdict.sharing) {
    case ISSUE_SHARED: return "shared issue ports: mixing adds nothing";
    case ISSUE_INDEPENDENT: return "independent: peaks add up";
    default:
        return "partially shared: " + format_double(verdict.shared_budget, 2) +
            " IPC of the two peaks is a shared budget";
    }
}

std::vector<int> issue_reduce_counts(const std::vector<int> &counts)
{
    int g = 0;
    for (int c : counts) {
        int a = g, b = c < 0 ? -c : c;
        while (b) {
            const int r = a % b;
            a = b;
            b = r;
        }
        g = a;
    }
    std::vector<int> out(counts);
    if (g > 1)
        for (int &c : out) c /= g;
    return out;
}

std::vector<int> issue_peak_pattern(const std::vector<double> &peaks,
    int capacity, double noise, std::vector<int> *box, bool *truncated)
{
    std::vector<int> start(peaks.size(), 1);
    box->assign(peaks.size(), 1);
    if (truncated) *truncated = false;
    for (size_t i = 0; i < peaks.size(); ++i) {
        int top = static_cast<int>(std::ceil(peaks[i] * (1.0 - noise)));
        top = std::max(top, 1);
        if (top > capacity) {
            top = capacity;
            if (truncated) *truncated = true;
        }
        (*box)[i] = top;
        start[i] = std::min(std::max(static_cast<int>(std::lround(peaks[i])), 1), top);
    }
    return start;
}

std::vector<std::vector<int>> issue_box_patterns(const std::vector<int> &box)
{
    std::vector<std::vector<int>> out;
    std::vector<int> c(box.size(), 1);
    if (box.empty()) return out;
    for (;;) {
        if (issue_reduce_counts(c) == c) out.push_back(c);
        size_t i = 0;
        while (i < c.size() && c[i] == box[i]) c[i++] = 1;
        if (i == c.size()) break;
        ++c[i];
    }
    return out;
}

double issue_near_margin(double ceiling, double margin, double share)
{
    return std::max(0.0, std::min(margin, share * ceiling));
}

std::vector<int> issue_nearest_pattern(
    const std::vector<std::vector<int>> &patterns, const std::vector<int> &target)
{
    auto shares = [](const std::vector<int> &c) {
        double n = 0.0;
        for (int v : c) n += v;
        std::vector<double> x;
        for (int v : c) x.push_back(n > 0.0 ? v / n : 0.0);
        return x;
    };
    const std::vector<double> want = shares(target);
    std::vector<int> best = target;
    double best_d = -1.0;
    for (const std::vector<int> &c : patterns) {
        const std::vector<double> x = shares(c);
        double d = 0.0;
        for (size_t i = 0; i < x.size() && i < want.size(); ++i) d += std::fabs(x[i] - want[i]);
        if (best_d < 0.0 || d < best_d) {
            best_d = d;
            best = c;
        }
    }
    return best;
}

IssueBoxResult search_box_maximum(const std::vector<int> &start,
    const std::vector<int> &box,
    const std::function<double(const std::vector<int> &)> &evaluate,
    double tolerance)
{
    IssueBoxResult result = {issue_reduce_counts(start), 0.0, 0};
    std::map<std::vector<int>, double> known;
    auto get = [&](const std::vector<int> &counts) {
        const std::vector<int> key = issue_reduce_counts(counts);
        std::map<std::vector<int>, double>::const_iterator found = known.find(key);
        if (found != known.end()) return found->second;
        const double v = evaluate(key);
        known[key] = v;
        ++result.evaluations;
        return v;
    };
    if (start.empty()) return result;
    std::vector<int> current = start;
    double value = get(current);
    for (;;) {
        std::vector<int> next;
        double next_value = value;
        for (size_t i = 0; i < current.size(); ++i)
            for (int d = -1; d <= 1; d += 2) {
                std::vector<int> c = current;
                c[i] += d;
                if (c[i] < 1 || c[i] > box[i]) continue;
                const double v = get(c);
                if (v > next_value) {
                    next_value = v;
                    next = c;
                }
            }
        if (next.empty() || next_value <= value * (1.0 + tolerance)) break;
        current = next;
        value = next_value;
    }
    double best = -1.0;
    for (const auto &entry : known)
        if (entry.second > best) {
            best = entry.second;
            result.best = entry.first;
        }
    result.value = best > 0.0 ? best : 0.0;
    return result;
}

bool issue_mix_feasible(const std::vector<double> &shares,
    const std::vector<double> &peaks, double target, double slack)
{
    for (size_t i = 0; i < shares.size() && i < peaks.size(); ++i)
        if (shares[i] * target > peaks[i] * (1.0 + slack)) return false;
    return true;
}

IssueBands map_mix_ratios(const std::vector<std::vector<double>> &shares,
    const std::vector<double> &peaks, std::vector<double> &values,
    const std::function<double(size_t)> &evaluate, double ceiling,
    double noise, double margin, double slack)
{
    IssueBands bands;
    bands.ceiling = 0.0;
    bands.best = 0;
    values.resize(shares.size(), -1.0);
    const double target = ceiling - margin;
    for (size_t i = 0; i < shares.size(); ++i) {
        if (values[i] >= 0.0) continue;
        if (!issue_mix_feasible(shares[i], peaks, target, slack)) continue;
        values[i] = evaluate(i);
    }
    for (size_t i = 0; i < values.size(); ++i)
        if (values[i] > bands.ceiling) {
            bands.ceiling = values[i];
            bands.best = i;
        }
    for (size_t i = 0; i < values.size(); ++i) {
        if (values[i] < 0.0) continue;
        if (values[i] >= (1.0 - noise) * bands.ceiling) bands.at_ceiling.push_back(i);
        if (values[i] >= bands.ceiling - margin) bands.near.push_back(i);
    }
    return bands;
}

std::vector<int> issue_balanced_pattern(double peak_a, double peak_b, int capacity)
{
    std::vector<int> best = {1, 1};
    if (peak_a <= 0.0 || peak_b <= 0.0 || capacity < 1) return best;
    const double want = peak_a / peak_b;
    // Every a with its nearest b, cut to the capacity; the shortest pattern
    // within kRatioSlack of P_A : P_B, else the nearest one.  The peaks are
    // measurements, and s changes little near the balance.
    std::vector<std::pair<double, std::vector<int>>> cand;
    double best_err = -1.0;
    for (int a = 1; a <= capacity; ++a) {
        const int b = std::min(std::max(static_cast<int>(std::lround(a / want)), 1),
            capacity);
        const double err = std::fabs(std::log(static_cast<double>(a) / b / want));
        cand.push_back(std::make_pair(err, std::vector<int>({a, b})));
        if (best_err < 0.0 || err < best_err) best_err = err;
    }
    const double accept = std::max(best_err, kRatioSlack);
    int shortest = 0;
    for (const auto &c : cand)
        if (c.first <= accept && (shortest == 0 || c.second[0] + c.second[1] < shortest)) {
            shortest = c.second[0] + c.second[1];
            best = c.second;
        }
    return issue_reduce_counts(best);
}

double issue_sharing_degree(double peak_a, double peak_b, const IssuePoint &p)
{
    const double ca = p.a / peak_a, cb = p.b / peak_b;
    const double ind = std::max(ca, cb), sh = ca + cb;
    return sh > ind ? (p.cycles - ind) / (sh - ind) : 0.0;
}

bool issue_occupancy_fits(double peak_a, double peak_b,
    const std::vector<IssuePoint> &points, double tolerance)
{
    // Lines u x + v y = w bounding the feasible (a_A, a_B): the box
    // [0, 1/P_A] x [0, 1/P_B] and, per point, the band of a_A n_A + a_B n_B.
    // The region is convex and bounded, so it is empty unless one of the
    // intersections of two lines lies in it.
    struct Line { double u, v, w; };
    std::vector<Line> lines = {{1, 0, 0}, {1, 0, 1.0 / peak_a}, {0, 1, 0},
        {0, 1, 1.0 / peak_b}};
    std::vector<std::pair<double, double>> band; // per point: [low, high]
    for (const IssuePoint &p : points) {
        const double ind = std::max(p.a / peak_a, p.b / peak_b);
        const double low = p.cycles > ind * (1.0 + tolerance)
            ? p.cycles * (1.0 - tolerance) : -1e300;
        band.push_back(std::make_pair(low, p.cycles * (1.0 + tolerance)));
        if (low > -1e300) lines.push_back({double(p.a), double(p.b), low});
        lines.push_back({double(p.a), double(p.b), band.back().second});
    }
    auto inside = [&](double x, double y) {
        const double e = 1e-9;
        if (x < -e || y < -e || x > 1.0 / peak_a + e || y > 1.0 / peak_b + e) return false;
        for (size_t i = 0; i < points.size(); ++i) {
            const double t = points[i].a * x + points[i].b * y;
            if (t < band[i].first - e * (1 + std::fabs(t)) ||
                t > band[i].second + e * (1 + std::fabs(t)))
                return false;
        }
        return true;
    };
    for (size_t i = 0; i < lines.size(); ++i)
        for (size_t j = i + 1; j < lines.size(); ++j) {
            const Line &p = lines[i], &q = lines[j];
            const double det = p.u * q.v - p.v * q.u;
            if (std::fabs(det) < 1e-12) continue;
            if (inside((p.w * q.v - p.v * q.w) / det, (p.u * q.w - p.w * q.u) / det))
                return true;
        }
    return false;
}

// ---------------------------------------------------------------------------
// Measurement.
// ---------------------------------------------------------------------------

IssueProbeOptions::IssueProbeOptions()
    : sample_seconds(0.02), samples(5), clock_hz(0.0),
      clock_source("frequency-table clock")
{
}

bool run_issue_probe(const IssueProbeInput &input, int cpu,
    const IssueProbeOptions &options, Table &table)
{
    IssueTimer timer(cpu, options);
    if (!timer.usable()) {
        add_row(table, "Issue probe", "-", "-", "-",
            "not measured: no cycle counter and no clock estimate");
        return true;
    }
    void *allocation = nullptr;
    if (aligned_allocate(&allocation, 4096, kBufferBytes) != 0) return false;
    std::memset(allocation, 0, kBufferBytes);
    void *buffer = allocation;

    // Pure peaks.
    std::map<std::string, ClassState> classes;
    for (size_t i = 0; i < input.class_count; ++i) {
        const IssueClass &info = input.classes[i];
        ClassState state = {&info, true, 0.0, 0.0, 0.0};
        state.available = input.feature_available == nullptr ||
            info.feature == nullptr || info.feature[0] == '\0' ||
            input.feature_available(info.feature);
        if (state.available) {
            const double half = timer.cycles_per_loop(info.pure_half, buffer);
            const double full = timer.cycles_per_loop(info.pure_full, buffer);
            state.peak_half = half > 0.0 ? input.pure_body / half : 0.0;
            state.peak_full = full > 0.0 ? input.pure_body / full : 0.0;
            state.peak = std::max(state.peak_half, state.peak_full);
        }
        classes[info.name] = state;
        if (!state.available) continue;
        std::string verdict = "chain count sufficient";
        if (state.peak_full > state.peak_half * (1.0 + kChainAgreement))
            verdict = "full chains needed: the half-chain run was bound by "
                      "the accumulator latency";
        else if (state.peak_half > state.peak_full * (1.0 + kChainAgreement))
            verdict = "half chains faster than full; peak taken from the "
                      "half-chain run";
        add_row(table, std::string(info.unit) + " peak",
            std::string(info.name) + " (" + info.instruction + ")",
            state.peak > 0.0 ? format_double(state.peak, 2) : "-",
            "half / full chains: " + format_double(state.peak_half, 2) +
                " / " + format_double(state.peak_full, 2),
            verdict);
    }

    // Run-time assembly of the mixed kernels: entry and exit from the
    // empty-body kernels, checked byte by byte against assembled kernels of
    // every mix before it is used.
    std::map<std::string, size_t> class_index;
    for (size_t i = 0; i < input.class_count; ++i) class_index[input.classes[i].name] = i;
    bool jit = input.jit != nullptr && issue_jit_supported() &&
        std::getenv("CPUFB_ISSUE_NO_JIT") == nullptr;
    std::string jit_note = input.jit == nullptr || !issue_jit_supported()
        ? "assembled grid: no run-time assembly on this architecture"
        : "assembled grid: CPUFB_ISSUE_NO_JIT set";
    std::vector<std::vector<IssueCode>> encodings;
    IssueCode jit_entry[2][4], jit_exit[2][4];
    bool jit_template[2][4] = {};
    if (jit) {
        for (size_t i = 0; i < input.class_count; ++i)
            encodings.push_back(issue_jit_decode(input.jit->encodings[i]));
        for (int m = 0; m < 2; ++m)
            for (int t = 0; t < 4; ++t) {
                const IssueKernelFn fn = input.jit->templates[m][t];
                const uint8_t *code = nullptr;
                std::memcpy(&code, &fn, sizeof(code));
                jit_template[m][t] = fn != nullptr &&
                    issue_jit_split_template(code, 4096, &jit_entry[m][t], &jit_exit[m][t]);
            }
    }
    // The code of the kernel of `counts` for the classes of `mix`; empty when
    // the mix's mode and set-up have no template.
    auto jit_code = [&](const IssueMix &mix, const std::vector<int> &counts,
                        bool blocked) {
        std::vector<int> banks;
        std::vector<const std::vector<IssueCode> *> enc;
        int mode = ISSUE_MODE_NORMAL, attr = 0;
        for (int c = 0; c < mix.class_count; ++c) {
            const size_t i = class_index[mix.classes[c]];
            banks.push_back(input.classes[i].bank);
            enc.push_back(&encodings[i]);
            mode = input.classes[i].mode;
            attr = std::max(attr, input.classes[i].attr);
        }
        if (mode < 0 || mode > 1 || attr < 0 || attr > 3 || !jit_template[mode][attr])
            return IssueCode();
        return issue_jit_kernel(jit_entry[mode][attr],
            issue_jit_body(enc, issue_jit_partition(input.jit->layout, banks, counts),
                counts, blocked),
            jit_exit[mode][attr]);
    };
    if (jit) {
        size_t checked = 0;
        for (size_t m = 0; m < input.mix_count && jit; ++m) {
            const IssueMix &mix = input.mixes[m];
            bool known = true;
            for (int c = 0; c < mix.class_count; ++c)
                known &= class_index.count(mix.classes[c]) > 0;
            if (!known) continue;
            for (size_t e = 0; e < mix.kernel_count && e < kJitChecks && jit; ++e) {
                const IssueMixKernel &kernel = mix.kernels[e];
                const std::vector<int> counts(kernel.counts, kernel.counts + mix.class_count);
                for (int blocked = 0; blocked < 2 && jit; ++blocked) {
                    const IssueKernelFn fn = blocked ? kernel.blocked : kernel.interleaved;
                    if (fn == nullptr) continue;
                    const IssueCode built = jit_code(mix, counts, blocked != 0);
                    if (built.empty()) continue; // set-up without a template
                    const uint8_t *code = nullptr;
                    std::memcpy(&code, &fn, sizeof(code));
                    if (std::memcmp(code, built.data(), built.size()) != 0) {
                        jit = false;
                        std::string ratio;
                        for (int c : counts) ratio += (ratio.empty() ? "" : ":") + std::to_string(c);
                        jit_note = std::string("assembled grid: the run-time kernel of ") +
                            mix.label + " " + ratio + (blocked ? " (blocks)" : "") +
                            " differs from the assembled one";
                    }
                    ++checked;
                }
            }
        }
        if (jit)
            jit_note = "run-time assembled, any pattern up to " +
                std::to_string(kJitCapacity) + " per class, " +
                std::to_string(kCoexCapacity) + " for coexistence (" +
                std::to_string(checked) + " kernels identical to the assembled ones)";
    }
    IssueJitArena arena;

    // Mixes.  Rows are collected first and printed at the end, because the
    // front-end issue width is the largest total IPC any mix reached, pairs
    // included: on a Neoverse V3 the ALU+FSU pair sustains 9.7 while the
    // ALU+FSU+LSU stream stops at 8 because a load takes two dispatch slots.
    // A pair whose maximum sits at that width is bounded there, whatever its
    // ports: on a 4-wide x86 core FMA and ALU otherwise read "shared".
    struct DeferredRow
    {
        std::string item, classes, ipc, frontier, verdict;
        double value;
        bool is_pair;
        bool shared;   // verdict was "shared issue ports"
        bool blocking; // verdict was "shared and blocking"
    };
    std::vector<DeferredRow> rows;
    for (size_t m = 0; m < input.mix_count; ++m) {
        const IssueMix &mix = input.mixes[m];
        std::string names;
        const ClassState *state[3] = {nullptr, nullptr, nullptr};
        std::string missing;
        for (int k = 0; k < mix.class_count; ++k) {
            names += (k ? " + " : "") + std::string(mix.classes[k]);
            std::map<std::string, ClassState>::const_iterator found =
                classes.find(mix.classes[k]);
            if (found == classes.end() || !found->second.available ||
                found->second.peak <= 0.0) {
                if (missing.empty()) {
                    missing = std::string(mix.classes[k]);
                    if (found != classes.end() && found->second.info->feature &&
                        found->second.info->feature[0] != '\0')
                        missing += " needs " + std::string(found->second.info->feature);
                }
            } else {
                state[k] = &found->second;
            }
        }
        if (!missing.empty()) {
            DeferredRow row = {mix.label, names, "-", "-",
                "not available: " + missing, 0.0, mix.class_count == 2, false,
                false};
            rows.push_back(row);
            continue;
        }

        // Both steps (issue_probe.hpp), for two or three classes alike.
        const int nk = mix.class_count;
        std::vector<double> peaks;
        double peak_sum = 0.0, peak_max = 0.0;
        for (int c = 0; c < nk; ++c) {
            peaks.push_back(state[c]->peak);
            peak_sum += state[c]->peak;
            peak_max = std::max(peak_max, state[c]->peak);
        }
        std::vector<int> box;
        bool truncated = false;
        const std::vector<int> peak_start = issue_peak_pattern(peaks,
            jit ? kJitCapacity : 1 << 20, kNoiseTolerance, &box, &truncated);
        std::map<std::vector<int>, const IssueMixKernel *> grid;
        for (size_t e = 0; e < mix.kernel_count; ++e) {
            const IssueMixKernel &kernel = mix.kernels[e];
            grid[issue_reduce_counts(std::vector<int>(kernel.counts,
                kernel.counts + nk))] = &kernel;
        }
        // The patterns of the box that can run; without run-time assembly
        // only the grid's, and the search starts at the one nearest in shares
        // to the peak pattern when that is not in the grid.
        std::vector<std::vector<int>> patterns;
        for (const std::vector<int> &c : issue_box_patterns(box))
            if (jit || grid.count(c)) patterns.push_back(c);
        const std::vector<int> start = jit || patterns.empty() ||
                grid.count(issue_reduce_counts(peak_start))
            ? peak_start : issue_nearest_pattern(patterns, peak_start);
        std::map<std::vector<int>, double> value_of, interleaved_of, blocked_of;
        auto ipc_of = [&](IssueKernelFn fn, int n) {
            if (fn == nullptr) return 0.0;
            const double cycles = timer.cycles_per_loop(fn, buffer);
            return cycles > 0.0
                ? static_cast<double>(ISSUE_MIX_REPEATS(n)) * n / cycles : 0.0;
        };
        auto measured = [&](const std::vector<int> &counts) {
            std::map<std::vector<int>, double>::const_iterator found = value_of.find(counts);
            if (found != value_of.end()) return found->second;
            int n = 0;
            for (int c : counts) n += c;
            IssueKernelFn il = nullptr, bl = nullptr;
            if (jit) {
                il = arena.install(jit_code(mix, counts, false));
                if (nk == 2) bl = arena.install(jit_code(mix, counts, true));
            } else {
                std::map<std::vector<int>, const IssueMixKernel *>::const_iterator
                    kernel = grid.find(counts);
                if (kernel == grid.end()) return 0.0; // not in the grid: not run
                il = kernel->second->interleaved;
                bl = kernel->second->blocked;
            }
            const double vi = ipc_of(il, n), vb = ipc_of(bl, n);
            interleaved_of[counts] = vi;
            blocked_of[counts] = vb;
            value_of[counts] = std::max(vi, vb);
            return value_of[counts];
        };
        const IssueBoxResult first = search_box_maximum(start, box, measured,
            kNoiseTolerance);
        const size_t first_runs = value_of.size();
        const double margin = issue_near_margin(first.value, kNearCeiling, kNearShare);
        std::vector<std::vector<double>> shares;
        std::vector<double> values;
        for (const std::vector<int> &c : patterns) {
            int n = 0;
            for (int v : c) n += v;
            std::vector<double> x;
            for (int v : c) x.push_back(v / static_cast<double>(n));
            shares.push_back(x);
            std::map<std::vector<int>, double>::const_iterator found = value_of.find(c);
            values.push_back(found != value_of.end() ? found->second : -1.0);
        }
        const IssueBands bands = map_mix_ratios(shares, peaks, values,
            [&](size_t i) { return measured(patterns[i]); }, first.value,
            kNoiseTolerance, margin, kNoiseTolerance);
        const double ceiling = bands.ceiling;

        auto counts_text = [](const std::vector<int> &counts) {
            std::string text;
            for (int c : counts) text += (text.empty() ? "" : ":") + std::to_string(c);
            return text;
        };
        auto list_text = [&](const std::vector<size_t> &ids) {
            std::string text;
            for (size_t i : ids) text += (text.empty() ? "" : ", ") + counts_text(patterns[i]);
            return text.empty() ? std::string("none") : text;
        };
        std::string classes_text, box_text;
        for (int c = 0; c < nk; ++c) {
            classes_text += (c ? ":" : "") + std::string(mix.classes[c]);
            box_text += (c ? "x" : "") + std::to_string(box[c]);
        }
        const std::vector<int> best = patterns.empty()
            ? std::vector<int>() : patterns[bands.best];
        const std::string frontier = ceiling > 0.0
            ? "max at " + classes_text + " = " + counts_text(best) + " (start " +
                counts_text(start) + ", box " + box_text +
                (truncated ? " cut at " + std::to_string(kJitCapacity) : std::string()) +
                ", step one " + format_double(first.value, 2) + " after " +
                std::to_string(first_runs) + " patterns); at " +
                format_double(ceiling, 2) + ": " + list_text(bands.at_ceiling) +
                "; >= " + format_double(ceiling - margin, 2) + ": " +
                list_text(bands.near) + " (" + std::to_string(value_of.size()) +
                " of " + std::to_string(patterns.size()) + " patterns run)"
            : "-";

        if (nk == 2) {
            const double peak_a = peaks[0], peak_b = peaks[1];
            const char *name_a = mix.classes[0];
            const char *name_b = mix.classes[1];
            // Against the pure peaks the joint ceiling is the faster of the
            // best mix and either class alone.
            const double joint = std::max(ceiling, peak_max);
            const IssueVerdict sharing = classify_joint_ceiling(peak_a, peak_b, joint);
            std::string verdict = describe_issue_verdict(sharing);
            // Every mix below the faster class alone (by more than 3%): the
            // other class costs more than the slot it takes (a Kunpeng 920F
            // FMOPA holds the vector pipes for two cycles).
            const bool blocking = ceiling < (1.0 - kNearOptimal) * peak_max;
            if (blocking)
                verdict = std::string("shared and blocking: every mix issues "
                                      "slower than ") +
                    (peak_a >= peak_b ? name_a : name_b) + " alone (" +
                    format_double(peak_max, 2) + ")";
            if (!blocking && !best.empty()) {
                const double vi = interleaved_of[best], vb = blocked_of[best];
                const double gap = std::max(vi, vb) > 0.0
                    ? (vi - vb) / std::max(vi, vb) : 0.0;
                if (std::fabs(gap) > kScheduleNote)
                    verdict += gap > 0.0
                        ? "; interleaving beats blocks by " + format_percent(gap)
                        : "; blocks beat interleaving by " + format_percent(-gap);
            }
            // A class whose own peak is a small fraction of its partner's is
            // not issue-bound (an Apple M4 issues streaming-mode stores at
            // 0.05 per cycle against 1.8 loads); the mix then only shows
            // that path's limit, not how the ports are shared.
            const double smaller = std::min(peak_a, peak_b);
            if (smaller > 0.0 && smaller < kMinorPeakShare * std::max(peak_a, peak_b))
                verdict += std::string("; ") + (peak_a < peak_b ? name_a : name_b) +
                    " peaks at " + format_double(smaller, 2) +
                    " alone, so its own path, not the issue ports, bounds this row";
            DeferredRow row = {mix.label, names,
                ceiling > 0.0 ? format_double(ceiling, 2) : "-", frontier,
                verdict, ceiling, true, sharing.sharing == ISSUE_SHARED, blocking};
            rows.push_back(row);
            // Coexistence (issue_probe.hpp): the balanced pattern P_A : P_B
            // and one with twice the share of a class, interleaved and in
            // blocks; without run-time assembly the grid patterns nearest
            // to them.
            {
                std::vector<int> bal = issue_balanced_pattern(peak_a, peak_b,
                    kCoexCapacity);
                std::vector<int> off = issue_reduce_counts(2 * bal[0] <= kCoexCapacity
                    ? std::vector<int>({2 * bal[0], bal[1]})
                    : std::vector<int>({bal[0], 2 * bal[1]}));
                std::string grid_note;
                bool off_balance = false;
                if (!jit) {
                    std::vector<std::vector<int>> all;
                    for (const auto &entry : grid) all.push_back(entry.first);
                    const std::vector<int> want = bal;
                    bal = issue_nearest_pattern(all, bal);
                    off = issue_nearest_pattern(all, off);
                    if (bal != want) {
                        grid_note = " (grid pattern nearest to " + counts_text(want) + ")";
                        // Far from P_A : P_B one class saturates first and
                        // hides the other: s reads 0 whatever the sharing.
                        off_balance = std::fabs(std::log(static_cast<double>(bal[0]) *
                            want[1] / (static_cast<double>(bal[1]) * want[0]))) > kGridSlack;
                    }
                }
                measured(bal);
                if (off != bal) measured(off);
                auto point = [&](const std::vector<int> &c,
                                 std::map<std::vector<int>, double> &ipc) {
                    const double v = ipc.count(c) ? ipc[c] : 0.0;
                    IssuePoint p = {c[0], c[1], v > 0.0 ? (c[0] + c[1]) / v : 0.0};
                    return p;
                };
                const IssuePoint pi = point(bal, interleaved_of);
                const IssuePoint pb = point(bal, blocked_of);
                const IssuePoint po = point(off, interleaved_of);
                std::string frontier_c = "-", verdict_c = "not measured";
                std::string ipc_c = "-";
                if (pi.cycles > 0.0) {
                    const double s_il = issue_sharing_degree(peak_a, peak_b, pi);
                    const double s_bl = pb.cycles > 0.0
                        ? issue_sharing_degree(peak_a, peak_b, pb) : -1.0;
                    std::vector<IssuePoint> pts(1, pi);
                    if (off != bal && po.cycles > 0.0) pts.push_back(po);
                    const bool fits = issue_occupancy_fits(peak_a, peak_b, pts, kCoexFit);
                    ipc_c = format_double((pi.a + pi.b) / pi.cycles, 2);
                    frontier_c = "s = " + format_double(s_il, 2) + " at " + classes_text +
                        " = " + counts_text(bal) + grid_note +
                        (s_bl >= 0.0 ? " (blocks " + format_double(s_bl, 2) + ")" : "") +
                        (pts.size() > 1 ? ", " + format_double(
                            issue_sharing_degree(peak_a, peak_b, po), 2) + " at " +
                            counts_text(off) : std::string()) +
                        "; per class " + format_double(pi.a / pi.cycles, 2) + " / " +
                        format_double(pi.b / pi.cycles, 2) + " IPC";
                    if (off_balance) {
                        verdict_c = "not determined: the balanced pattern is outside the "
                                    "assembled grid and needs run-time assembly";
                    } else if (!fits || s_il > 1.0 + kCoexFit) {
                        verdict_c = "nonlinear: no fixed sharing of one resource explains " +
                            counts_text(bal) + (pts.size() > 1 ? " and " + counts_text(off)
                                : std::string());
                        // Every class the mix holds below 90% of its peak.
                        const double ra = pi.a / pi.cycles / peak_a;
                        const double rb = pi.b / pi.cycles / peak_b;
                        std::string slow;
                        if (ra < 0.9) slow = std::string(name_a) + " at " + format_percent(ra);
                        if (rb < 0.9)
                            slow += (slow.empty() ? "" : ", ") + std::string(name_b) +
                                " at " + format_percent(rb);
                        if (!slow.empty())
                            verdict_c += "; " + slow + " of its peak in the balanced mix";
                    } else if (s_il <= kSeparate) {
                        verdict_c = "separate resources";
                    } else if (s_il >= kSame) {
                        verdict_c = "one shared resource";
                    } else {
                        verdict_c = "partly shared resources";
                    }
                    if (s_bl >= 0.0 && std::fabs(s_bl - s_il) > kOrderGap)
                        verdict_c += "; order matters: blocks read s = " +
                            format_double(s_bl, 2);
                }
                DeferredRow coex_row = {std::string(mix.label) + " coexistence", names,
                    ipc_c, frontier_c, verdict_c, 0.0, true, false, false};
                rows.push_back(coex_row);
            }
            // Preserve the matrix anchor's measured pure rate (SME, AMX);
            // maximizing total IPC alone can select a mix that slows the main
            // computation.  Scan every interleaved ratio: anchor retention
            // need not be unimodal.
            const auto is_tile = [](int bank) {
                return bank == ISSUE_BANK_ZA || bank == ISSUE_BANK_ZA64;
            };
            if (is_tile(state[0]->info->bank) && !is_tile(state[1]->info->bank)) {
                double best_ratio = 0.0, anchor_ipc = 0.0, companion_ipc = 0.0;
                int best_a = 0, best_b = 0;
                for (size_t k = 0; k < mix.kernel_count; ++k) {
                    const IssueMixKernel &kernel = mix.kernels[k];
                    const int a = kernel.counts[0], b = kernel.counts[1];
                    const double cycles = timer.cycles_per_loop(kernel.interleaved, buffer);
                    if (cycles <= 0.0) continue;
                    const double repeats = ISSUE_MIX_REPEATS(a + b);
                    const double rate_a = a * repeats / cycles;
                    if (rate_a >= (1.0 - kNearOptimal) * peak_a &&
                        static_cast<double>(b) / a > best_ratio) {
                        best_ratio = static_cast<double>(b) / a;
                        best_a = a; best_b = b;
                        anchor_ipc = rate_a; companion_ipc = b * repeats / cycles;
                    }
                }
                DeferredRow anchor_row = {std::string(mix.label) + " anchored", names,
                    best_a ? format_double(anchor_ipc + companion_ipc, 4) : "-",
                    best_a ? std::to_string(best_a) + ":" + std::to_string(best_b) +
                        "; anchor=" + format_double(anchor_ipc, 4) +
                        "; companion=" + format_double(companion_ipc, 4) : "none",
                    best_a ? "largest companion/anchor ratio retaining >=97% of pure "
                             "anchor IPC; full interleaved grid, L1-hot operands"
                           : "not available: no ratio keeps the anchor within 97% "
                             "of its pure rate (the companion's own path is the "
                             "limit)",
                    0.0, true, false, false};
                rows.push_back(anchor_row);
            }
        } else {
            std::string verdict;
            if (ceiling >= kIndependentSlack * peak_sum)
                verdict = "front end not the limit: reaches the sum of the "
                          "class peaks (" +
                    format_double(peak_sum, 2) + ")";
            else
                verdict = "the three-class stream sustains " +
                    format_double(ceiling, 1) +
                    " instructions per cycle, below the class peaks' sum of " +
                    format_double(peak_sum, 2);
            DeferredRow row = {mix.label, names,
                ceiling > 0.0 ? format_double(ceiling, 2) : "-", frontier, verdict,
                ceiling, false, false, false};
            rows.push_back(row);
        }
    }

    // The front-end issue width is the largest total IPC any mix reached.
    double issue_width = 0.0;
    for (const DeferredRow &row : rows) issue_width = std::max(issue_width, row.value);
    for (DeferredRow &row : rows) {
        if (row.value <= 0.0 || row.value < kIndependentSlack * issue_width)
            continue;
        if (row.is_pair && row.shared && !row.blocking)
            row.verdict = "bounded by the front-end issue width (" +
                format_double(issue_width, 1) + "), not by shared ports";
        else if (row.is_pair)
            row.verdict += "; at the front-end issue width";
        else if (row.verdict.compare(0, 3, "the") == 0)
            row.verdict += ": this is the front-end issue width";
    }
    for (DeferredRow &row : rows)
        if (!row.is_pair && row.value > 0.0 &&
            row.value < kIndependentSlack * issue_width)
            row.verdict += "; a pair reaches " + format_double(issue_width, 1) +
                ", so the front end is at least that wide and this stream is "
                "bound elsewhere";
    // Pairs first, then the three-class rows, in definition order.
    for (const DeferredRow &row : rows)
        if (row.is_pair)
            add_row(table, row.item, row.classes, row.ipc, row.frontier,
                row.verdict);
    for (const DeferredRow &row : rows)
        if (!row.is_pair)
            add_row(table, row.item, row.classes, row.ipc, row.frontier,
                row.verdict);

    add_row(table, "Cycle source", "-", "-", "-", timer.source());
    add_row(table, "Mix kernels", "-", "-", "-", jit_note);
    aligned_deallocate(allocation);
    return true;
}

void issue_probe_table_header(Table &table)
{
    std::vector<std::string> head(5);
    head[0] = "Item";
    head[1] = "Classes";
    head[2] = "IPC";
    head[3] = "Frontier";
    head[4] = "Verdict";
    table.setColumnNum(static_cast<int>(head.size()));
    table.addOneItem(head);
}

bool run_issue_probe_category(const IssueProbeInput &input, int cpu,
    double clock_ghz, const std::string &clock_source, unsigned loop_scale,
    Table &table)
{
    IssueProbeOptions options;
    if (clock_ghz > 0.0) options.clock_hz = clock_ghz * 1e9;
    if (!clock_source.empty()) options.clock_source = clock_source;
    if (loop_scale > 1) {
        options.sample_seconds =
            std::max(0.0005, options.sample_seconds / loop_scale);
        options.samples = 3;
    }
    return run_issue_probe(input, cpu, options, table);
}

} // namespace cpufb
