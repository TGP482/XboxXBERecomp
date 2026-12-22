#pragma once
#include <mutex>

#include "gpu/state.h"

namespace d3d {

gpu::State& State();
std::recursive_mutex& Lock();
// n values for the render hooks' Command, reached in order with the draws made before and after
void Post(uint32_t id, const float* p = nullptr, uint32_t n = 0);

}  // namespace d3d
