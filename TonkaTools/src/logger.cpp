#include "logger.hpp"

#include <cstddef>

#include <algorithm>
#include <flat_map>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <Windows.h>

#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/callback_sink.h>
#include <spdlog/sinks/msvc_sink.h>

namespace {
    auto null_logger() -> std::shared_ptr<spdlog::logger> {
        static const auto &inst =
            *new std::shared_ptr<spdlog::logger>([]() -> std::shared_ptr<spdlog::logger> {
                auto l = std::make_shared<spdlog::logger>("null");
                l->set_level(spdlog::level::off);
                return l;
            }());
        return inst;
    }

    auto to_display_name(std::string_view raw) -> std::string {
        std::string name(raw);
        std::ranges::replace(name, '/', '.');
        std::ranges::replace(name, '\\', '.');
        return name;
    }

    void make_logger(std::string_view                 raw_name,
                     std::vector<spdlog::sink_ptr>   &sinks,
                     std::shared_ptr<spdlog::logger> &out) {
        const std::string name = to_display_name(raw_name);
        auto logger            = std::make_shared<spdlog::logger>(name, sinks.begin(), sinks.end());
        logger->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%n] [%l] %v");
        logger->set_level(spdlog::level::trace);
        logger->flush_on(spdlog::level::trace); // nothing is lost if the process exits abruptly
        spdlog::register_logger(logger);
        out = std::move(logger);
    }
} // namespace

struct log::Impl {
    std::vector<spdlog::sink_ptr>                                            sinks;
    std::mutex                                                               mutex;
    std::flat_map<std::string, std::shared_ptr<spdlog::logger>, std::less<>> loggers;
};

namespace {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wexit-time-destructors"
#pragma clang diagnostic ignored "-Wglobal-constructors"
    std::unique_ptr<class log> g_instance;
#pragma clang diagnostic pop
} // namespace

log::log(std::string_view path) : m(std::make_unique<Impl>()) {
    if (path.empty()) return;
    // One file, truncated on every launch: no rotated .1/.2/.3 copies piling up.
    const std::string p(path);
    try {
        m->sinks.push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(p, true));
    } catch (const spdlog::spdlog_ex &) { // NOLINT(bugprone-empty-catch)
        // The file is still held by a previous process; carry on with the debug sink only.
    }
    m->sinks.push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
}

log::~log() {
    try {
        for (const auto [_, logger] : m->loggers) {
            if (logger) {
                logger->flush();
            }
        }
        spdlog::shutdown();
    } catch (...) { // NOLINT(bugprone-empty-catch)
    }

    m->loggers.clear();
    m->sinks.clear();
}

void log::init(std::string_view path) {
    if (g_instance) {
        return;
    }
    g_instance = std::unique_ptr<log>(new class log(path));
}

void log::forward(void (*write)(const char *)) {
    if (g_instance || !write) return;
    auto instance = std::unique_ptr<log>(new class log(std::string_view{}));
    instance->m->sinks.push_back(std::make_shared<spdlog::sinks::callback_sink_mt>(
        [write](const spdlog::details::log_msg &message) {
            write(std::string(message.payload.data(),message.payload.size()).c_str());
        }));
    g_instance = std::move(instance);
}

void log::shutdown() {
    g_instance.reset();
}

auto log::get(std::string_view name) -> std::shared_ptr<spdlog::logger> {
    if (g_instance == nullptr) {
        return null_logger();
    }

    const std::scoped_lock<std::mutex> lock(g_instance->m->mutex);

    if (auto it = g_instance->m->loggers.find(name); it != g_instance->m->loggers.end()) {
        return it->second;
    }

    auto &slot = g_instance->m->loggers[std::string(name)];
    make_logger(name, g_instance->m->sinks, slot);
    return slot;
}
