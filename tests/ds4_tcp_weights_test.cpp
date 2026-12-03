#include "../src/ds4/ds4_usb4_weights.hpp"

#include <filesystem>

namespace wire = maya::ds4::usb4;

int main() {
    char name[] = "/tmp/maya-usb4-weights-XXXXXX";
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
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        std::filesystem::remove_all(root);
        return 1;
    }
    std::filesystem::remove_all(root);
    return 0;
}
