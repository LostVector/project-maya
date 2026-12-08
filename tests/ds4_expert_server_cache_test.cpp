// The expert cache's pieces without a GPU (src/ds4/ds4_expert_server_cache*.hpp): slot encoding, the lead's table and
// policy, the server's saved table, the control wire, a stale reply on the decode wire, and the expert store.
#include "../src/ds4/ds4_expert_server_cache_link.hpp"
#include "../src/ds4/ds4_expert_server_weights.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <thread>

namespace wire = maya::ds4::expert_server;
using namespace std::chrono_literals;

namespace {
void expect(bool condition, const char* detail) {
    if (!condition) throw std::runtime_error(detail);
}

void exercise_encoding() {
    expect(wire::encode_slot(5, 0) == 5, "generation 0 is the plain slot");
    const int32_t v = wire::encode_slot(6000, 0x7fff);
    expect(v > 0 && wire::slot_of(uint32_t(v)) == 6000 && wire::generation_of(uint32_t(v)) == 0x7fff,
           "slot and generation round-trip and stay positive");
    expect(wire::next_generation(0x7fff) == 0, "generations wrap within 15 bits");
}

void exercise_table_and_policy() {
    wire::SlotTable table;
    expect(table.get(0, 0) == -1, "an unsynced table holds nothing");
    std::vector<wire::SlotEntry> slots{{0, 1, 0, 0}, {2, 3, 4, 0}, {}};
    table.adopt(slots);
    expect(table.get(0, 1) == 0 && table.get(2, 3) == wire::encode_slot(1, 4) && table.get(5, 5) == -1,
           "adopt publishes each held slot with its generation");
    table.retire(1);
    expect(table.get(2, 3) == -1 && table.slots()[1].layer == -1, "a retired slot leaves routing first");
    table.assign(1, 7, 8, 5);
    expect(table.get(7, 8) == wire::encode_slot(1, 5), "an assigned slot routes at its new generation");
    table.empty_slot(0, 9);
    expect(table.get(0, 1) == -1 && table.slots()[0].generation == 9, "a failed load leaves an empty slot");

    wire::CachePolicy policy;   // margin 1.25, bonus 4
    std::vector<double> scores(wire::cache_keys, 0.0);
    std::vector<wire::SlotEntry> held{{0, 0, 0, 0}, {0, 1, 0, 0}};
    scores[0] = 10, scores[1] = 2;
    scores[size_t(wire::SlotTable::key(3, 3))] = 6;
    expect(policy.choose(scores, held).key < 0, "6 does not pass 2 x 1.25 + 4");
    scores[size_t(wire::SlotTable::key(3, 3))] = 7;
    auto move = policy.choose(scores, held);
    expect(move.key == wire::SlotTable::key(3, 3) && move.slot == 1, "7 replaces the coldest held expert");
    held.push_back({});
    scores[size_t(wire::SlotTable::key(3, 3))] = 4.5;
    move = policy.choose(scores, held);
    expect(move.slot == 2 && move.key == wire::SlotTable::key(3, 3), "an empty slot is taken first, at the bonus bar");
    std::vector<uint8_t> blocked(wire::cache_keys + 8, 0);
    blocked[size_t(wire::SlotTable::key(3, 3))] = 1;
    expect(policy.choose(scores, held, &blocked).key != wire::SlotTable::key(3, 3), "a blocked expert is skipped");
}

void exercise_state(const std::filesystem::path& dir) {
    const auto path = (dir / "slots.state").string();
    const std::string digest(64, 'a');
    std::vector<wire::SlotEntry> slots{{1, 2, 3, 0}, {}, {39, 383, 32767, 0}};
    expect(wire::write_slot_state(path, digest, slots), "write the slot table");
    std::vector<wire::SlotEntry> back(3);
    expect(wire::read_slot_state(path, digest, back) && back == slots, "the slot table round-trips");
    expect(!wire::read_slot_state(path, std::string(64, 'b'), back), "another map's table is refused");
    {
        std::ofstream out(path);
        out << digest << "\n0 1 2 0\n1 1 2 0\n";
    }
    std::vector<wire::SlotEntry> twice(3);
    expect(!wire::read_slot_state(path, digest, twice), "an expert held twice is refused");
}

void exercise_control_wire() {
    int pair[2];
    expect(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) == 0, "socketpair");
    wire::Socket lead(pair[0]), server(pair[1]);
    std::thread worker([&] {
        for (int i = 0; i < 2; ++i) {
            wire::ControlRequest request;
            if (!wire::read_control(server, request, wire::Clock::now() + 2s)) return;
            wire::ControlReply reply;
            reply.op = request.op;
            reply.sequence = request.sequence;
            if (request.op == wire::control_table) {
                std::vector<wire::SlotEntry> table{{4, 5, 6, 0}, {}};
                reply.count = 2;
                wire::write_control(server, reply, &table, wire::Clock::now() + 2s);
            } else {
                reply.status = request.layer == 1 ? wire::control_ok : wire::control_digest_mismatch;
                reply.slot = request.slot;
                reply.generation = request.generation;
                wire::write_control(server, reply, nullptr, wire::Clock::now() + 2s);
            }
        }
    });
    wire::ControlRequest table;
    table.op = wire::control_table;
    table.sequence = 1;
    wire::ControlReply reply;
    std::vector<wire::SlotEntry> rows;
    expect(wire::control_call(lead, table, reply, &rows, wire::Clock::now() + 2s) && rows.size() == 2 &&
           rows[0] == wire::SlotEntry{4, 5, 6, 0} && rows[1].layer == -1, "TABLE returns the server's slots");
    wire::ControlRequest load;
    load.op = wire::control_load;
    load.sequence = 2;
    load.slot = 1;
    load.generation = 7;
    load.layer = 2;
    load.expert = 9;
    expect(wire::control_call(lead, load, reply, nullptr, wire::Clock::now() + 2s) &&
           reply.status == wire::control_digest_mismatch && reply.slot == 1 && reply.generation == 7,
           "LOAD returns its status");
    worker.join();
}

void exercise_stale_reply() {
    int pair[2];
    expect(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, pair) == 0, "socketpair");
    wire::Worker worker(pair[0]);
    wire::Socket server(pair[1]);
    wire::SlotTable table;
    std::atomic<uint64_t> stale{0};
    worker.set_table(&table, &stale);
    std::vector<float> input(wire::dimension, 1.f), result;
    const std::vector<wire::Pick> picks{{uint32_t(wire::encode_slot(0, 3)), 0, 0, 1.f}};
    for (int round = 0; round < 2; ++round) {
        expect(worker.begin(10 + round, picks, {0}, input.data(), wire::dimension), "send a decode frame");
        wire::Request request;
        std::vector<char> rest(sizeof(wire::Pick) + wire::dimension * sizeof(float));
        expect(server.read(&request, sizeof(request), wire::Clock::now() + 2s) &&
               server.read(rest.data(), rest.size(), wire::Clock::now() + 2s), "the server reads the frame");
        if (round == 0) {
            const wire::Reply reply{request.sequence, 0, 0};
            expect(server.write(&reply, sizeof(reply), wire::Clock::now() + 2s), "stale reply");
            expect(!worker.finish(result) && worker.available() && stale.load() == 1,
                   "a stale reply fails the frame but keeps the connection");
        } else {
            const wire::Reply reply{request.sequence, 1, 0};
            std::vector<float> answer(wire::dimension, 2.f);
            expect(server.write(&reply, sizeof(reply), wire::Clock::now() + 2s) &&
                   server.write(answer.data(), answer.size() * sizeof(float), wire::Clock::now() + 2s), "reply");
            expect(worker.finish(result) && result.size() == size_t(wire::dimension) && result[0] == 2.f,
                   "the next frame on the same connection succeeds");
        }
    }
}

void exercise_store(const std::filesystem::path& dir) {
    const auto store = (dir / "experts.store").string();
    {
        std::ofstream out(store, std::ios::binary | std::ios::trunc);
    }
    // (a sparse file: every expert zeros except layer 1 expert 2)
    std::filesystem::resize_file(store, uintmax_t(wire::cache_keys) * wire::expert_bytes);
    std::vector<uint8_t> expert(wire::expert_bytes, 0);
    const auto digest_of = [](const std::vector<uint8_t>& bytes) {
        wire::WeightDigest d;
        d.add(std::span<const uint8_t>(bytes));
        return d.finish();
    };
    const std::string zeros = digest_of(expert);
    std::vector<uint8_t> marked(wire::expert_bytes);
    for (size_t i = 0; i < marked.size(); ++i) marked[i] = uint8_t(i * 7 + 3);
    {
        std::fstream out(store, std::ios::binary | std::ios::in | std::ios::out);
        out.seekp(std::streamoff((1 * wire::cache_experts + 2) * wire::expert_bytes));
        out.write(reinterpret_cast<const char*>(marked.data()), std::streamsize(marked.size()));
    }
    {
        std::ofstream index(store + ".index");
        index << "maya-ds4-expert-store 1 40 384 " << wire::expert_bytes << "\n";
        for (int layer = 0; layer < wire::cache_layers; ++layer)
            for (int e = 0; e < wire::cache_experts; ++e)
                index << layer << ' ' << e << ' '
                      << (layer == 1 && e == 2 ? digest_of(marked) : layer == 3 && e == 4 ? std::string(64, '0') : zeros)
                      << '\n';
    }
    wire::ExpertStore experts;
    experts.open(store, store + ".index");
    expect(experts.read(1, 2, expert.data()) == wire::control_ok && expert == marked, "read a stored expert");
    expect(experts.read(0, 0, expert.data()) == wire::control_ok, "read a zero expert");
    expect(experts.read(3, 4, expert.data()) == wire::control_digest_mismatch, "a wrong digest is caught");
    expect(experts.read(40, 0, expert.data()) == wire::control_bad_request, "an out-of-range expert is refused");
    std::filesystem::remove(store);
    std::filesystem::remove(store + ".index");
}
}  // namespace

int main(int argc, char** argv) {
    try {
        const std::filesystem::path dir = argc > 1 ? argv[1] : std::filesystem::temp_directory_path();
        exercise_encoding();
        exercise_table_and_policy();
        exercise_state(dir);
        exercise_control_wire();
        exercise_stale_reply();
        exercise_store(dir);
        std::puts("ds4_expert_server_cache_test: ok");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "ds4_expert_server_cache_test: %s\n", error.what());
        return 1;
    }
}
