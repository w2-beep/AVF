#include "avf/core/file_sink.h"
#include "avf/core/logger.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string tmp_path(const std::string& name) {
    // gtest's TestInfo gives us a unique-per-test name, so two tests don't
    // collide if run in parallel via ctest.
    const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
    std::string dir  = ::testing::TempDir();
    std::string base = info ? std::string(info->test_case_name()) + "_" +
                                  info->name() + "_" + name
                            : name;
    return dir + "/avf_filesink_" + base + ".log";
}

void log_one(avf::FileSink& sink, avf::LogLevel level, const char* cat,
             const std::string& msg) {
    avf::LogRecord rec{level, cat, __FILE__, __LINE__, __func__, msg};
    sink(rec);
}

void cleanup(const std::string& path, int max_files = 8) {
    std::remove(path.c_str());
    for (int i = 1; i <= max_files; ++i) {
        std::remove((path + "." + std::to_string(i)).c_str());
    }
}

}  // namespace

TEST(FileSink, SyncWritesAreObservableImmediately) {
    const auto path = tmp_path("sync");
    cleanup(path);

    avf::FileSinkOptions opts;
    opts.path  = path;
    opts.async = false;
    opts.flush_each = true;

    avf::FileSink sink(opts);
    log_one(sink, avf::LogLevel::Info, "cat", "hello-sync");

    const std::string content = read_file(path);
    EXPECT_NE(content.find("hello-sync"), std::string::npos);
    EXPECT_NE(content.find("[INFO ]"),    std::string::npos);
    EXPECT_NE(content.find("[cat]"),      std::string::npos);

    cleanup(path);
}

TEST(FileSink, AsyncWritesEventuallyFlushed) {
    const auto path = tmp_path("async");
    cleanup(path);

    avf::FileSinkOptions opts;
    opts.path  = path;
    opts.async = true;

    avf::FileSink sink(opts);
    for (int i = 0; i < 100; ++i) {
        log_one(sink, avf::LogLevel::Debug, "async", "row-" + std::to_string(i));
    }
    sink.flush();

    const std::string content = read_file(path);
    EXPECT_NE(content.find("row-0"),  std::string::npos);
    EXPECT_NE(content.find("row-99"), std::string::npos);
    EXPECT_EQ(sink.dropped_records(), 0u);

    cleanup(path);
}

TEST(FileSink, SizeBasedRotationKeepsBackups) {
    const auto path = tmp_path("rotate");
    cleanup(path);

    avf::FileSinkOptions opts;
    opts.path           = path;
    opts.async          = false;        // deterministic write ordering
    opts.flush_each     = true;
    opts.max_size_bytes = 200;          // tiny rotation threshold
    opts.max_files      = 2;            // keep .1 and .2

    {
        avf::FileSink sink(opts);
        // Each line is ~80 bytes after timestamp/header → ≥3 rotations.
        for (int i = 0; i < 30; ++i) {
            log_one(sink, avf::LogLevel::Info, "rot",
                    "line-pad-pad-pad-pad-pad-pad-" + std::to_string(i));
        }
        sink.flush();
    }

    EXPECT_TRUE(std::ifstream(path).good());
    EXPECT_TRUE(std::ifstream(path + ".1").good());
    EXPECT_TRUE(std::ifstream(path + ".2").good());
    // .3 must NOT exist — max_files=2.
    EXPECT_FALSE(std::ifstream(path + ".3").good());

    cleanup(path);
}

TEST(FileSink, BoundedQueueDropsAndReports) {
    const auto path = tmp_path("drop");
    cleanup(path);

    avf::FileSinkOptions opts;
    opts.path           = path;
    opts.async          = true;
    opts.queue_capacity = 1;            // minimal — every burst overflows
    opts.flush_each     = true;         // worker fsync'es each record → slow drain

    avf::FileSink sink(opts);
    // Large payload + many records gives the producer many opportunities
    // to find the queue full and drop.
    const std::string payload(512, 'x');
    for (int i = 0; i < 5000; ++i) {
        log_one(sink, avf::LogLevel::Info, "drop", payload);
    }
    sink.flush();
    EXPECT_GT(sink.dropped_records(), 0u);

    cleanup(path);
}

TEST(FileSink, MultiSinkFansOut) {
    const auto path = tmp_path("multi");
    cleanup(path);

    avf::FileSinkOptions opts;
    opts.path       = path;
    opts.async      = false;
    opts.flush_each = true;

    auto file_sink = std::make_shared<avf::FileSink>(opts);

    int counter = 0;
    avf::Logger::Sink counting = [&counter](const avf::LogRecord&) { ++counter; };

    auto multi = avf::make_multi_sink(
        {avf::FileSink::as_sink(file_sink), counting});

    avf::LogRecord rec{avf::LogLevel::Warn, "multi", __FILE__, __LINE__,
                       __func__, "fan-out-msg"};
    multi(rec);

    EXPECT_EQ(counter, 1);
    const std::string content = read_file(path);
    EXPECT_NE(content.find("fan-out-msg"), std::string::npos);
    EXPECT_NE(content.find("[WARN ]"),     std::string::npos);

    cleanup(path);
}

TEST(FileSink, InstallReplacesLoggerSink) {
    const auto path = tmp_path("install");
    cleanup(path);

    // Save and restore the global sink so we don't disturb other tests.
    auto& logger = avf::Logger::instance();
    logger.set_level(avf::LogLevel::Trace);

    avf::FileSinkOptions opts;
    opts.path       = path;
    opts.async      = false;
    opts.flush_each = true;

    auto fs = avf::install_file_sink(opts, /*also_stderr=*/false);
    AVF_INFO("install-test", "installer-works %d", 42);

    const std::string content = read_file(path);
    EXPECT_NE(content.find("installer-works 42"), std::string::npos);

    // Restore default-ish sink for downstream tests.
    logger.set_sink([](const avf::LogRecord&) {});

    cleanup(path);
}
