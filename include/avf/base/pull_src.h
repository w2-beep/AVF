// PullSrc — passive source. Downstream pulls buffers via `fill()` from the
// src pad's task loop. Useful for files and memory-backed inputs.
#pragma once

#include "avf/base/base_src.h"

namespace avf {

class PullSrc : public BaseSrc {
 public:
    explicit PullSrc(std::string name);

 protected:
    // Subclass must implement BaseSrc::fill().
};

}  // namespace avf
