#include "rknn_support_utils.h"

namespace rknn_support {

bool parseCoreToken(const std::string& token, InferCoreNo& core) {
    if (token == "0") {
        core = InferCoreNo::CORE_0;
    } else if (token == "1") {
        core = InferCoreNo::CORE_1;
    } else if (token == "2") {
        core = InferCoreNo::CORE_2;
    } else if (token == "0+1") {
        core = InferCoreNo::CORE_0_1;
    } else if (token == "0+1+2") {
        core = InferCoreNo::CORE_0_1_2;
    } else if (token == "auto" || token == "AUTO") {
        core = InferCoreNo::AUTO;
    } else {
        return false;
    }
    return true;
}

const char* coreToString(InferCoreNo core) {
    switch (core) {
        case InferCoreNo::CORE_0: return "0";
        case InferCoreNo::CORE_1: return "1";
        case InferCoreNo::CORE_2: return "2";
        case InferCoreNo::CORE_0_1: return "0+1";
        case InferCoreNo::CORE_0_1_2: return "0+1+2";
        case InferCoreNo::AUTO:
        default: return "auto";
    }
}

bool coreToMask(InferCoreNo core, rknn_core_mask& mask, bool& should_set) {
    should_set = core != InferCoreNo::AUTO;
    switch (core) {
        case InferCoreNo::CORE_0:
            mask = RKNN_NPU_CORE_0;
            return true;
        case InferCoreNo::CORE_1:
            mask = RKNN_NPU_CORE_1;
            return true;
        case InferCoreNo::CORE_2:
            mask = RKNN_NPU_CORE_2;
            return true;
        case InferCoreNo::CORE_0_1:
            mask = RKNN_NPU_CORE_0_1;
            return true;
        case InferCoreNo::CORE_0_1_2:
            mask = RKNN_NPU_CORE_0_1_2;
            return true;
        case InferCoreNo::AUTO:
            mask = RKNN_NPU_CORE_AUTO;
            return true;
        default:
            return false;
    }
}

}  // namespace rknn_support
