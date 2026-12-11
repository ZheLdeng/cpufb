// ARM64 issue-probe kernel tables: only the runtime feature check is
// architecture-specific; the tables come from common/issue_kernel_tables.inc.

#include "issue/issue_kernels.hpp"

#if defined(__linux__) && !defined(__APPLE__)
#include "../runtime_features.hpp"
#endif

namespace {

bool issue_feature_available(const char *feature)
{
    if (feature == nullptr || feature[0] == '\0') return true;
#if defined(__linux__) && !defined(__APPLE__)
    return arm64_runtime_features().supports(feature);
#else
    // macOS: whatever the build detected on this machine is present.
    return true;
#endif
}

} // namespace

// Run-time assembly: the per-class encoding tables and the empty-body
// kernels arm64/asm/_ISSUE_.S emits after the kernels.
extern "C"
{
#define ISSUE_CLASS(name, instruction, unit, bank, mode, attr, feature)        \
    extern const uint32_t issue_enc_##name[32];
#define ISSUE_PAIR(A, B, label)
#define ISSUE_TRIPLE(A, B, C, label)
#include "issue_classes.def"
#undef ISSUE_CLASS
#undef ISSUE_PAIR
#undef ISSUE_TRIPLE
    void CPUFB_SYSV_ABI issue_tpl_normal(void *, int64_t);
#if defined(_SVE_) || defined(_SME_)
    void CPUFB_SYSV_ABI issue_tpl_normal_sve(void *, int64_t);
#endif
#ifdef _SME_
    void CPUFB_SYSV_ABI issue_tpl_streaming(void *, int64_t);
#endif
}

namespace {

const uint32_t *const kIssueEncodings[] = {
#define ISSUE_CLASS(name, instruction, unit, bank, mode, attr, feature)        \
    issue_enc_##name,
#define ISSUE_PAIR(A, B, label)
#define ISSUE_TRIPLE(A, B, C, label)
#include "issue_classes.def"
#undef ISSUE_CLASS
#undef ISSUE_PAIR
#undef ISSUE_TRIPLE
};

const cpufb::IssueJitSpec kIssueJitSpec = {kIssueEncodings, issue_tpl_normal,
#if defined(_SVE_) || defined(_SME_)
    issue_tpl_normal_sve,
#else
    nullptr,
#endif
#ifdef _SME_
    issue_tpl_streaming
#else
    nullptr
#endif
};

} // namespace

#define ISSUE_JIT_SPEC kIssueJitSpec
#include "issue/issue_kernel_tables.inc"
