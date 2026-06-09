// FileSink — Logger sink that writes to a rotating file.
//
// Typical use at app start-up:
//   FileSinkOptions opts;
//   opts.path           = "/sdcard/Android/data/com.foo/files/avf.log";
//   opts.max_size_bytes = 8 * 1024 * 1024;   // 8 MiB per file
//   opts.max_files      = 4;                 // keep avf.log.1 .. avf.log.4
//   avf::install_file_sink(opts, /*also_stderr=*/true);
//
// All existing AVF_LOG / AVF_INFO / AVF_ERROR call sites then automatically
// fan out to the configured destinations.
#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "avf/core/logger.h"

namespace avf {

struct FileSinkOptions {
    // Absolute or working-dir-relative path of the active log file.
    std::string path;

    // Rotation: when the active file would grow past `max_size_bytes`,
    // rename "path" → "path.1" → "path.2" … and drop the oldest backup
    // beyond `max_files`. `max_files` is the number of *backup* files
    // kept (the active file is always present in addition). Set
    // max_size_bytes=0 to disable rotation. max_files=0 means
    // "no backups; just truncate on rotation".
    std::size_t max_size_bytes = 8u * 1024u * 1024u;
    int         max_files      = 4;

    // When true (default), records are pushed to an internal queue and
    // written by a dedicated worker thread, so the calling thread never
    // blocks on disk I/O. When false the sink writes synchronously under a
    // mutex (useful for crash-time diagnostics).
    bool        async          = true;

    // Bounded queue for async mode. When the queue is full new records are
    // dropped (count exposed via `dropped_records()`); use a large enough
    // value that bursts smooth out. 0 disables the upper bound — beware
    // unbounded memory growth if writes can't keep up.
    std::size_t queue_capacity = 8192;

    // Call fflush() after each record. Off by default (worker calls fflush
    // once it drains a batch); enable for crash-resilient logging.
    bool        flush_each     = false;
};

class FileSink {
 public:
    explicit FileSink(FileSinkOptions opts);
    ~FileSink();

    FileSink(const FileSink&)            = delete;
    FileSink& operator=(const FileSink&) = delete;

    // Sink entry. Safe to call from any thread.
    void operator()(const LogRecord& rec);

    // Force flush of buffered data. For the async backend this blocks
    // until the worker has drained everything it currently holds.
    void flush();

    // Stats — useful for HUD / self-monitoring.
    [[nodiscard]] std::size_t dropped_records() const noexcept;

    // Returns a Logger::Sink lambda that holds a shared reference to this
    // FileSink instance. Convenient when installing into Logger:
    //   auto fs = std::make_shared<FileSink>(opts);
    //   Logger::instance().set_sink(fs->as_sink());
    static Logger::Sink as_sink(std::shared_ptr<FileSink> self);

 private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Fan-out helper: dispatches each record to every sink in order. Safe to
// pass `nullptr` entries — they are skipped.
Logger::Sink make_multi_sink(std::vector<Logger::Sink> sinks);

// One-shot installer. Replaces the active Logger sink with a FileSink
// (optionally tee'd with stderr). Returns the FileSink instance so the
// caller can query stats / force-flush.
std::shared_ptr<FileSink> install_file_sink(const FileSinkOptions& opts,
                                            bool also_stderr = true);

}  // namespace avf
