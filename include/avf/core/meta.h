// Meta — pluggable metadata attached to a Buffer. Each meta type registers a
// MetaInfo describing its size, init/free callbacks, and how to transform it
// when buffers are copied or split.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace avf {

class Buffer;
struct MetaInfo;

struct Meta {
    const MetaInfo* info = nullptr;

    virtual ~Meta() = default;
};

struct MetaInfo {
    std::string                       name;
    uint32_t                          api  = 0;
    size_t                            size = sizeof(Meta);
    std::function<bool(Meta*, Buffer*)> init_fn;
    std::function<void(Meta*, Buffer*)> free_fn;
};

uint32_t register_meta_api(const std::string& name);

}  // namespace avf
