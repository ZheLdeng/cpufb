// x86-64 issue-probe kernel tables: the CPUID feature check and the run-time
// assembly templates are architecture-specific; the tables come from
// common/issue_kernel_tables.inc.

#include "issue/issue_kernels.hpp"

#include <cstring>

#ifdef __linux__
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "../runtime_features.h"
#include "sys/calling_convention.hpp"

namespace {

// AMX tile data needs the kernel's permission once per process.
bool amx_permitted()
{
#ifdef __linux__
    static const bool permitted =
        syscall(SYS_arch_prctl, 0x1023 /* ARCH_REQ_XCOMP_PERM */,
            18 /* XFEATURE_XTILEDATA */) == 0;
    return permitted;
#else
    return false;
#endif
}

bool issue_feature_available(const char *feature)
{
    if (feature == nullptr || feature[0] == '\0') return true;
    static const struct cpufb_x86_runtime_features features =
        cpufb_x86_detect_runtime_features();
    if (std::strcmp(feature, "avx") == 0) return features.avx != 0;
    if (std::strcmp(feature, "fma") == 0) return features.fma != 0;
    if (std::strcmp(feature, "avx512f") == 0) return features.avx512f != 0;
    if (std::strcmp(feature, "avx512_vnni") == 0) return features.avx512_vnni != 0;
    if (std::strcmp(feature, "amx_bf16") == 0)
        return features.amx_bf16 != 0 && amx_permitted();
    if (std::strcmp(feature, "amx_int8") == 0)
        return features.amx_int8 != 0 && amx_permitted();
    return false;
}

} // namespace

// Run-time assembly: the empty-body kernels x64/asm/_ISSUE_.S emits, per
// set-up (xmm, ymm, zmm, zmm with AMX tiles), and its partition.
extern "C"
{
    void CPUFB_SYSV_ABI issue_tpl_0_0(void *, int64_t);
    void CPUFB_SYSV_ABI issue_tpl_0_1(void *, int64_t);
    void CPUFB_SYSV_ABI issue_tpl_0_2(void *, int64_t);
#if (defined(_AMX_BF16_) || defined(_AMX_INT8_)) && defined(__linux__)
    void CPUFB_SYSV_ABI issue_tpl_0_3(void *, int64_t);
#define ISSUE_TPL_0_3 issue_tpl_0_3
#else
#define ISSUE_TPL_0_3 nullptr
#endif
}

#define ISSUE_JIT_TEMPLATES                                                    \
    {{issue_tpl_0_0, issue_tpl_0_1, issue_tpl_0_2, ISSUE_TPL_0_3},             \
        {nullptr, nullptr, nullptr, nullptr}}
// Vectors 0-15 alone, eight general registers, tiles tmm0-tmm3; two vector
// classes 8-15 and 0-7; three 0-7, 8-11, 12-15.
#define ISSUE_JIT_LAYOUT                                                       \
    {0, 16, 8, 4, 8, 8, 8, 0, 8, {0, 8, 12}, {8, 4, 4}}
#include "issue/issue_kernel_tables.inc"
