// Tables of the generated issue-probe kernels, built from the architecture's
// issue_classes.def with the same grid macros the assembly uses, so the two
// cannot drift apart: a ratio present on one side and not the other is a
// link error.
//
// Included once by <arch>/kernel/issue_kernels.cpp, which first defines
//
//     namespace { bool issue_feature_available(const char *feature); }
//
// and, where kernels can be assembled at run time, ISSUE_JIT_TEMPLATES (the
// initialiser of IssueJitSpec::templates, its functions declared) and
// ISSUE_JIT_LAYOUT (the initialiser of IssueJitLayout); it has the kernel
// directory on its include path for issue_classes.def.

#include "issue/issue_kernels.hpp"
#include "issue/issue_layout.h"
#include "sys/calling_convention.hpp"

// Declarations of every generated kernel.
extern "C"
{
#define ISSUE_CLASS(name, instruction, unit, bank, mode, attr, feature)        \
    void CPUFB_SYSV_ABI issue_##name##_pure_h(void *, int64_t);                \
    void CPUFB_SYSV_ABI issue_##name##_pure_f(void *, int64_t);
#define ISSUE_PAIR_DECL(A, B, a, b)                                            \
    void CPUFB_SYSV_ABI issue_##A##_##B##_##a##x##b##_il(void *, int64_t);     \
    void CPUFB_SYSV_ABI issue_##A##_##B##_##a##x##b##_bl(void *, int64_t)
#define ISSUE_TRIPLE_DECL(A, B, C, a, b, c)                                    \
    void CPUFB_SYSV_ABI issue_##A##_##B##_##C##_##a##x##b##x##c##_il(         \
        void *, int64_t)
#define ISSUE_PAIR(A, B, label) ISSUE_RATIO_GRID(ISSUE_PAIR_DECL, A, B, ;);
#define ISSUE_TRIPLE(A, B, C, label)                                           \
    ISSUE_TRIPLE_GRID(ISSUE_TRIPLE_DECL, A, B, C, ;);
#include "issue_classes.def"
#undef ISSUE_CLASS
#undef ISSUE_PAIR
#undef ISSUE_TRIPLE
#undef ISSUE_PAIR_DECL
#undef ISSUE_TRIPLE_DECL
}

namespace {

const cpufb::IssueClass kIssueClasses[] = {
#define ISSUE_CLASS(name, instruction, unit, bank, mode, attr, feature)        \
    {#name, instruction, unit, ISSUE_BANK_##bank, ISSUE_MODE_##mode, feature,  \
        issue_##name##_pure_h, issue_##name##_pure_f, attr},
#define ISSUE_PAIR(A, B, label)
#define ISSUE_TRIPLE(A, B, C, label)
#include "issue_classes.def"
#undef ISSUE_CLASS
#undef ISSUE_PAIR
#undef ISSUE_TRIPLE
};

// One kernel array per mix.
#define ISSUE_PAIR_ENTRY(A, B, a, b)                                           \
    {                                                                          \
        {a, b, 0}, issue_##A##_##B##_##a##x##b##_il,                           \
            issue_##A##_##B##_##a##x##b##_bl                                   \
    }
#define ISSUE_TRIPLE_ENTRY(A, B, C, a, b, c)                                   \
    {                                                                          \
        {a, b, c}, issue_##A##_##B##_##C##_##a##x##b##x##c##_il, nullptr       \
    }
#define ISSUE_CLASS(name, instruction, unit, bank, mode, attr, feature)
#define ISSUE_PAIR(A, B, label)                                                \
    const cpufb::IssueMixKernel kMix_##A##_##B[] = {                           \
        ISSUE_RATIO_GRID(ISSUE_PAIR_ENTRY, A, B, ISSUE_COMMA)};
#define ISSUE_TRIPLE(A, B, C, label)                                           \
    const cpufb::IssueMixKernel kMix_##A##_##B##_##C[] = {                     \
        ISSUE_TRIPLE_GRID(ISSUE_TRIPLE_ENTRY, A, B, C, ISSUE_COMMA)};
#include "issue_classes.def"
#undef ISSUE_CLASS
#undef ISSUE_PAIR
#undef ISSUE_TRIPLE
#undef ISSUE_PAIR_ENTRY
#undef ISSUE_TRIPLE_ENTRY

const cpufb::IssueMix kIssueMixes[] = {
#define ISSUE_CLASS(name, instruction, unit, bank, mode, attr, feature)
#define ISSUE_PAIR(A, B, label)                                                \
    {label, {#A, #B, nullptr}, 2, kMix_##A##_##B,                              \
        sizeof(kMix_##A##_##B) / sizeof(kMix_##A##_##B[0])},
#define ISSUE_TRIPLE(A, B, C, label)                                           \
    {label, {#A, #B, #C}, 3, kMix_##A##_##B##_##C,                             \
        sizeof(kMix_##A##_##B##_##C) / sizeof(kMix_##A##_##B##_##C[0])},
#include "issue_classes.def"
#undef ISSUE_CLASS
#undef ISSUE_PAIR
#undef ISSUE_TRIPLE
};

} // namespace

#ifdef ISSUE_JIT_LAYOUT
// Run-time assembly: the per-class encoding tables _ISSUE_.S emits after the
// kernels (common/issue/issue_asm.h).
extern "C"
{
#define ISSUE_CLASS(name, instruction, unit, bank, mode, attr, feature)        \
    extern const unsigned char issue_enc_##name[];
#define ISSUE_PAIR(A, B, label)
#define ISSUE_TRIPLE(A, B, C, label)
#include "issue_classes.def"
#undef ISSUE_CLASS
#undef ISSUE_PAIR
#undef ISSUE_TRIPLE
}

namespace {

const unsigned char *const kIssueEncodings[] = {
#define ISSUE_CLASS(name, instruction, unit, bank, mode, attr, feature)        \
    issue_enc_##name,
#define ISSUE_PAIR(A, B, label)
#define ISSUE_TRIPLE(A, B, C, label)
#include "issue_classes.def"
#undef ISSUE_CLASS
#undef ISSUE_PAIR
#undef ISSUE_TRIPLE
};

const cpufb::IssueJitSpec kIssueJitSpec = {kIssueEncodings, ISSUE_JIT_TEMPLATES,
    ISSUE_JIT_LAYOUT};

} // namespace
#endif

const cpufb::IssueProbeInput &cpufb::issue_probe_input()
{
    static const IssueProbeInput input = {kIssueClasses,
        sizeof(kIssueClasses) / sizeof(kIssueClasses[0]), kIssueMixes,
        sizeof(kIssueMixes) / sizeof(kIssueMixes[0]), ISSUE_PURE_BODY,
        issue_feature_available,
#ifdef ISSUE_JIT_LAYOUT
        &kIssueJitSpec
#else
        nullptr
#endif
    };
    return input;
}
