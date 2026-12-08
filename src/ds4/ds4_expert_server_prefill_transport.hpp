#pragma once

#include "ds4_expert_server_cache_link.hpp"
#include "ds4_expert_server_client.hpp"
#include "ds4_expert_server_prefill_admission.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace maya::ds4::expert_server_prefill {

using usb_clock = expert_server::Clock;

constexpr int layer_row_limit = 256;
constexpr int frame_rows = expert_server::Worker::max_rows;
constexpr int dimension = expert_server::Worker::dimension;

struct RowList {
    int count = 0;
    int original[layer_row_limit]{};
};

struct Frame {
    std::vector<expert_server::Worker::Pick> picks;
    std::vector<int> input_rows; // offsets in the packed activation array
};

struct Work {
    Admission admission;
    RowList rows;
    std::vector<uint8_t> skip;
    std::vector<Frame> frames;
    std::vector<float> activation;
    std::shared_ptr<float> pinned_activation;
    const float* activation_data() const {
        return pinned_activation ? pinned_activation.get() : activation.data();
    }
};

struct Reply {
    bool ok = false;
    std::vector<float> values;
    int frames = 0;
    int64_t service_us = 0;
};

struct Job {
    std::array<int,2> first_cancellable{-1,-1};
    int arrived = 0;
    int departed = 0;
    bool planned = false;
    Work work;
    std::shared_future<Reply> remote;
};

class Accelerator {
public:
    static bool enabled() {
        const char* peer = expert_server::env("MAYA_DS4_EXPERT_SERVER_PP_PEER");
        return peer && *peer;
    }

    void set_metrics(expert_server::LinkMetrics& metrics) { worker_.set_metrics(metrics); }

    bool available(char mode = 'P') {
        const std::unique_lock lock(wire_mutex_, std::try_to_lock);
        if (!lock.owns_lock()) return false;
        if (!attempted_) {
            attempted_ = true;
            (void)worker_.open(expert_server::env("MAYA_DS4_EXPERT_SERVER_PP_PEER"),
                               expert_server::env("MAYA_DS4_EXPERT_SERVER_PP_PORT"),
                               expert_server::env("MAYA_DS4_EXPERT_SERVER_PP_MAP"), "MAYA_DS4_EXPERT_SERVER_PP_TIMEOUT_US", mode);
            // (the expert cache: the decode and prefill connections share one slot table)
            if (auto* cache = expert_server::CacheManager::get(); cache && mode == 'P') cache->attach(worker_);
        } else {
            worker_.refresh();
        }
        return worker_.available();
    }

    int slot(int layer, int expert) {
        const std::unique_lock lock(wire_mutex_, std::try_to_lock);
        return lock.owns_lock() ? worker_.slot(layer, expert) : -1;
    }

    std::shared_ptr<Job> arrive(uint64_t key, int rank, int first_cancellable) {
        std::unique_lock lock(mutex_);
        auto& slot = pending_[key];
        if (!slot) slot = std::make_shared<Job>();
        auto job = slot;
        job->first_cancellable[rank] = first_cancellable;
        ++job->arrived;
        ready_.notify_all();
        if (!ready_.wait_for(lock, std::chrono::seconds(20), [&] {
                return rank == 0 ? job->arrived == 2 : job->planned;
            })) return {};
        return job;
    }

    void publish(const std::shared_ptr<Job>& job) {
        if (!job->work.frames.empty()) {
            // Bounded by the number of frames admitted and the per-frame timeout.
            job->remote = std::async(std::launch::async, [this, work = &job->work] {
                const auto begin = usb_clock::now();
                Reply reply;
                const std::unique_lock lock(wire_mutex_, std::try_to_lock);
                if (!lock.owns_lock()) return reply;
                reply.values.reserve(size_t(work->rows.count) * dimension);
                for (const auto& frame : work->frames) {
                    std::vector<float> result;
                    if (!worker_.begin(++sequence_, frame.picks, frame.input_rows,
                                       work->activation_data(), dimension) ||
                        !worker_.finish(result)) break;
                    ++reply.frames;
                    reply.values.insert(reply.values.end(), result.begin(), result.end());
                }
                reply.ok = reply.frames == static_cast<int>(work->frames.size());
                reply.service_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    usb_clock::now() - begin).count();
                return reply;
            }).share();
        }
        {
            std::lock_guard lock(mutex_);
            job->planned = true;
        }
        ready_.notify_all();
    }

    void depart(uint64_t key, const std::shared_ptr<Job>& job) {
        std::lock_guard lock(mutex_);
        if (++job->departed == 2) pending_.erase(key);
    }

private:
    std::mutex mutex_;
    std::condition_variable ready_;
    std::mutex wire_mutex_;
    expert_server::Worker worker_;
    bool attempted_ = false;
    uint32_t sequence_ = 0;
    std::map<uint64_t,std::shared_ptr<Job>> pending_;
};

}  // namespace maya::ds4::expert_server_prefill
