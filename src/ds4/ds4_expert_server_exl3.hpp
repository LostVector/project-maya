// Read selected whole experts from DS4's ordinary native safetensors index.
#pragma once

#include "ds4_expert_server_weights.hpp"

#include <filesystem>
#include <unordered_map>

namespace maya::ds4::expert_server {

struct ExpertId {
    int layer;
    int expert;
};

inline bool valid_expert(ExpertId id) {
    return id.layer >= 0 && id.layer < layers && id.expert >= 0 && id.expert < experts;
}

inline std::vector<ExpertId> exl3_selection(const char* path) {
    std::ifstream file(path);
    std::array<bool, layers * experts> seen{};
    std::vector<ExpertId> ids;
    std::string line;
    while (std::getline(file, line)) {
        std::istringstream row(line);
        ExpertId id{};
        std::string extra;
        if (!(row >> id.layer >> id.expert) || row >> extra || !valid_expert(id) ||
            std::exchange(seen[id.layer * experts + id.expert], true))
            throw std::runtime_error("expected unique layer/expert pairs in the EXL3 selection");
        ids.push_back(id);
    }
    if (!file.eof() || file.bad() || ids.empty()) throw std::runtime_error("empty or unreadable EXL3 selection");
    return ids;
}

inline std::vector<ExpertId> exl3_selection(const Manifest& map) {
    std::vector<ExpertId> ids(map.count);
    for (int layer = 0; layer < layers; ++layer)
        for (int expert = 0; expert < experts; ++expert)
            if (const int slot = map.slots[layer * experts + expert]; slot >= 0) ids[slot] = {layer, expert};
    return ids;
}

class NativeExl3 {
    struct Tensor {
        int file = -1;
        uint64_t offset = 0, bytes = 0;
        std::string dtype;
        std::vector<int> shape;
    };
    struct Projection {
        std::array<Tensor, 4> tensors;
    };
    struct Shard {
        std::filesystem::path relative;
        std::ifstream stream;
        uint64_t size = 0;
    };

public:
    struct Layout {
        std::array<int, 3> k2{};
        std::array<std::array<size_t, 3>, 3> offsets{};
        size_t bytes = 0;
    };

    NativeExl3(const std::filesystem::path& pack, std::vector<ExpertId> ids)
        : ids_(std::move(ids)), source_(ids_.size()), layouts_(ids_.size()) {
        std::ifstream config(pack / "ds4.txt");
        std::filesystem::path root;
        std::string line;
        while (std::getline(config, line)) {
            if (line == "format gguf") throw std::runtime_error("EXL3 requires a native tensor index");
            if (line.starts_with("model_dir ")) root = line.substr(10);
        }
        if (root.empty()) throw std::runtime_error("native DS4 index has no model_dir");
        if (root.is_relative()) root = pack / root;

        static constexpr const char* roles[]{"w1", "w3", "w2"};
        static constexpr const char* pieces[]{".trellis", ".suh", ".svh", ".mul1"};
        std::unordered_map<std::string, Tensor*> selected;
        for (size_t slot = 0; slot < ids_.size(); ++slot) {
            const auto [layer, expert] = ids_[slot];
            const auto base = "layers." + std::to_string(layer) + ".ffn.experts." + std::to_string(expert) + ".";
            for (size_t role = 0; role < 3; ++role)
                for (size_t piece = 0; piece < 4; ++piece)
                    selected.emplace(base + roles[role] + pieces[piece], &source_[slot][role].tensors[piece]);
        }

        std::ifstream index(pack / "tensors.txt");
        while (std::getline(index, line)) {
            if (line.starts_with("file ")) {
                std::istringstream row(line.substr(5));
                int file = -1;
                std::string name, extra;
                if (!(row >> file >> name) || row >> extra || file < 0 ||
                    !files_.try_emplace(file, Shard{std::filesystem::path(name), {}, 0}).second)
                    throw std::runtime_error("invalid shard record in native EXL3 tensor index");
                continue;
            }
            if (!line.starts_with("t ")) continue;
            const size_t name_end = line.find(' ', 2);
            const auto found = selected.find(line.substr(2, name_end == std::string::npos ? name_end : name_end - 2));
            if (found == selected.end()) continue;
            if (name_end == std::string::npos) throw std::runtime_error("missing EXL3 tensor extent");
            std::istringstream row(line.substr(name_end + 1));
            Tensor& t = *found->second;
            if (t.file >= 0 || !(row >> t.dtype >> t.file >> t.offset >> t.bytes) || t.file < 0)
                throw std::runtime_error("invalid EXL3 tensor extent");
            for (int d; row >> d;) t.shape.push_back(d);
            if (!row.eof()) throw std::runtime_error("invalid EXL3 tensor shape");
        }
        if (!index.eof() || index.bad()) throw std::runtime_error("could not read native EXL3 tensor index");

        uint64_t total = 0;
        for (size_t slot = 0; slot < ids_.size(); ++slot) {
            auto& layout = layouts_[slot];
            for (size_t role = 0; role < 3; ++role) {
                const auto& tensors = source_[slot][role].tensors;
                const int input = role == 2 ? feed_forward : dimension;
                const int output = role == 2 ? dimension : feed_forward;
                const auto& tile = tensors[0].shape;
                const int k2 = tile.size() == 3 && tile[2] % 8 == 0 ? tile[2] / 8 : 0;
                const bool supported = (k2 >= 2 && k2 <= 16 && k2 % 2 == 0) || k2 == 3 || k2 == 5 || k2 == 7;
                if (!supported || tile[0] != input / 16 || tile[1] != output / 16 ||
                    tensors[0].dtype != "I16" || tensors[0].bytes != uint64_t(input) * output * k2 / 16 ||
                    tensors[1].dtype != "F16" || tensors[1].bytes != uint64_t(input) * 2 ||
                    tensors[1].shape != std::vector<int>{input} ||
                    tensors[2].dtype != "F16" || tensors[2].bytes != uint64_t(output) * 2 ||
                    tensors[2].shape != std::vector<int>{output} ||
                    tensors[3].dtype != "I32" || tensors[3].bytes != 4 ||
                    !(tensors[3].shape.empty() || tensors[3].shape == std::vector<int>{1}))
                    throw std::runtime_error("invalid or unsupported EXL3 expert layout at slot " + std::to_string(slot));
                for (size_t piece = 0; piece < 4; ++piece) {
                    const auto& t = tensors[piece];
                    auto found = files_.find(t.file);
                    if (found == files_.end()) throw std::runtime_error("missing shard for EXL3 tensor");
                    auto& shard = found->second;
                    if (!shard.stream.is_open()) {
                        const auto filename = root / shard.relative;
                        shard.stream.open(filename, std::ios::binary | std::ios::ate);
                        const auto size = shard.stream.tellg();
                        if (size < 0) throw std::runtime_error("could not open EXL3 shard " + filename.string());
                        shard.size = uint64_t(size);
                    }
                    if (t.offset > shard.size || t.bytes > shard.size - t.offset)
                        throw std::runtime_error("EXL3 tensor outside its shard");
                    if (piece < 3) {
                        layout.offsets[role][piece] = layout.bytes;
                        layout.bytes += (t.bytes + 255) & ~uint64_t(255);
                    }
                }
                layout.k2[role] = k2;
            }
            if (layout.k2[0] != layout.k2[1])
                throw std::runtime_error("EXL3 decode needs matching gate and up layouts");
            total += layout.bytes;
        }
        if (total > (104ull << 30)) throw std::runtime_error("EXL3 resident weights exceed 104 GiB");
    }

    const std::vector<Layout>& layouts() const { return layouts_; }

    void read(size_t slot, std::vector<uint8_t>& blob) {
        const auto& layout = layouts_.at(slot);
        blob.assign(layout.bytes, 0);
        const auto read_tensor = [&](const Tensor& t, void* destination) {
            auto& shard = files_.at(t.file).stream;
            shard.seekg(std::streamoff(t.offset));
            if (!shard.read(static_cast<char*>(destination), std::streamsize(t.bytes)))
                throw std::runtime_error("short EXL3 tensor read at slot " + std::to_string(slot));
        };
        for (size_t role = 0; role < 3; ++role) {
            const auto& tensors = source_[slot][role].tensors;
            uint32_t mul1 = 0;
            read_tensor(tensors[3], &mul1);
            if (mul1 != 0x83dcd12d) throw std::runtime_error("unexpected EXL3 mul1 codebook constant");
            for (size_t piece = 0; piece < 3; ++piece)
                read_tensor(tensors[piece], blob.data() + layout.offsets[role][piece]);
        }
    }

    template <typename Consume>
    std::string visit(Consume&& consume) {
        WeightDigest digest;
        digest.add("maya-ds4-evo-exl3-decode-v1\n");
        std::vector<uint8_t> blob;
        for (size_t slot = 0; slot < ids_.size(); ++slot) {
            const auto [layer, expert] = ids_[slot];
            const auto& layout = layouts_[slot];
            digest.add(std::to_string(layer) + " " + std::to_string(expert) + " " +
                       std::to_string(layout.k2[0]) + " " + std::to_string(layout.k2[1]) + " " +
                       std::to_string(layout.k2[2]) + "\n");
            read(slot, blob);
            digest.add(blob);
            consume(slot, layout, blob);
        }
        return digest.finish();
    }

private:
    std::vector<ExpertId> ids_;
    std::vector<std::array<Projection, 3>> source_;
    std::vector<Layout> layouts_;
    std::unordered_map<int, Shard> files_;
};

}  // namespace maya::ds4::expert_server
