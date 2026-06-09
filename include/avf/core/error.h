// Error model. Public APIs return `Result<T>` (see result.h); errors flow
// through Bus messages when raised inside the pipeline. Errors carry a code,
// a human-readable message, and an optional `cause` for chaining.
#pragma once

#include <memory>
#include <string>
#include <utility>

namespace avf {

enum class ErrorCode : int {
    Ok = 0,

    // Core domain
    Unknown        = 1,
    InvalidArgument,
    InvalidState,
    NotSupported,
    NotFound,
    AlreadyExists,
    OutOfMemory,
    Timeout,
    Cancelled,
    Internal,

    // Pipeline / negotiation
    NegotiationFailed = 100,
    CapsNotCompatible,
    LinkFailed,
    StateChangeFailed,
    FlowError,

    // I/O / transport
    IoFailed = 200,
    NetworkUnreachable,
    Disconnected,

    // Codec / format
    CodecError = 300,
    DecodeError,
    EncodeError,
    UnsupportedFormat,
};

class Error {
 public:
    Error() noexcept = default;
    Error(ErrorCode code, std::string message)
        : code_(code), message_(std::move(message)) {}
    Error(ErrorCode code, std::string message, std::shared_ptr<const Error> cause)
        : code_(code), message_(std::move(message)), cause_(std::move(cause)) {}

    [[nodiscard]] ErrorCode          code()    const noexcept { return code_; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    [[nodiscard]] const std::shared_ptr<const Error>& cause() const noexcept { return cause_; }

    [[nodiscard]] bool ok() const noexcept { return code_ == ErrorCode::Ok; }

 private:
    ErrorCode                    code_ = ErrorCode::Unknown;
    std::string                  message_;
    std::shared_ptr<const Error> cause_;
};

inline const char* to_string(ErrorCode code) noexcept {
    switch (code) {
        case ErrorCode::Ok:                 return "Ok";
        case ErrorCode::Unknown:            return "Unknown";
        case ErrorCode::InvalidArgument:    return "InvalidArgument";
        case ErrorCode::InvalidState:       return "InvalidState";
        case ErrorCode::NotSupported:       return "NotSupported";
        case ErrorCode::NotFound:           return "NotFound";
        case ErrorCode::AlreadyExists:      return "AlreadyExists";
        case ErrorCode::OutOfMemory:        return "OutOfMemory";
        case ErrorCode::Timeout:            return "Timeout";
        case ErrorCode::Cancelled:          return "Cancelled";
        case ErrorCode::Internal:           return "Internal";
        case ErrorCode::NegotiationFailed:  return "NegotiationFailed";
        case ErrorCode::CapsNotCompatible:  return "CapsNotCompatible";
        case ErrorCode::LinkFailed:         return "LinkFailed";
        case ErrorCode::StateChangeFailed:  return "StateChangeFailed";
        case ErrorCode::FlowError:          return "FlowError";
        case ErrorCode::IoFailed:           return "IoFailed";
        case ErrorCode::NetworkUnreachable: return "NetworkUnreachable";
        case ErrorCode::Disconnected:       return "Disconnected";
        case ErrorCode::CodecError:         return "CodecError";
        case ErrorCode::DecodeError:        return "DecodeError";
        case ErrorCode::EncodeError:        return "EncodeError";
        case ErrorCode::UnsupportedFormat:  return "UnsupportedFormat";
    }
    return "?";
}

}  // namespace avf
