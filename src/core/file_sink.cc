#include "avf/core/file_sink.h"

#include <sys/stat.h>
#include <sys/types.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace avf {

namespace {

const char* level_label(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO ";
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
        case LogLevel::Off:   return "OFF  ";
    }
    return "?    ";
}

// Format an absolute timestamp "YYYY-MM-DD HH:MM:SS.mmm". Thread-safe (uses
// localtime_r on POSIX; the Android NDK and macOS libc both ship it).
std::string format_timestamp() {
    using namespace std::chrono;
    const auto now    = system_clock::now();
    const auto secs   = time_point_cast<seconds>(now);
    const auto ms_int = duration_cast<milliseconds>(now - secs).count();

    std::time_t tt = system_clock::to_time_t(secs);
    std::tm     tm_buf{};
    ::localtime_r(&tt, &tm_buf);

    char out[32];
    std::snprintf(out, sizeof(out),
                  "%04d-%02d-%02d %02d:%02d:%02d.%03lld",
                  tm_buf.tm_year + 1900, tm_buf.tm_mon + 1, tm_buf.tm_mday,
                  tm_buf.tm_hour,        tm_buf.tm_min,     tm_buf.tm_sec,
                  static_cast<long long>(ms_int));
    return std::string(out);
}

// Render a LogRecord to "ts [LVL][cat] message\n". Done in the calling
// thread for async mode so the worker only writes pre-baked strings (and
// the LogRecord's const char* pointers don't need to outlive the queue
// entry).
// Compiler-supplied __FILE__ tends to be an absolute build-time path which
// blows up log line width. Trim to basename for human-readable logs.
const char* short_file(const char* path) noexcept {
    if (!path) return "?";
    const char* slash = std::strrchr(path, '/');
    return slash ? slash + 1 : path;
}

std::string render(const LogRecord& rec) {
    char line_buf[16];
    std::snprintf(line_buf, sizeof(line_buf), "%d", rec.line);

    std::string out;
    out.reserve(rec.message.size() + 96);
    out.append(format_timestamp());
    out.append(" [");
    out.append(level_label(rec.level));
    out.append("][");
    out.append(rec.category ? rec.category : "-");
    out.append("][");
    out.append(short_file(rec.file));
    out.push_back(':');
    out.append(line_buf);
    out.append("] ");
    out.append(rec.message);
    out.push_back('\n');
    return out;
}

// Best-effort `mkdir -p` for the parent directory of `path`. POSIX-only;
// FileSink currently ships on Android / Linux / macOS. Failures are silent —
// the upcoming fopen() will surface the real reason if it still can't write.
void ensure_parent_dirs(const std::string& path) {
    if (path.empty()) return;
    const auto last = path.find_last_of('/');
    if (last == std::string::npos || last == 0) return;
    const std::string dir = path.substr(0, last);
    std::size_t pos = 1;  // skip leading '/'
    while (pos <= dir.size()) {
        const auto next = dir.find('/', pos);
        const std::string sub = dir.substr(0, (next == std::string::npos)
                                                 ? dir.size() : next);
        if (!sub.empty()) {
            ::mkdir(sub.c_str(), 0775);  // ignore EEXIST and other errors
        }
        if (next == std::string::npos) break;
        pos = next + 1;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// Impl
// ---------------------------------------------------------------------------
struct FileSink::Impl {
    FileSinkOptions opts;

    // File state. Guarded by io_mu_ in sync mode; only touched by the
    // worker thread in async mode (the worker is single, so no lock).
    std::FILE*  fp           = nullptr;
    std::size_t current_size = 0;

    // Async machinery. ready_mu_ guards `queue` and `stop_requested`;
    // batch_done_cv signals back to flush()'s caller.
    bool                          async_mode = false;
    std::thread                   worker;
    std::mutex                    ready_mu;
    std::condition_variable       ready_cv;
    std::condition_variable       batch_done_cv;
    std::deque<std::string>       queue;
    bool                          stop_requested = false;
    bool                          worker_idle    = true;
    std::atomic<std::size_t>      dropped{0};

    // Sync-mode write mutex (also used by flush()/dtor in async mode when
    // the worker isn't running yet / has already exited).
    std::mutex io_mu;

    // ---- file open / rotation ----------------------------------------
    bool open_file() {
        ensure_parent_dirs(opts.path);
        fp = std::fopen(opts.path.c_str(), "ab");
        if (!fp) return false;
        // Probe current size for the rotation check.
        std::fseek(fp, 0, SEEK_END);
        const long pos = std::ftell(fp);
        current_size = (pos > 0) ? static_cast<std::size_t>(pos) : 0;
        std::setvbuf(fp, nullptr, _IOFBF, 4096);
        return true;
    }

    void close_file() noexcept {
        if (fp) {
            std::fflush(fp);
            std::fclose(fp);
            fp = nullptr;
        }
    }

    // Rotation policy: `max_files` is the number of *backup* files kept
    // (path.1 .. path.N); the active file (path) is always present in
    // addition. max_files <= 0 means "no backups, just truncate".
    //
    // Called inside the writer thread (async) or under io_mu (sync), so no
    // further locking is needed here.
    void rotate_files() {
        close_file();

        const int keep = opts.max_files;
        if (keep <= 0) {
            std::remove(opts.path.c_str());
        } else {
            // Drop the oldest backup if it exists.
            std::string oldest = opts.path + "." + std::to_string(keep);
            std::remove(oldest.c_str());

            // Shift remaining backups up by one (path.k → path.k+1).
            for (int k = keep - 1; k >= 1; --k) {
                std::string from = opts.path + "." + std::to_string(k);
                std::string to   = opts.path + "." + std::to_string(k + 1);
                std::rename(from.c_str(), to.c_str());
            }
            // Active → path.1.
            std::rename(opts.path.c_str(), (opts.path + ".1").c_str());
        }

        open_file();
        current_size = 0;
    }

    // Returns false if the file isn't open and couldn't be re-opened.
    bool write_record_locked(const std::string& rendered) {
        if (!fp) {
            if (!open_file()) return false;
        }
        if (opts.max_size_bytes > 0 &&
            current_size + rendered.size() > opts.max_size_bytes) {
            rotate_files();
            if (!fp) return false;
        }

        const std::size_t written = std::fwrite(rendered.data(), 1,
                                                rendered.size(), fp);
        current_size += written;
        if (opts.flush_each) std::fflush(fp);
        return written == rendered.size();
    }

    // ---- async worker ------------------------------------------------
    void worker_main() {
        for (;;) {
            std::deque<std::string> batch;
            {
                std::unique_lock<std::mutex> lk(ready_mu);
                worker_idle = true;
                batch_done_cv.notify_all();
                ready_cv.wait(lk, [this] {
                    return stop_requested || !queue.empty();
                });
                worker_idle = false;
                batch.swap(queue);
                if (batch.empty() && stop_requested) return;
            }

            std::lock_guard<std::mutex> io_lk(io_mu);
            for (auto& rendered : batch) {
                write_record_locked(rendered);
            }
            if (fp && !opts.flush_each) std::fflush(fp);
        }
    }
};

// ---------------------------------------------------------------------------
// FileSink
// ---------------------------------------------------------------------------
FileSink::FileSink(FileSinkOptions opts)
    : impl_(std::make_unique<Impl>()) {
    impl_->opts       = std::move(opts);
    impl_->async_mode = impl_->opts.async;

    // Best-effort open; if the file can't be opened now (e.g. directory
    // doesn't exist yet) the next write attempt will try again.
    {
        std::lock_guard<std::mutex> lk(impl_->io_mu);
        impl_->open_file();
    }

    if (impl_->async_mode) {
        impl_->worker = std::thread([this] { impl_->worker_main(); });
    }
}

FileSink::~FileSink() {
    if (!impl_) return;

    if (impl_->async_mode) {
        {
            std::lock_guard<std::mutex> lk(impl_->ready_mu);
            impl_->stop_requested = true;
        }
        impl_->ready_cv.notify_all();
        if (impl_->worker.joinable()) impl_->worker.join();
    }

    std::lock_guard<std::mutex> lk(impl_->io_mu);
    impl_->close_file();
}

void FileSink::operator()(const LogRecord& rec) {
    std::string rendered = render(rec);

    if (!impl_->async_mode) {
        std::lock_guard<std::mutex> lk(impl_->io_mu);
        impl_->write_record_locked(rendered);
        return;
    }

    {
        std::lock_guard<std::mutex> lk(impl_->ready_mu);
        if (impl_->stop_requested) return;
        if (impl_->opts.queue_capacity > 0 &&
            impl_->queue.size() >= impl_->opts.queue_capacity) {
            impl_->dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        impl_->queue.push_back(std::move(rendered));
    }
    impl_->ready_cv.notify_one();
}

void FileSink::flush() {
    if (impl_->async_mode) {
        // Wait until the worker drains everything it currently holds and
        // signals idle. Note: records posted after we take this snapshot
        // are not awaited — that matches stdlib flush() semantics.
        std::unique_lock<std::mutex> lk(impl_->ready_mu);
        impl_->batch_done_cv.wait(lk, [this] {
            return impl_->queue.empty() && impl_->worker_idle;
        });
    }
    std::lock_guard<std::mutex> lk(impl_->io_mu);
    if (impl_->fp) std::fflush(impl_->fp);
}

std::size_t FileSink::dropped_records() const noexcept {
    return impl_->dropped.load(std::memory_order_relaxed);
}

Logger::Sink FileSink::as_sink(std::shared_ptr<FileSink> self) {
    return [self](const LogRecord& rec) { (*self)(rec); };
}

// ---------------------------------------------------------------------------
// Multi-sink + installer
// ---------------------------------------------------------------------------
Logger::Sink make_multi_sink(std::vector<Logger::Sink> sinks) {
    return [sinks = std::move(sinks)](const LogRecord& rec) {
        for (const auto& s : sinks) {
            if (s) s(rec);
        }
    };
}

namespace {

void stderr_sink(const LogRecord& rec) {
    static std::mutex mu;
    std::lock_guard<std::mutex> lk(mu);
    std::fprintf(stderr, "[%s][%s] %s\n",
                 level_label(rec.level),
                 rec.category ? rec.category : "-",
                 rec.message.c_str());
}

}  // namespace

std::shared_ptr<FileSink> install_file_sink(const FileSinkOptions& opts,
                                            bool also_stderr) {
    auto fs = std::make_shared<FileSink>(opts);
    auto file = FileSink::as_sink(fs);

    if (also_stderr) {
        Logger::instance().set_sink(make_multi_sink({&stderr_sink, file}));
    } else {
        Logger::instance().set_sink(file);
    }
    return fs;
}

}  // namespace avf
