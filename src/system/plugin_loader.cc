#include "avf/system/plugin_loader.h"

namespace avf {

Result<void> PluginLoader::load(const std::string& /*path*/) {
    return fail(ErrorCode::NotSupported, "plugin loading not implemented in skeleton");
}

Result<void> PluginLoader::load_directory(const std::string& /*dir*/) {
    return fail(ErrorCode::NotSupported, "plugin loading not implemented in skeleton");
}

}  // namespace avf
