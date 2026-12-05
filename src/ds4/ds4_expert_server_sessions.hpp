#pragma once

#include "ds4_expert_server_client.hpp"

#ifdef __linux__
#include <condition_variable>
#include <memory>
#include <mutex>

namespace maya::ds4::expert_server {

// The accept loop can revoke a silent session without waiting on the GPU.
// Only the consumer uses the expert buffers, so GPU work stays serialized.
class Sessions {
public:
    void submit(Socket socket) {
        auto peer = std::make_shared<Socket>(std::move(socket));
        {
            std::lock_guard lock(mutex_);
            if (stopped_) return;
            if (active_) shutdown(active_->get(), SHUT_RDWR);
            pending_ = std::move(peer);
        }
        ready_.notify_one();
    }

    std::shared_ptr<Socket> next() {
        std::unique_lock lock(mutex_);
        active_.reset();
        ready_.wait(lock, [this] { return stopped_ || pending_; });
        if (stopped_) return {};
        active_ = std::move(pending_);
        return active_;
    }

    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopped_ = true;
            if (active_) shutdown(active_->get(), SHUT_RDWR);
            pending_.reset();
        }
        ready_.notify_one();
    }

private:
    std::mutex mutex_;
    std::condition_variable ready_;
    std::shared_ptr<Socket> active_, pending_;
    bool stopped_ = false;
};

} // namespace maya::ds4::expert_server
#endif
