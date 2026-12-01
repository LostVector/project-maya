#include "../src/ds4/ds4_usb4_prefill_pack.hpp"

#include <limits>
#include <stdexcept>

namespace wire = maya::ds4::usb4;
using namespace std::chrono_literals;

namespace {
void expect(bool condition, const char* detail) {
    if (!condition) throw std::runtime_error(detail);
}

void exercise_prefill_pack() {
    using namespace maya::ds4::evo_prefill;
    constexpr std::uint64_t shard_bytes = 9'400'320;
    const std::array candidates{
        EligibleExpert{0, 12, 1}, EligibleExpert{1, 99, 3}, EligibleExpert{2, 8, 3},
        EligibleExpert{3, 42, 17},
    };
    const auto choice = admit(candidates, 1, 24, shard_bytes, {});
    expect(choice.accepted.size() == 2 && choice.avoided_bytes_per_rank == 2 * shard_bytes,
           "admission must retain submitted and heavily routed experts locally");
    const std::vector<int> bounds{0, 1, 4, 7, 8};
    const int slots[]{3, 1, 2, 0};
    const std::vector<int> routes{0, 2, 1, 3, 2, 1, 2, 1};
    const std::vector<float> weights{.1f, .2f, .3f, .4f, .5f, .6f, .7f, .8f};
    Work work;
    work.admission = choice;
    expect(pack(work, bounds, slots, 4, routes, weights, 4, 2, 2), "pack routed activations");
    expect(work.rows.count == 4 && work.frames.size() == 1 && work.frames.front().picks.size() == 6,
           "send each activation once while preserving all admitted picks");
    expect(work.skip == std::vector<uint8_t>{0, 1, 1, 0}, "skip only admitted expert slots");
    expect(work.frames.front().picks.front().weight == weights[1] && work.rows.original[3] == 1,
           "preserve pick weights and the inverse row mapping");

    Work disagree;
    disagree.admission = choice;
    disagree.admission.accepted.front().rows = 1;
    expect(!pack(disagree, bounds, slots, 4, routes, weights, 4, 2, 2) &&
           disagree.skip.empty() && disagree.frames.empty(),
           "inconsistent routing must leave all work local");
}

enum class Fault { none, disconnect, wrong_sequence, nonfinite, send_failure };

void exercise(Fault fault) {
    int pair[2];
    expect(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "socketpair");
    wire::Worker worker(pair[0]);
    wire::Socket peer(pair[1]);
    if (fault == Fault::send_failure) peer.reset();

    const std::vector<wire::Pick> remote{{7, 0, 0, 0.5f}};
    const std::vector<int> rows{0}, all{7, 8}, local{8};
    const std::vector<float> activation(wire::dimension, 3.0f);
    std::vector<std::vector<int>> computed;
    float published = 0.0f;
    int merges = 0;

    const auto compute = [&](const std::vector<int>& picks) {
        computed.push_back(picks);
        published = picks == all ? 7.0f : 3.0f;
        if (picks != local) return;
        const auto deadline = wire::Clock::now() + 2s;
        wire::Request request{};
        wire::Pick pick{};
        std::vector<float> input(wire::dimension);
        expect(peer.read(&request, sizeof(request), deadline) && request.tag == wire::magic &&
               request.sequence == 42 && request.rows == 1 && request.picks == 1, "invalid request header");
        expect(peer.read(&pick, sizeof(pick), deadline) && pick.slot == 7 && pick.weight == .5f, "invalid pick");
        expect(peer.read(input.data(), input.size() * sizeof(float), deadline) && input == activation, "invalid input");

        const wire::Reply response{fault == Fault::wrong_sequence ? 43u : 42u, 1, 123};
        expect(peer.write(&response, sizeof(response), deadline), "write reply header");
        std::vector<float> answer(wire::dimension, 4.0f);
        if (fault == Fault::nonfinite) answer.back() = std::numeric_limits<float>::infinity();
        const size_t bytes = (fault == Fault::disconnect ? 4 : answer.size()) * sizeof(float);
        expect(peer.write(answer.data(), bytes, deadline), "write reply data");
        if (fault == Fault::disconnect) peer.reset();
    };
    const auto merge = [&](const std::vector<float>& answer) {
        ++merges;
        expect(answer.size() == wire::dimension && answer.front() == 4.0f, "invalid completed reply");
        published += answer.front();
    };

    const auto result = wire::complete_decode(worker, 42, remote, rows, activation.data(), wire::dimension,
                                               all, local, compute, merge);
    expect(published == 7.0f, "CPU fallback must replace, not accumulate, the partial result");
    if (fault == Fault::none) {
        expect(result == wire::DecodeResult::remote && computed == std::vector<std::vector<int>>{local} && merges == 1 &&
               worker.available(), "successful request must merge once");
    } else if (fault == Fault::send_failure) {
        expect(result == wire::DecodeResult::local && computed == std::vector<std::vector<int>>{all} && merges == 0 &&
               !worker.available(), "send failure must compute locally");
    } else {
        expect(result == wire::DecodeResult::retry && computed == std::vector{local, all} && merges == 0 &&
               !worker.available(), "failed reply must retry the original CPU picks");
        const auto followup = wire::complete_decode(worker, 43, remote, rows, activation.data(), wire::dimension,
                                                     all, local, compute, merge);
        expect(followup == wire::DecodeResult::local && computed == std::vector{local, all, all} &&
               merges == 0, "subsequent jobs must stay on the recovered CPU path");
    }
}
}  // namespace

int main() {
    try {
        exercise_prefill_pack();
        for (auto fault : {Fault::none, Fault::disconnect, Fault::wrong_sequence, Fault::nonfinite, Fault::send_failure})
            exercise(fault);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
