#include <algorithm>
#include "../src/ds4/ds4_expert_server_env.hpp"
#include "../src/ds4/ds4_expert_server_link.hpp"
#include "../src/ds4/ds4_expert_server_prefill_pack.hpp"
#include "../src/ds4/ds4_expert_server_sessions.hpp"
#include "../src/ds4/ds4_expert_server_tp1.hpp"

#include <bit>
#include <limits>
#include <random>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace wire = maya::ds4::expert_server;
using namespace std::chrono_literals;

namespace {
void expect(bool condition, const char* detail) {
    if (!condition) throw std::runtime_error(detail);
}

void exercise_prefill_pack() {
    using namespace maya::ds4::expert_server_prefill;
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

void exercise_tp1_decode_balance() {
    const std::array picks{
        wire::Tp1DecodePick{10, 7, 0}, wire::Tp1DecodePick{10, 7, 1},
        wire::Tp1DecodePick{11, 5, 1}, wire::Tp1DecodePick{12, -1, 0},
    };
    wire::Tp1DecodePolicy policy;
    expect(wire::balance_tp1(picks, policy) == std::vector<bool>{true, true, false, false},
           "single GPU balance selects whole experts, preserves unmapped work and leaves a residual");
    policy.expert_server_base_us = 10000;
    expect(wire::balance_tp1(picks, policy) == std::vector<bool>(picks.size()),
           "slower link leaves all picks local");
    expect(wire::balance_tp1({}, policy).empty(), "empty routed CPU lane has no RPC");
}

void exercise_tp1_prefill_finish() {
    using namespace maya::ds4::expert_server_prefill;
    const auto job = tp1_job(4);
    expect(job->first_cancellable[0] == 4 && job->first_cancellable[1] < 0,
           "single GPU owns the only copy frontier");
    Work& work = job->work;
    const std::array candidates{
        EligibleExpert{3, 11, 1}, EligibleExpert{4, 12, 1}, EligibleExpert{5, 13, 2},
    };
    constexpr auto whole_bytes = wire::expert_bytes;
    work.admission = admit(candidates, job->first_cancellable[0], 24, whole_bytes, {});
    expect(work.admission.accepted.size() == 2 && work.admission.avoided_bytes_per_rank == 2 * whole_bytes,
           "single GPU costs and saved bytes use whole experts past the copy frontier");

    std::vector<int> retried;
    float accumulator = 10.f;
    const auto merge = [&](const Reply& reply) {
        accumulator += reply.values.at(0);
        return true;
    };
    const auto retry = [&](int slot) {
        retried.push_back(slot);
        accumulator += slot;
        return true;
    };
    expect(finish_tp1(work, Reply{true, {9.f}, 1, 1000}, merge, retry) &&
           accumulator == 19.f && retried.empty(), "successful prefill merges once without replay");
    accumulator = 10.f;
    expect(finish_tp1(work, Reply{false, {99.f}, 1, 12000}, merge, retry) &&
           accumulator == 19.f && retried == std::vector<int>{4, 5},
           "a timeout discards any partial wire results and replays each skipped whole expert once");
}

void exercise_newest_connection() {
    auto pair = [] {
        int fd[2];
        expect(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fd) == 0, "session pair");
        return std::pair{wire::Socket(fd[0]), wire::Socket(fd[1])};
    };
    auto [old_client, old_server] = pair();
    auto [skipped_client, skipped_server] = pair();
    auto [new_client, new_server] = pair();
    wire::Sessions sessions;
    sessions.submit(std::move(old_server));
    auto active = sessions.next();
    auto blocked = std::async(std::launch::async, [&] {
        char value;
        return active->ready(POLLIN, wire::Clock::time_point::max()) &&
               active->read(&value, 1, wire::Clock::now() + 1s);
    });
    expect(blocked.wait_for(25ms) == std::future_status::timeout, "the idle reader must remain waiting");
    sessions.submit(std::move(skipped_server));
    sessions.submit(std::move(new_server));
    expect(blocked.wait_for(250ms) == std::future_status::ready && !blocked.get(),
           "a newer connection must wake a silent reader");
    char byte = 'K', received = 0;
    expect(!skipped_client.read(&received, 1, wire::Clock::now() + 250ms),
           "the superseded pending connection must close");
    expect(new_client.write(&byte, 1, wire::Clock::now() + 250ms) &&
           sessions.next()->read(&received, 1, wire::Clock::now() + 250ms) && received == byte,
           "consume the newest connection");
    sessions.stop();
    expect(!sessions.next(), "a stopped session queue must wake its consumer");
}

enum class Fault { none, disconnect, wrong_sequence, nonfinite, send_failure };

void exercise(Fault fault) {
    int pair[2];
    expect(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0, "socketpair");
    wire::Worker worker(pair[0]);
    wire::Socket peer(pair[1]);
    wire::LinkMetrics metrics;
    worker.set_metrics(metrics);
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
    expect(metrics.sent == (fault != Fault::send_failure), "count completed sends");
    expect(metrics.answered == (fault == Fault::none), "count only validated replies");
    expect(metrics.failed == (fault != Fault::none), "count each failed remote exchange once");
    expect(metrics.timing_fields().empty() == (fault != Fault::none), "latency only for accepted frames");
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
sockaddr_in6 listen_loopback(wire::Socket& listener) {
    listener.reset(socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP));
    expect(listener.get() >= 0, "IPv6 loopback socket");
    sockaddr_in6 endpoint{};
    endpoint.sin6_family = AF_INET6;
    endpoint.sin6_addr = in6addr_loopback;
    expect(bind(listener.get(), reinterpret_cast<const sockaddr*>(&endpoint), sizeof(endpoint)) == 0 &&
           listen(listener.get(), 2) == 0, "listen on loopback");
    socklen_t size = sizeof(endpoint);
    expect(getsockname(listener.get(), reinterpret_cast<sockaddr*>(&endpoint), &size) == 0, "get loopback port");

    return endpoint;
}

void exercise_exl3_handshake() {
    const std::array modes{
        std::pair{'K', wire::exl3_decode_mode},
        std::pair{'P', wire::exl3_prefill_mode},
    };
    for (const auto [legacy, exl3] : modes) {
        for (const char reply : {legacy, exl3}) {
            wire::Socket listener;
            const auto endpoint = listen_loopback(listener);
            wire::Manifest manifest;
            manifest.digest = std::string(64, 'a');
            auto server = std::async(std::launch::async, [&] {
                expect(listener.ready(POLLIN, wire::Clock::now() + 1s), "EXL3 fixture accept deadline");
                wire::Socket stream(accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
                expect(stream.get() >= 0 && wire::accept_placement(stream, manifest.digest, reply),
                       "the mock worker acknowledges the requested placement");
            });
            wire::Worker worker;
            expect(worker.open_endpoint(endpoint, manifest, 12000us, exl3) == (reply == exl3),
                   "EXL3 must refuse the old quant format acknowledgement");
            server.get();
        }
    }
}

void exercise_reconnect() {
    wire::Socket listener;
    const auto endpoint = listen_loopback(listener);
    wire::Manifest manifest;
    manifest.digest = std::string(64, 'a');
    manifest.slots.fill(-1);
    manifest.slots[7] = 0;
    manifest.count = 1;
    const auto server = [&] {
        const auto accept_stream = [&] {
            expect(listener.ready(POLLIN, wire::Clock::now() + 3s), "accept deadline");
            wire::Socket stream(accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
            expect(stream.get() >= 0, "accept loopback stream");
            return stream;
        };
        const auto read_job = [](const wire::Socket& stream, uint32_t sequence) {
            wire::Request request{};
            wire::Pick pick{};
            std::vector<float> input(wire::dimension);
            const auto deadline = wire::Clock::now() + 1s;
            expect(stream.read(&request, sizeof(request), deadline) && request.sequence == sequence &&
                   request.rows == 1 && request.picks == 1, "read expected job");
            expect(stream.read(&pick, sizeof(pick), deadline) &&
                   stream.read(input.data(), input.size() * sizeof(float), deadline), "read job payload");
        };
        auto stale = accept_stream();
        expect(wire::accept_placement(stale, manifest.digest, 'K'), "initial placement digest");
        read_job(stale, 42);
        std::this_thread::sleep_for(80ms);
        const wire::Reply late{42, 1, 0};
        (void)stale.write(&late, sizeof(late), wire::Clock::now() + 50ms);
        stale.reset();

        auto wrong_pack = accept_stream();
        expect(!wire::accept_placement(wrong_pack, std::string(64, 'b'), 'K'),
               "a worker with a different placement must reject the reconnect");
        wrong_pack.reset();

        auto fresh = accept_stream();
        expect(wire::accept_placement(fresh, manifest.digest, 'K'), "placement revalidated on reconnect");
        read_job(fresh, 43);
        const wire::Reply reply{43, 1, 10};
        const std::vector<float> answer(wire::dimension, 4.0f);
        const auto deadline = wire::Clock::now() + 1s;
        expect(fresh.write(&reply, sizeof(reply), deadline) &&
               fresh.write(answer.data(), answer.size() * sizeof(float), deadline), "write fresh result");
    };
    auto server_result = std::async(std::launch::async, server);
    wire::Worker worker;
    expect(worker.open_endpoint(endpoint, manifest, 50ms), "initial TCP handshake");
    expect(worker.slot(0, 7) == 0, "initial placement");
    const std::vector<wire::Pick> remote{{0, 0, 0, .5f}};
    const std::vector<int> rows{0}, all{7, 8}, local{8};
    const std::vector<float> input(wire::dimension);
    std::vector<std::vector<int>> computed;
    int merges = 0;
    auto run = [&](uint32_t sequence) {
        return wire::complete_decode(worker, sequence, remote, rows, input.data(), wire::dimension, all, local,
            [&](const auto& picks) { computed.push_back(picks); },
            [&](const auto& result) { expect(result.front() == 4.0f, "fresh reply payload"); ++merges; });
    };
    expect(run(42) == wire::DecodeResult::retry && computed == std::vector{local, all} && merges == 0 &&
           !worker.available(), "deadline must close the old stream and recompute all picks");
    expect(run(43) == wire::DecodeResult::local && computed.back() == all,
           "the affected phase must serve local work while reconnecting");
    exercise(Fault::none);
    const auto until = wire::Clock::now() + 3s;
    while (!worker.available() && wire::Clock::now() < until) {
        worker.refresh();
        std::this_thread::sleep_for(5ms);
    }
    expect(worker.available() && worker.slot(0, 7) == 0, "fresh stream must restore validated placement");
    expect(run(43) == wire::DecodeResult::remote && merges == 1,
           "late reply from disconnected stream must not replace the fresh reply");
    server_result.get();
}
void exercise_flapping() {
    wire::Socket listener;
    const auto endpoint = listen_loopback(listener);
    wire::Manifest manifest;
    manifest.digest = std::string(64, 'a');
    auto server = std::async(std::launch::async, [&] {
        for (int attempt = 0; attempt < 4; ++attempt) {
            expect(listener.ready(POLLIN, wire::Clock::now() + 3s), "flapping accept deadline");
            wire::Socket stream(accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
            expect(stream.get() >= 0 && wire::accept_placement(stream, manifest.digest, 'K'),
                   "flapping worker accepts placement");
            std::vector<char> payload(sizeof(wire::Request) + sizeof(wire::Pick) +
                                      wire::dimension * sizeof(float));
            expect(stream.read(payload.data(), payload.size(), wire::Clock::now() + 1s),
                   "flapping worker receives first request");
            char extra{};
            expect(!stream.read(&extra, 1, wire::Clock::now() + 1s), "timed-out client closed the stream");
        }
    });
    wire::Worker worker;
    wire::LinkMetrics metrics;
    worker.set_metrics(metrics);
    expect(worker.open_endpoint(endpoint, manifest, 20ms), "flapping initial connection");
    const std::vector<wire::Pick> remote{{0, 0, 0, .5f}};
    const std::vector<int> rows{0};
    const std::vector<float> input(wire::dimension);
    const std::array delays{250ms, 500ms, 1000ms};
    for (unsigned attempt = 0; attempt < 4; ++attempt) {
        std::vector<float> answer;
        expect(worker.begin(attempt, remote, rows, input.data(), wire::dimension) &&
               !worker.finish(answer) && !worker.available(), "first reply times out after every handshake");
        if (attempt == delays.size()) break;
        const auto failed_at = wire::Clock::now();
        while (!worker.available() && wire::Clock::now() < failed_at + 3s) {
            worker.refresh();
            std::this_thread::sleep_for(2ms);
        }
        expect(worker.available() && wire::Clock::now() - failed_at >= delays[attempt],
               "handshake alone must not clear the exponential retry delay");
    }
    server.get();
    expect(metrics.timeouts == 4 && metrics.restores == 3 && metrics.connected == 0,
           "record each timeout and recovered connection");
}
}  // namespace

void exercise_legacy_environment() {
    const auto same = [](const char* value, const char* expected) {
        return value && std::string_view(value) == expected;
    };
    ::unsetenv("MAYA_DS4_EXPERT_SERVER_MAP");
    ::unsetenv("MAYA_DS4_EXPERT_SERVER_PP_PEER");
    ::unsetenv("MAYA_DS4_EXPERT_SERVER_TP1");
    ::setenv("MAYA_DS4_USB4_MAP", "decode.tsv", 1);
    ::setenv("MAYA_DS4_EVO_PP_PEER", "fe80::2", 1);
    ::setenv("MAYA_DS4_USB4_TP1", "1", 1);
    ::unsetenv("MAYA_DS4_EXPERT_SERVER_PINNED_IO");
    ::setenv("MAYA_DS4_USB4_WORKER_PINNED_IO", "1", 1);
    expect(same(wire::env("MAYA_DS4_EXPERT_SERVER_PINNED_IO"), "1"), "old worker pinned-I/O name");
    expect(same(wire::env("MAYA_DS4_EXPERT_SERVER_MAP"), "decode.tsv"), "old decode-link name");
    expect(same(wire::env("MAYA_DS4_EXPERT_SERVER_PP_PEER"), "fe80::2"), "old prefill name");
    expect(!wire::env("MAYA_DS4_EXPERT_SERVER_TP1"), "decode-link prefix only for the decode link");
    ::setenv("MAYA_DS4_EXPERT_SERVER_MAP", "new.tsv", 1);
    expect(same(wire::env("MAYA_DS4_EXPERT_SERVER_MAP"), "new.tsv"), "new name wins");
    for (const char* name : {"MAYA_DS4_EXPERT_SERVER_MAP", "MAYA_DS4_USB4_MAP", "MAYA_DS4_EVO_PP_PEER", "MAYA_DS4_USB4_TP1",
                             "MAYA_DS4_USB4_WORKER_PINNED_IO"})
        ::unsetenv(name);
}

void exercise_exact_decode_split() {
    // Every subset of the held picks, scored by the same cost model, against the solver's choice.
    constexpr std::size_t capacity = 16;
    constexpr int wire_bytes = 4096 * 2 * int(sizeof(float));
    std::mt19937 random(20261205);
    for (int trial = 0; trial < 2000; ++trial) {
        const int route_rows = 1 + int(random() % wire::exact_decode_max_rows);
        const int count = 1 + int(random() % 12);
        std::vector<wire::DecodePickCost> picks;
        for (int i = 0; i < count; ++i)
            picks.push_back({int(random() % 5) - 1, int(random() % route_rows)});
        const int cpu_us = wire::profile_cpu_pick_us(route_rows);
        const auto cost = [&](const std::vector<bool>& remote, bool& admissible) {
            int sent = 0, experts = 0;
            unsigned rows = 0, slots = 0;
            for (int i = 0; i < count; ++i) {
                if (!remote[i]) continue;
                ++sent;
                rows |= 1u << picks[i].row;
                if (!(slots & (1u << picks[i].slot))) ++experts;
                slots |= 1u << picks[i].slot;
            }
            admissible = sent == 0 || experts >= 2 || sent < count;
            return std::max((count - sent) * cpu_us, wire::finish_us(std::popcount(rows), sent, experts, wire_bytes));
        };
        std::vector<int> held;
        for (int i = 0; i < count; ++i)
            if (picks[i].slot >= 0) held.push_back(i);
        int best = std::numeric_limits<int>::max();
        for (unsigned subset = 0; subset < (1u << held.size()); ++subset) {
            std::vector<bool> remote(count);
            for (std::size_t j = 0; j < held.size(); ++j) remote[held[j]] = subset >> j & 1;
            bool admissible = false;
            const int time = cost(remote, admissible);
            if (admissible) best = std::min(best, time);
        }
        const auto chosen = wire::optimal_decode<capacity>(picks, route_rows, false, wire_bytes);
        std::vector<bool> remote(count);
        for (int i = 0; i < count; ++i) {
            expect(!chosen[i] || picks[i].slot >= 0, "exact split sends only held experts");
            remote[i] = chosen[i];
        }
        bool admissible = false;
        expect(cost(remote, admissible) == best && admissible, "exact split reaches the modelled minimum");
    }
    // One held expert leaves work local to overlap with; two can take every pick.
    const std::vector<wire::DecodePickCost> single{{3, 0}, {3, 0}};
    const auto one = wire::optimal_decode<capacity>(single, 1, false, wire_bytes);
    expect(!(one[0] && one[1]), "a single remote expert keeps a residual");
}

void exercise_fitted_decode_split() {
    constexpr std::size_t capacity = 30;
    const wire::FittedSplitCosts costs;
    // (the time a choice takes, by the cost model; sent[i] for each pick)
    auto time_of = [&](std::span<const wire::FittedPick> picks, const std::array<bool, capacity>& sent) {
        std::vector<int> local_e, remote_e;
        int local_p = 0, remote_p = 0;
        unsigned rows = 0;
        for (std::size_t i = 0; i < picks.size(); ++i) {
            if (sent[i]) {
                expect(picks[i].slot >= 0, "only held picks are sent");
                remote_e.push_back(picks[i].expert), ++remote_p, rows |= 1u << picks[i].row;
            } else {
                local_e.push_back(picks[i].expert), ++local_p;
            }
        }
        auto distinct = [](std::vector<int> v) {
            std::sort(v.begin(), v.end());
            return int(std::unique(v.begin(), v.end()) - v.begin());
        };
        return std::max(costs.cpu_us(distinct(local_e), local_p),
                         costs.remote_us(std::popcount(rows), distinct(remote_e), remote_p));
    };
    std::mt19937 random(7);
    double worst = 1.0;
    for (int trial = 0; trial < 400; ++trial) {
        const int rows = 1 + int(random() % 5);
        std::vector<wire::FittedPick> picks;
        for (int r = 0; r < rows; ++r)
            for (int k = 0; k < 6; ++k) {
                const int expert = int(random() % 10);   // (few experts: rows share them)
                if (random() % 4 == 0) continue;          // (the GPUs hold some)
                bool seen = false;
                for (const auto& p : picks) seen |= p.expert == expert && p.row == r;
                if (seen) continue;
                picks.push_back({expert, expert % 3 == 0 ? -1 : expert, r});
            }
        if (picks.empty()) continue;
        const auto chosen = wire::fitted_decode<capacity>(picks, rows, costs);
        // an expert sent in a row of the frame is sent in every row of the frame that has it
        unsigned frame_rows = 0;
        for (std::size_t i = 0; i < picks.size(); ++i)
            if (chosen[i]) frame_rows |= 1u << picks[i].row;
        for (std::size_t i = 0; i < picks.size(); ++i)
            for (std::size_t j = 0; j < picks.size(); ++j)
                if (chosen[i] && picks[j].expert == picks[i].expert && (frame_rows & (1u << picks[j].row)))
                    expect(chosen[j], "an expert is sent whole within the frame's rows");
        // the optimum over every row mask and every set of held experts, sent whole within the mask
        std::vector<int> held;
        for (const auto& p : picks)
            if (p.slot >= 0 && std::find(held.begin(), held.end(), p.expert) == held.end()) held.push_back(p.expert);
        int best = time_of(picks, {});
        for (unsigned mask = 1; mask < (1u << rows); ++mask)
            for (unsigned set = 1; set < (1u << held.size()); ++set) {
                std::array<bool, capacity> sent{};
                for (std::size_t i = 0; i < picks.size(); ++i)
                    for (std::size_t h = 0; h < held.size(); ++h)
                        if ((set & (1u << h)) && picks[i].expert == held[h] && (mask & (1u << picks[i].row)))
                            sent[i] = true;
                best = std::min(best, time_of(picks, sent));
            }
        const int got = time_of(picks, chosen);
        expect(got <= time_of(picks, {}), "never worse than all local");
        worst = std::max(worst, double(got) / double(best));
    }
    expect(worst <= 1.10, "the fitted split is within 10% of the exhaustive optimum");
    std::printf("fitted split: worst %.3f of the optimum over 400 random calls\n", worst);
    const auto parsed = wire::FittedSplitCosts::parse("1,2,3,4,5,6,7,8,9,10");
    expect(parsed.cpu_base_us == 1 && parsed.transport_us[4] == 8 && parsed.remote_extra_pick_us == 10,
           "the cost override parses");
    expect(wire::FittedSplitCosts::parse("1,2,x").cpu_expert_us == 395, "a bad override keeps the defaults");
}

void exercise_peer_policy() {
    const auto ip = [](const char* text) {
        in6_addr address{};
        expect(inet_pton(AF_INET6, text, &address) == 1, "test address");
        return address;
    };
    wire::PeerPolicy cable;
    expect(cable.problem().empty(), "default policy serves");
    expect(cable.admits(ip("fe80::1"), "thunderbolt0") && cable.admits(ip("fe80::1"), "thunderbolt1"),
           "default admits link-local peers on any Thunderbolt link");
    expect(!cable.admits(ip("fe80::1"), "eth0"), "default rejects other interfaces");
    expect(!cable.admits(ip("2001:db8::1"), "thunderbolt0"), "routable peers are never admitted");
    expect(std::string_view(cable.shown_interface()) == "thunderbolt0", "default interface");

    wire::PeerPolicy named;
    expect(named.set_interface("thunderbolt1") && named.problem().empty(), "a named Thunderbolt link needs no list");
    expect(named.admits(ip("fe80::1"), "thunderbolt1") && !named.admits(ip("fe80::1"), "thunderbolt0"),
           "a named interface matches exactly");

    wire::PeerPolicy ethernet;
    expect(ethernet.set_interface("enp5s0") && !ethernet.problem().empty(), "Ethernet without an allowlist refuses");
    expect(ethernet.allow("fe80::2") && ethernet.problem().empty(), "an allowlisted Ethernet link serves");
    expect(ethernet.admits(ip("fe80::2"), "enp5s0"), "allowlisted peer admitted");
    expect(!ethernet.admits(ip("fe80::3"), "enp5s0"), "other peers on the link rejected");
    expect(!ethernet.admits(ip("fe80::2"), "thunderbolt0"), "allowlisted peer on another link rejected");

    wire::PeerPolicy invalid;
    for (const char* name : {"", ".", "..", "../etc", "a/b", "has space", "sixteen-chars-xx"})
        expect(!invalid.set_interface(name), "unsafe interface name rejected");
    for (const char* peer : {"192.0.2.1", "2001:db8::1", "fe80::1%eth0", "not-an-address"})
        expect(!invalid.allow(peer), "only bare link-local peers can be allowlisted");
}

int main() {
    try {
        exercise_legacy_environment();
        exercise_peer_policy();
        exercise_prefill_pack();
        exercise_tp1_decode_balance();
        exercise_exact_decode_split();
        exercise_fitted_decode_split();
        exercise_tp1_prefill_finish();
        exercise_reconnect();
        exercise_exl3_handshake();
        exercise_flapping();
        exercise_newest_connection();
        for (auto fault : {Fault::none, Fault::disconnect, Fault::wrong_sequence, Fault::nonfinite, Fault::send_failure})
            exercise(fault);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
