# Re-test checklist

Rewritten in full at the end of every round. It describes what the branch
needs verified *now*; it is not a log, and nothing is appended to it.

- **Under test:** `develop` @ the commit after `c31118d` (this checklist's
  own commit). Test `develop`; `main` has no tests.
- **Previous report:** `CPUFB_TEST_REPORT.md` of 2026-10-29, answered in
  `da6a444`. No report since; nothing to answer this round.
- **Since `c31118d`:** the mix search of the issue probe is new, and on
  ARM64 its kernels are assembled at run time.
  - A pair or triple runs integer patterns c (c_i instructions of class i).
    First step, the ceiling W: from c_i = round(P_i) (every class at its own
    peak), move one instruction at a time to the fastest neighbour inside the
    box 1 <= c_i <= ceil(P_i) while it gains more than 1%. Second step: every
    pattern of the box with x_i (W - 0.5) <= P_i is run, and the Frontier
    lists the patterns within 1% of W and those within 0.5 IPC of it. The
    golden-section search, the 97% bisections and the three
    peak-proportional triple candidates are gone; pairs and triples use the
    same two steps.
  - ARM64: `arm64/asm/_ISSUE_.S` also emits every class's instruction on every
    register of its bank and three empty-body kernels (normal, normal with SVE
    set-up, streaming); `common/issue/issue_jit.cpp` builds the kernel of any
    pattern from them, in executable memory (mmap + mprotect on Linux and
    Android, MAP_JIT on macOS, VirtualAlloc on Windows). Before use, the
    run-time copies of the first three grid kernels of every mix are compared
    word by word with the assembled ones. A new row, `Mix kernels`, reports
    the result.
  - Without run-time assembly (x86-64, `CPUFB_ISSUE_NO_JIT=1`, or a word
    that differs) the same two steps use the assembled grid only (pairs
    a + b <= 8, triples a + b + c <= 6); `Mix kernels` names the reason.
  - Pair verdicts: `shared and blocking` now means the ceiling stays more
    than 3% below the faster class alone. The `... anchored` rows are
    unchanged.
  - Verified so far on Linux ARM64 only: Neoverse N1 (unit tests with
    ASan/UBSan, one run-time kernel executed) and AWS Graviton 4 (`ctest -R
    issue` 2/2, ten full `multi_issue` runs, reference values below). Not
    built yet on x86-64, RISC-V, macOS, Android or Windows.

## Every machine

```bash
ctest                                   # all tests, or at least: ctest -R issue
./cpufb '--thread_pool=[0]' --include-test=multi_issue --save=issue.csv
CPUFB_ISSUE_NO_JIT=1 ./cpufb '--thread_pool=[0]' --include-test=multi_issue --save=issue_grid.csv
grep 'Mix kernels' issue.csv issue_grid.csv
```

1. **Build and `ctest`.** `issue_jit.cpp` is new in every build, including
   x86-64, RISC-V and Windows, where it compiles to a stub.
2. **`Mix kernels`.** ARM64: `run-time assembled, any pattern up to 16 per
   class (N kernels identical to the assembled ones)`. Anything starting
   `assembled grid:` on ARM64 without `CPUFB_ISSUE_NO_JIT` is a finding:
   report the whole text (a kernel that differs names its mix and pattern).
   x86-64: `assembled grid: no run-time assembly on this architecture`.
3. **Pair and triple rows.** Frontier reads `max at ... (start S, box B, step
   one V after E patterns); at W: ...; >= W-0.5: ... (R of M patterns run)`.
   Every mix row has an IPC or a `not available:` verdict.
4. **Time.** Report how long `--include-test=multi_issue` takes with and
   without `CPUFB_ISSUE_NO_JIT`: the run-time search measures more patterns
   (a Graviton 4 triple runs 47 of its 55).

## Kunpeng 920F (SME, FP64 SME)

The streaming-mode template and the ZA and ZA64 banks have not run anywhere.

1. `Mix kernels` reads `run-time assembled` (the check covers the SME pairs
   and the FP64 triple).
2. `FP64 SME + streaming SVE compute` still reads `shared and blocking` (an
   FMOPA holds the vector pipes for two cycles), now from the ceiling below
   the FMOPA peak.
3. The `... anchored` rows match the previous round.

## Apple M4 Pro / M5 Pro (macOS)

`MAP_JIT` with `pthread_jit_write_protect_np` has not run. A crash in
`multi_issue`, or `Mix kernels` not reading `run-time assembled`, is the
result to report. `ctest` as before (16/16 on the M4).

## Android MT6993

Whether the shell may map executable memory: report the `Mix kernels` row
for cpu0 and cpu7.

## x86-64, Milk-V X60

Build and `ctest` only. x86-64 runs the grid path (`Mix kernels` as in item
2); the X60 has no issue probe.

## Reference: AWS Graviton 4 (c8g, Neoverse V2), ten runs, perf_event cycles

| Row | Expected |
|---|---|
| `SVE compute:load` | 5.00; start 4:3, box 4x3, step one 4.97-4.99 after 3 patterns; at 5.00: 2:1, 3:1, 4:1, 3:2, 2:3, 4:3 (nine runs; one without 4:1); 8 of 9 patterns run |
| `Issue width` | 7.44-7.59 (median 7.47) at 2:1:1, 5:3:2 or 3:1:2; start 4:4:3, box 5x4x3; 47 of 55 patterns run |
| `Mix kernels` | run-time assembled, 90 kernels identical |

## Known gaps, please do not re-report these

| Gap | Status |
|---|---|
| `max at` names a different pattern from run to run | Several patterns sit at W within the noise; the `at W` list, not the point, is the result. |
| The `>= W-0.5` list misses a pattern between two that are in it | A measured dip (Graviton 4 `fmla:ld1w` 5:2); the list reports measurements, no unimodality is assumed. |
| M4 strides 3, 4, 6 hide little latency while 1, 2, 8+ do | Core property of the M4's stride detector; the table shows it. |
| M4 `Write allocate` ratio drifts 0.66x to 0.95x between runs | One verdict covers the whole range below 1.25x. |
| M4 `ssve_st1w` 0.05 to 0.12 across runs; MT6993 prime `st1w` 1.30 | Streaming-mode stores are bounded off the issue ports; the pair row says so and its anchored row is `not available`. |
| MT6993 cpu7: no PMU, prefetcher-bent curve, cross-round numbers not comparable | Compare within one run only. |
| X60 `L2 ways` 13 or 14 against 16 | Reproducible, cause unknown; the row prints it, the CLI test tolerates it. |
| riscv64 has no memory read/write rows and no issue probe | No RVV stream kernels yet; deliberate subset. |
| Cycle column and IPCs move with the clock estimate on hosts without a PMU | Expected; the header names the clock. |
| Prefetch-distance ranking differs per core | Core property, confirmed on four designs. |
| Stream restart cost fit `C` while the points are not exactly `T + C/S` | The fit is a summary; the 10% line is read off the measured segments. |
| Graviton3 L3 capacity reads 8 to 16 MiB or `none` across runs | Sliced last level seen from one core. |
| L3 ways and line; L2 ways on hashed L2 or without huge pages | Not measured, never guessed. |

## Reporting

State the commit tested and the branch (`develop`). Per machine: the
`ctest` summary line, the `Mix kernels` rows of both runs, the pair and
triple rows of `issue.csv`, and the two `multi_issue` times.
