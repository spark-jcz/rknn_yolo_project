#include "rknn_support_utils.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
        std::exit(1);
    }
}

void requireCore(const char* token, InferCoreNo expected, rknn_core_mask expected_mask) {
    InferCoreNo core = InferCoreNo::AUTO;
    rknn_core_mask mask = RKNN_NPU_CORE_AUTO;
    bool should_set = false;
    require(rknn_support::parseCoreToken(token, core), "core token should parse");
    require(core == expected, "parsed core does not match expected core");
    require(std::string(rknn_support::coreToString(core)) == token,
            "core should round-trip to its canonical token");
    require(rknn_support::coreToMask(core, mask, should_set), "core should map to an RKNN mask");
    require(mask == expected_mask, "RKNN mask does not match expected mask");
    require(should_set == (expected != InferCoreNo::AUTO), "unexpected core-mask set flag");
}

}  // namespace

int main() {
    requireCore("0", InferCoreNo::CORE_0, RKNN_NPU_CORE_0);
    requireCore("1", InferCoreNo::CORE_1, RKNN_NPU_CORE_1);
    requireCore("2", InferCoreNo::CORE_2, RKNN_NPU_CORE_2);
    requireCore("0+1", InferCoreNo::CORE_0_1, RKNN_NPU_CORE_0_1);
    requireCore("0+1+2", InferCoreNo::CORE_0_1_2, RKNN_NPU_CORE_0_1_2);
    requireCore("auto", InferCoreNo::AUTO, RKNN_NPU_CORE_AUTO);

    InferCoreNo invalid = InferCoreNo::AUTO;
    require(!rknn_support::parseCoreToken("0+2", invalid), "unsupported 0+2 must be rejected");
    require(!rknn_support::parseCoreToken("3", invalid), "unknown core must be rejected");

    std::cout << "rknn_yolo_support_tests passed" << std::endl;
    return 0;
}
