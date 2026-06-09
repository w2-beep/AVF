// PluginLoader — loads shared library plugins and invokes their
// `avf_plugin_entry()` symbol to populate the Registry.
//
// Skeleton declaration only. The first concrete plugin will exercise this.
#pragma once

#include <string>
#include <vector>

#include "avf/core/result.h"

namespace avf {

struct PluginDesc {
    const char*  name        = nullptr;
    const char*  version     = nullptr;
    const char*  license     = nullptr;
    const char*  description = nullptr;
    bool       (*register_fn)() = nullptr;
};

using PluginEntryFn = const PluginDesc* (*)();

class PluginLoader {
 public:
    Result<void> load(const std::string& shared_object_path);
    Result<void> load_directory(const std::string& dir);

    [[nodiscard]] const std::vector<std::string>& loaded_paths() const noexcept { return loaded_; }

 private:
    std::vector<std::string> loaded_;
};

}  // namespace avf
