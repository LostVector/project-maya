#include "../src/ds4/ds4_expert_server_exl3.hpp"

#include <filesystem>

namespace wire = maya::ds4::expert_server;

int main() {
    char name[] = "/tmp/maya-expert-server-weights-XXXXXX";
    const char* path = mkdtemp(name);
    if (!path) return 1;
    const std::filesystem::path root(path);
    const auto expect = [](bool condition, const char* message) {
        if (!condition) throw std::runtime_error(message);
    };
    try {
        const auto first = (root / "first.bin").string();
        const auto second = (root / "second part.bin").string();
        const auto combined = (root / "combined.bin").string();
        const auto list = (root / "segments").string();
        wire::Manifest map;
        map.count = 2;
        wire::WeightDigest ordered;
        std::vector<wire::WeightSegment> segments;
        std::ofstream whole(combined, std::ios::binary);
        for (const auto& segment : {first, second}) {
            const std::vector<uint8_t> bytes(wire::expert_bytes, uint8_t(segments.size() + 1));
            wire::WeightDigest digest;
            digest.add(bytes);
            ordered.add(bytes);
            std::ofstream file(segment, std::ios::binary);
            file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            whole.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            segments.push_back({segment, digest.finish()});
        }
        whole.close();
        map.digest = ordered.finish();
        std::ofstream rows(list);
        for (const auto& segment : segments) rows << segment.digest << ' ' << segment.path << '\n';
        rows.close();
        const auto load = [&](const auto& weights) {
            size_t count = 0;
            wire::load_weight_segments(weights, map, [&](size_t slot, const std::vector<uint8_t>& bytes) {
                expect(slot == count++, "contiguous expert slots");
                expect(bytes.size() == wire::expert_bytes && bytes.front() == bytes.back(),
                       "one whole expert per upload");
            });
            expect(count == 2, "both experts uploaded");
        };
        const auto reject = [&](const auto& weights, const char* diagnostic) {
            try {
                load(weights);
            } catch (const std::runtime_error& error) {
                expect(std::string(error.what()).find(diagnostic) != std::string::npos,
                       "expected integrity failure");
                return;
            }
            throw std::runtime_error("invalid pack accepted");
        };
        load(wire::read_weight_segments(list.c_str()));
        load(std::vector<wire::WeightSegment>{{combined, {}}});
        std::reverse(segments.begin(), segments.end());
        reject(segments, "manifest digest");
        std::reverse(segments.begin(), segments.end());
        segments[1].digest = segments[0].digest;
        reject(segments, "segment digest mismatch");
        std::filesystem::resize_file(second, wire::expert_bytes - 1);
        reject(segments, "invalid resident weight length");

        std::ofstream(root / "ds4.txt") << "model_dir .\n";
        std::ofstream index(root / "tensors.txt");
        index << "file 0 native-shard\nfile 1 unselected-missing-shard\n";
        std::ofstream shard(root / "native-shard", std::ios::binary);
        constexpr uint32_t mul1 = 0x83dcd12d;
        const auto extent = [&](int ordinal, int role, const char* name, const char* dtype,
                                size_t bytes, const std::string& shape, uint8_t first_byte) {
            index << "t layers.0.ffn.experts." << ordinal << ".w" << role << '.' << name << ' '
                  << dtype << " 0 " << shard.tellp() << ' ' << bytes << shape << '\n';
            if (bytes == 4) shard.write(reinterpret_cast<const char*>(&mul1), 4);
            else {
                shard.put(char(first_byte));
                shard.seekp(std::streamoff(bytes - 2), std::ios::cur);
                shard.put(char(first_byte));
            }
        };
        for (int ordinal : {2, 7}) {
            for (int role : {1, 3, 2}) {
                const int k = role == 2 ? wire::feed_forward : wire::dimension;
                const int n = role == 2 ? wire::dimension : wire::feed_forward;
                extent(ordinal, role, "trellis", "I16", size_t(k) * n / 4,
                       " " + std::to_string(k / 16) + " " + std::to_string(n / 16) + " 32", uint8_t(ordinal));
                extent(ordinal, role, "suh", "F16", 2 * k, " " + std::to_string(k), 1);
                extent(ordinal, role, "svh", "F16", 2 * n, " " + std::to_string(n), 2);
                extent(ordinal, role, "mul1", "I32", 4, "", 0);
            }
        }
        index.close();
        shard.close();
        wire::NativeExl3 native(root, {{0, 7}, {0, 2}});
        const auto digest = native.visit([&](size_t slot, const auto& layout, const auto& bytes) {
            expect(layout.k2 == std::array{4, 4, 4}, "derive K from native trellis shape");
            expect(bytes.size() == layout.bytes && bytes[layout.offsets[2][0]] == (slot == 0 ? 7 : 2) &&
                   bytes[layout.offsets[2][2]] == 2, "read and align selected projection pieces in slot order");
        });
        wire::NativeExl3 reversed(root, {{0, 2}, {0, 7}});
        expect(reversed.visit([](size_t, const auto&, const auto&) {}) != digest,
               "native EXL3 identity binds the placement order");
        const auto wrong_shape = root / "native-shard";
        std::filesystem::resize_file(wrong_shape, std::filesystem::file_size(wrong_shape) - 1);
        bool rejected = false;
        try {
            wire::NativeExl3 bad(root, {{0, 7}});
        } catch (const std::runtime_error& error) {
            rejected = std::string_view(error.what()).find("outside its shard") != std::string_view::npos;
        }
        expect(rejected, "reject selected tensors with out-of-shard bounds");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        std::filesystem::remove_all(root);
        return 1;
    }
    std::filesystem::remove_all(root);
    return 0;
}
