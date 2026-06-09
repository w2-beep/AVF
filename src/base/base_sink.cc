#include "avf/base/base_sink.h"

namespace avf {

BaseSink::BaseSink(std::string name) : Element(std::move(name)) {
    sink_pad_ = add_pad("sink", PadDirection::Sink);
}

}  // namespace avf
