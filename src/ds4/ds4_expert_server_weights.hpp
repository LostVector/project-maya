// Read and verify the ordered resident expert payload before the worker listens.
#pragma once

#include "ds4_expert_server_cache.hpp"
#include "ds4_expert_server_client.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <openssl/evp.h>

#include <memory>
#include <stdexcept>
#include <span>

namespace maya::ds4::expert_server {

struct WeightSegment {
    std::string path;
    std::string digest;
};

inline std::vector<WeightSegment> read_weight_segments(const char* path) {
    std::ifstream input(path);
    std::vector<WeightSegment> segments;
    std::string line;
    while (std::getline(input, line)) {
        std::istringstream row(line);
        WeightSegment segment;
        if (!(row >> segment.digest) || segment.digest.size() != 64 ||
            segment.digest.find_first_not_of("0123456789abcdef") != std::string::npos ||
            !std::getline(row >> std::ws, segment.path) || segment.path.empty())
            throw std::runtime_error("invalid weight segment list");
        segments.push_back(std::move(segment));
    }
    if (!input.eof() || input.bad() || segments.empty())
        throw std::runtime_error("could not read the weight segment list");
    return segments;
}

class WeightDigest {
public:
    WeightDigest() {
        if (!context_ || EVP_DigestInit_ex(context_.get(), EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("could not initialize the weight digest");
    }

    void add(std::span<const uint8_t> bytes) {
        if (EVP_DigestUpdate(context_.get(), bytes.data(), bytes.size()) != 1)
            throw std::runtime_error("could not update the weight digest");
    }

    void add(std::string_view text) {
        add(std::span(reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    }

    std::string finish() {
        std::array<unsigned char, 32> bytes{};
        unsigned int size = 0;
        if (EVP_DigestFinal_ex(context_.get(), bytes.data(), &size) != 1 || size != bytes.size())
            throw std::runtime_error("could not finish the weight digest");
        std::string hex;
        constexpr char digits[] = "0123456789abcdef";
        for (auto byte : bytes) {
            hex += digits[byte >> 4];
            hex += digits[byte & 15];
        }
        return hex;
    }

private:
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_{EVP_MD_CTX_new(), EVP_MD_CTX_free};
};

template <typename Upload>
void load_weight_segments(const std::vector<WeightSegment>& segments, const Manifest& map, Upload&& upload) {
    WeightDigest ordered;
    std::vector<uint8_t> expert(expert_bytes);
    size_t slot = 0;
    for (const auto& segment : segments) {
        std::ifstream weights(segment.path, std::ios::binary | std::ios::ate);
        const auto length = weights.tellg();
        if (length <= 0 || size_t(length) % expert_bytes != 0)
            throw std::runtime_error("invalid resident weight length: " + segment.path);
        const size_t count = size_t(length) / expert_bytes;
        if (count > map.count - slot || (segments.size() == 1 && count != map.count))
            throw std::runtime_error("resident weights have the wrong length for the manifest");
        weights.seekg(0);
        std::unique_ptr<WeightDigest> part;
        if (!segment.digest.empty()) part = std::make_unique<WeightDigest>();
        for (size_t i = 0; i < count; ++i, ++slot) {
            if (!weights.read(reinterpret_cast<char*>(expert.data()), expert.size()))
                throw std::runtime_error("truncated resident weights: " + segment.path);
            ordered.add(expert);
            if (part) part->add(expert);
            upload(slot, expert);
        }
        if (weights.peek() != std::ifstream::traits_type::eof() || weights.bad())
            throw std::runtime_error("resident weight length changed while loading: " + segment.path);
        if (part && part->finish() != segment.digest)
            throw std::runtime_error("resident weight segment digest mismatch: " + segment.path);
    }
    if (slot != map.count || ordered.finish() != map.digest)
        throw std::runtime_error("weights do not match the manifest digest");
}

// The cache's expert store (tools/ds4/export_expert_store.py): every expert in (layer, expert) order, each verified
// against the index's digest when it is read.
class ExpertStore {
public:
    ExpertStore() = default;
    ExpertStore(const ExpertStore&) = delete;
    ExpertStore& operator=(const ExpertStore&) = delete;
    ~ExpertStore() {
        if (fd_ >= 0) ::close(fd_);
    }

    void open(const std::string& store, const std::string& index) {
        std::ifstream in(index);
        std::string format, version;
        int layers = 0, experts = 0;
        size_t bytes = 0;
        if (!(in >> format >> version >> layers >> experts >> bytes) || format != "maya-ds4-expert-store" ||
            version != "1" || layers != cache_layers || experts != cache_experts || bytes != expert_bytes)
            throw std::runtime_error("unsupported expert store index: " + index);
        digests_.assign(cache_keys, {});
        int layer, expert;
        std::string digest;
        size_t rows = 0;
        while (in >> layer >> expert >> digest) {
            if (layer < 0 || layer >= cache_layers || expert < 0 || expert >= cache_experts || digest.size() != 64 ||
                !digests_[size_t(layer * cache_experts + expert)].empty())
                throw std::runtime_error("invalid expert store index row");
            digests_[size_t(layer * cache_experts + expert)] = digest;
            ++rows;
        }
        if (rows != size_t(cache_keys)) throw std::runtime_error("expert store index is incomplete");
        fd_ = ::open(store.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd_ < 0) throw std::runtime_error("cannot open expert store: " + store);
        struct stat info{};
        if (fstat(fd_, &info) != 0 || size_t(info.st_size) != size_t(cache_keys) * expert_bytes)
            throw std::runtime_error("expert store has the wrong length: " + store);
    }

    bool available() const { return fd_ >= 0; }

    // One expert into `out` (expert_bytes), its digest checked; a ControlStatus.
    uint32_t read(int layer, int expert, uint8_t* out) const {
        if (fd_ < 0) return control_no_store;
        if (layer < 0 || layer >= cache_layers || expert < 0 || expert >= cache_experts) return control_bad_request;
        const size_t key = size_t(layer * cache_experts + expert);
        size_t done = 0;
        while (done < expert_bytes) {
            const ssize_t got = ::pread(fd_, out + done, expert_bytes - done, off_t(key * expert_bytes + done));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return control_read_failed;
            done += size_t(got);
        }
        WeightDigest digest;
        digest.add(std::span<const uint8_t>(out, expert_bytes));
        return digest.finish() == digests_[key] ? uint32_t(control_ok) : uint32_t(control_digest_mismatch);
    }

private:
    int fd_ = -1;
    std::vector<std::string> digests_;
};

}  // namespace maya::ds4::expert_server
