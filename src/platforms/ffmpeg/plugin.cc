#include "avf/platforms/ffmpeg/plugin.h"

#include "avf/platforms/ffmpeg/ffmpeg_demux.h"
#include "avf/system/registry.h"

namespace avf {
namespace ffmpeg {

namespace {

template <typename T>
ElementFactoryFn make_factory() {
    return [](std::string instance_name) -> ElementPtr {
        return std::make_shared<T>(std::move(instance_name));
    };
}

}  // namespace

Result<void> register_all_factories() {
    ElementFactoryEntry demux{
        "ffmpeg.demux",
        "Codec/Demuxer",
        "Universal container demuxer (libavformat)",
        make_factory<FfmpegDemux>()};
    (void)Registry::instance().register_element_factory(std::move(demux));
    return ok();
}

}  // namespace ffmpeg
}  // namespace avf
