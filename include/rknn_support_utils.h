#pragma once

#include "detection_types.h"
#include "rknn_api.h"

#include <string>

namespace rknn_support {

bool parseCoreToken(const std::string& token, InferCoreNo& core);
const char* coreToString(InferCoreNo core);
bool coreToMask(InferCoreNo core, rknn_core_mask& mask, bool& should_set);

}  // namespace rknn_support
