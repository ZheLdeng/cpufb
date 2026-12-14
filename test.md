# Re-test checklist

Rewritten in full at the end of every round. It describes what the branch
needs verified *now*; it is not a log, and nothing is appended to it.

- **Under test:** `develop` @ the commit after `23f5d01` (this checklist's
  own commit). Test `develop`; `main` has no tests.
- **Previous report:** `CPUFB_TEST_REPORT.md` of 2026-12-11 against
  `23f5d01` (M4 Pro and Graviton3 green; X60, MT6993 unreachable; no x86-64).
  Two findings on the M4, both fixed; answers below.
- **Since `23f5d01`:**
  - **Coexistence rows (new).** Every pair gets a second row
    `<label> coexistence`: the sharing degree s of the two classes at the
    balanced pattern P_A:P_B (interleaved and in blocks), checked at a second
    pattern with twice the share of the first class. Verdicts: `separate
    resources` (s <= 0.1), `one shared resource` (s >= 0.9), `partly shared
    resources`, `nonlinear: ...` (no fixed sharing explains both patterns
    within 10%, or s > 1; names the classes below 90% of their peaks), and
    `not determined: ...` on the grid path when the balanced pattern is
    outside the grid. `; order matters: blocks read s = x` when blocks and
    interleaving differ by more than 0.1. Method in README, Issue probe 3a.
  - **Run-time assembly on x86-64 (new).** The tables are now byte records
    (four-byte header, then the instruction), shared by both architectures
    (`common/issue/issue_asm.h`, `issue_kernel_tables.inc`); the
    self-check compares bytes. x86-64 no longer reads `assembled grid: no
    run-time assembly on this architecture`.
  - **New x86-64 classes and pairs.** `avx512_vnni` (`vpdpbusd zmm`),
    `amx_bf16` (`tdpbf16ps`), `amx_int8` (`tdpbssd`), each only where the
    build host has the feature (AMX on Linux only; the probe requests the
    tile-data permission itself). Pairs `AVX-512 FMA + VNNI`, `AMX +
    AVX-512`, `AMX + AVX`, `AMX + AVX-512 load`, `AMX + AVX-512 VNNI`, `AMX
    BF16 + INT8`.
  - **Anchored rows** now follow their pair row (they were printed before
    all pairs), cover AMX as well as SME, and are skipped when both classes
    are tile products.
  - From the previous round, still to confirm: the IPC column of a mix row is
    the ceiling W (`at W`); the lower band is W - 0.5 or W - 10% of W; the
    grid search starts at the grid pattern nearest to the peak pattern.

## Answers to the previous report

| Report item | Answer |
|---|---|
| 1.5 a: M4 `SME + streaming SVE compute` / `store`, `FP64 ... compute` show IPC 0.87 but `at 0.44`, and `>= -0.06` / `-0.26` | The IPC column took the faster of the best mix and the faster class alone; it is now the mix ceiling, the verdict names the class alone (`... alone (0.87)`), and the band is at most 10% of W, so it can no longer go negative. Please confirm the three rows read IPC 0.44 / 0.24 / 0.44 (whatever this run gives), the same number in `at W`, and a positive `>=`. |
| 1.5 b: M4 grid `Issue width` reads `step one 0.00 after 5 patterns` and `23 of 18 patterns run` | The peak pattern 8:3:3 and its neighbours are outside the grid (a + b + c <= 6): none had a kernel, so the climb read 0 everywhere, and those patterns were counted as run. The grid search now starts at the grid pattern nearest in shares (3:1:1) and counts only patterns that ran. Please confirm a non-zero step one and R <= M. |
| 2: Graviton3 `NEON compute:store` 2.74 at 1:2 (run-time) vs 3.01 at 2:1 (grid) | Different patterns of a 2x2 box whose two peaks (`str q` 2.00, `fmla` 1.84) are close: the kernels are word-identical (57 checked), so this is run-to-run noise on a flat top. Recorded under known gaps. |
| 3: X60, MT6993 unreachable; no x86-64 | x86-64 run by the developer on Granite Rapids (reference below); X60 and MT6993 stay below. |

## Every machine

```bash
ctest                                   # all tests, or at least: ctest -R issue
./cpufb '--thread_pool=[0]' --include-test=multi_issue --save=issue.csv
CPUFB_ISSUE_NO_JIT=1 ./cpufb '--thread_pool=[0]' --include-test=multi_issue --save=issue_grid.csv
grep -E 'Mix kernels|coexistence' issue.csv issue_grid.csv
```

1. **Build and `ctest`.** The JIT tables are emitted by the shared assembler
   header on every architecture with an issue probe; a build error in
   `_ISSUE_.S` (`.byte 2f - 1f`, the tile set-up) is a finding.
2. **`Mix kernels`.** ARM64 and x86-64: `run-time assembled, any pattern up
   to 16 per class, 64 for coexistence (N kernels identical to the assembled
   ones)`. Anything starting `assembled grid:` without `CPUFB_ISSUE_NO_JIT`
   is a finding: report the whole text (a kernel that differs names its mix
   and pattern).
3. **Coexistence rows.** One per pair, right after it. Frontier: `s = S at
   A:B = a:b (blocks S'), S'' at a':b'; per class x / y IPC`. Verdict one of
   the five above. Report every row whose verdict is `nonlinear` or `not
   determined` together with its pair row.
4. **Pair and triple rows** as before: Frontier `max at ... (start S, box B,
   step one V after E patterns); at W: ...; >= W-0.5: ... (R of M patterns
   run)`; the IPC equals `at W`.
5. **Time.** `--include-test=multi_issue` with and without
   `CPUFB_ISSUE_NO_JIT` (Granite Rapids: 30 s and 25 s).

## Kunpeng 920F (SME, FP64 SME)

1. `Mix kernels` reads `run-time assembled` (now with byte records; the
   streaming template is `issue_tpl_1_1`).
2. `FP64 SME + streaming SVE compute coexistence`: expected `nonlinear`
   (an FMOPA holds a vector pipe: FMLA at about one per cycle beside it, see
   the case study), at a balanced pattern of about 1:2. Report the row.
3. `SME + streaming SVE load coexistence`: expected `separate resources`.
4. The `... anchored` rows now come right after their pair rows; values as
   in the previous round.

## Apple M4 Pro (macOS)

1. `MAP_JIT` with byte records: `Mix kernels` as in item 2.
2. The three SME rows of 1.5 a: IPC equal to `at W`, `>=` positive, verdict
   `shared and blocking: every mix issues slower than ... alone (P)`; and
   their coexistence rows.
3. The grid run (`CPUFB_ISSUE_NO_JIT=1`) `Issue width`: `start` is a grid
   pattern (3:1:1 for 8:3:3 peaks), `step one` is not 0.00, and R <= M.
4. `ctest` 16/16 and the two `multi_issue` times.

## x86-64 without AMX or AVX-512 (any AVX2 machine, AMD Zen 4)

1. Build and `ctest`; the AMX and VNNI rows are absent when the build host
   lacks them, present with `not available` when only the run host lacks
   them.
2. Zen 4 (AVX-512, no AMX): `AVX-512 FMA + VNNI coexistence` reads `one
   shared resource`; report all coexistence rows.

## Android MT6993

Whether the shell may map executable memory: report the `Mix kernels` row
for cpu0 and cpu7.

## Milk-V X60

Build and `ctest` only; the X60 has no issue probe.

## Reference: Intel Xeon 6975P-C (Granite Rapids, AWS c8i), perf_event cycles, three runs

| Row | Expected |
|---|---|
| `Mix kernels` | run-time assembled, 96 kernels identical |
| `AVX + AVX-512 coexistence` | s = 1.00 at 1:1 and 2:1; one shared resource |
| `AVX-512 FMA + VNNI coexistence` | s = 1.00 at 1:1 and 2:1; one shared resource |
| `SSE compute:load coexistence` | s = 0.02 at 2:3; separate resources |
| `AMX + AVX-512 coexistence` | s = 1.00 at 1:32, 0.00 at 1:16; nonlinear, both at 50% (AMX closes port 5, Intel Optimization Manual 248966-049 sec. 20.11.3) |
| `AMX + AVX-512 VNNI coexistence` | as AMX + AVX-512 |
| `AMX + AVX coexistence`, `AMX + AVX-512 load coexistence` | s about 0.03 / 0.00 at 1:32; separate resources |
| `AMX BF16 + INT8 coexistence` | s = 1.00 at 1:1 and 2:1; one shared resource |
| grid run, the four AMX coexistence rows | `not determined`: 1:32 is outside the grid (1:7 nearest) |

## Reference: AWS Graviton 4 (c8g, Neoverse V2), ten runs, perf_event cycles

| Row | Expected |
|---|---|
| `SVE compute:load` | 5.00; start 4:3, box 4x3, step one 4.97-4.99 after 3 patterns; at 5.00: 2:1, 3:1, 4:1, 3:2, 2:3, 4:3 (nine runs; one without 4:1); 8 of 9 patterns run |
| `Issue width` | 7.44-7.59 (median 7.47) at 2:1:1, 5:3:2 or 3:1:2; run-time: start 4:4:3 or 4:3:3, 32-47 patterns run; grid: start 1:1:1, 12 of 18 run, 7.34 at 2:1:1 |
| `Mix kernels` | run-time assembled, 90 kernels identical (checked again with byte records on a shared c8g without PMU; values from that host are not references) |

## Known gaps, please do not re-report these

| Gap | Status |
|---|---|
| `max at` names a different pattern from run to run | Several patterns sit at W within the noise; the `at W` list, not the point, is the result. |
| The `>= W-0.5` list misses a pattern between two that are in it | A measured dip (Graviton 4 `fmla:ld1w` 5:2); the list reports measurements, no unimodality is assumed. |
| A pair whose two peaks are close names different patterns and IPCs on the two paths (Graviton3 `NEON compute:store` 2.74 / 3.01) | Flat top of a small box; the kernels are identical, the difference is run-to-run noise. |
| Coexistence `partly shared` for load/store pairs, s slightly below 0 | Load and store paths share several resources (ports, L1 banks, store data); a negative s means the mix beat the pure peak by the noise. |
| AMX ratio rows read `shared and blocking ... amx_bf16 peaks at 0.06 alone` | The ratio box of a class at 1/16 IPC is 1 x 2; the coexistence row is the reading for AMX. |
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
`ctest` summary line, the `Mix kernels` rows of both runs, the pair, triple
and coexistence rows of `issue.csv`, and the two `multi_issue` times.
