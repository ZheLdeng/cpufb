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

// Run-time assembly: the empty-body kernels arm64/asm/_ISSUE_.S emits, per
// mode (normal, streaming) and attribute (SVE set-up), and its partition.
extern "C"
{
    void CPUFB_SYSV_ABI issue_tpl_0_0(void *, int64_t);
#if defined(_SVE_) || defined(_SME_)
    void CPUFB_SYSV_ABI issue_tpl_0_1(void *, int64_t);
#define ISSUE_TPL_0_1 issue_tpl_0_1
#else
#define ISSUE_TPL_0_1 nullptr
#endif
#ifdef _SME_
    void CPUFB_SYSV_ABI issue_tpl_1_1(void *, int64_t);
#define ISSUE_TPL_1_1 issue_tpl_1_1
#else
#define ISSUE_TPL_1_1 nullptr
#endif
}

#define ISSUE_JIT_TEMPLATES                                                    \
    {{issue_tpl_0_0, ISSUE_TPL_0_1, nullptr, nullptr},                         \
        {nullptr, ISSUE_TPL_1_1, nullptr, nullptr}}
// Vectors v8-v23 alone, general x9-x15/x19-x27 (16), ZA 4, ZA64 8; two vector
// classes v8-v23 and v24-v31; three v8, v16, v24, eight each.
#define ISSUE_JIT_LAYOUT                                                       \
    {8, 16, 16, 4, 8, 8, 16, 24, 8, {8, 16, 24}, {8, 8, 8}}
#include "issue/issue_kernel_tables.inc"
