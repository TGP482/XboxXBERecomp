#pragma once
#include <cstdint>

namespace dsound {

// a host stream that took a packet since it went quiet and is not paused, for hooks replacing library internals
bool StreamPlaying(uint32_t stream);

}  // namespace dsound
