# DeepSeek expert server

`maya-expert-server` holds some of DeepSeek's routed experts on a
second machine and runs them for the lead over TCP. It was called the
USB4 or Evo worker (`maya-ds4-tcp-worker`) before; the old
`MAYA_DS4_USB4_*` and `MAYA_DS4_EVO_*` variables, the `--evo-*` doctor
options and `-DMAYA_BUILD_DS4_TCP_WORKER=ON` are still accepted.

A Linux Maya lead can send some DeepSeek Q4_K_XL CPU-fallback
expert work to a second Linux host with a Radeon iGPU. The expert server
loads its selected experts once. The lead sends activations, expert
IDs and router weights, then combines the server's partial sums
with local work. The lead retains its CPU fallback weights and
can finish the same decode step if the connection fails.

This opt-in path targets the DeepSeek V4.1 Flash 1017 MXFP4 expert
geometry and a tensor-parallel Linux ROCm lead. The tested server
was Strix Halo `gfx1151`. The transport requires little-endian
hosts and a trusted direct link. By default that is USB4: both sides
use `thunderbolt0`, and the server accepts peers on any `thunderbolt*`
interface. See [Other links](#other-links) for Ethernet. The model
and prompt stay on the lead. Routed activations and metadata cross
the link without encryption or authentication.

## Build and prepare the pack

In a configured Maya ROCm build, enable
`-DMAYA_BUILD_EXPERT_SERVER=ON` on the helper and build the
`maya-expert-server` target. The target links OpenSSL Crypto to
verify the resident expert payload at startup. For example, with
a system ROCm SDK and its OpenSSL development headers installed:

```sh
cmake -S . -B build-worker -DMAYA_ENABLE_CUDA=OFF -DMAYA_ENABLE_HIP=ON \
  -DMAYA_PREFILL_MMQ=ON -DCMAKE_HIP_ARCHITECTURES=gfx1151 \
  -DMAYA_BUILD_EXPERT_SERVER=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-worker --target maya-expert-server -j
```

Use the normal ROCm build of `maya-ds4` on the lead. Write an ordered
text file containing one `layer expert` pair per line from your
residency selection. Export from the same Q4_K_XL pack the lead uses.

```sh
python3 tools/ds4/export_tcp_experts.py /path/to/pack experts.txt /path/to/export
```

Each selected expert takes 18,800,640 bytes plus server overhead.
Copy `experts.bin` and `experts.map` together to the expert server. Keep
the identical map on the lead. The expert server verifies the digest on
the first line of the map against the loaded weights, and the lead
uses that digest in the connection handshake.

## Launch

Use the server's IPv6 link-local address without the scope suffix as
the first argument. The expert server and lead both resolve the scope from
their local `thunderbolt0` interface unless another link is configured
([Other links](#other-links)).

```sh
build-worker/maya-expert-server fe80::1234 45581 /path/to/experts.bin /path/to/experts.map
```

Wait for the expert server to report readiness. Add the following to the
lead's engine environment, substituting the same address and port.

```sh
export MAYA_DS4_EXPERT_SERVER_PEER=fe80::1234
export MAYA_DS4_EXPERT_SERVER_PORT=45581
export MAYA_DS4_EXPERT_SERVER_MAP=/path/to/experts.map
export MAYA_DS4_EXPERT_SERVER_TIMEOUT_US=12000
```

Start `maya-ds4` normally. All three connection settings are required
to activate offload. The lead prints the connection outcome and reports
sent, answered and fallback counts when the CPU lane exits. Following a
bad reply, timeout or disconnect, it closes the lane and recomputes the
original CPU job. A background handshake reconnects that lane while
other work continues. The lead re-resolves the Thunderbolt interface
index and checks carrier before a link-local reconnect. A new connection
supersedes the prior session on its listener. Server sessions wait for
the next request without an idle deadline. TCP keepalive uses a
two-second idle period, one-second probe interval, three probes and a
five-second user timeout. The expert server still gives active requests two
seconds. The MTP draft lane and unsupported model geometries use the
local path. Grouped speculative target verification can use offload.

Run the host-only regression with `ctest -R ds4_expert_server_decode_test` from
a tests-enabled build. It covers normal replies, truncated replies,
wrong sequence IDs, nonfinite results, reconnect, and a superseded
idle reader. With OpenSSL Crypto available, run `ds4_expert_server_weights_test`
to check segmented weight loading and integrity validation.

## GPU clocks

Pin the expert server's GPU to its high power level. Under the amdgpu
default, `auto`, a Strix Halo iGPU drops to about 600 MHz whenever it is
idle for a few milliseconds, and decode leaves gaps like that between
frames. Server traces of the local R4 profile showed each frame after
3 ms or more of idle taking about 2.3 times as long as a warm one (for one
row and one pick, 470 µs instead of 182 µs). In two alternating A/B pairs,
`high` cut server p95 by about 35%, made decode 4–5% faster per step and
left prefill unchanged. On that host idle GPU power rose from 4.2 W to 6.6 W.

Set it for the running session as root:

```sh
for f in /sys/bus/pci/drivers/amdgpu/*/power_dpm_force_performance_level; do
  echo high > "$f"
done
```

The setting reverts to `auto` on reboot and on a GPU reset. To apply it at
boot, install a root oneshot unit such as
`/etc/systemd/system/maya-amdgpu-dpm-high.service`:

```ini
[Unit]
Description=Pin amdgpu DPM to high for the Maya expert server
After=systemd-modules-load.service
Before=multi-user.target

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'for f in /sys/bus/pci/drivers/amdgpu/*/power_dpm_force_performance_level; do echo high > "$f"; done'
ExecStop=/bin/sh -c 'for f in /sys/bus/pci/drivers/amdgpu/*/power_dpm_force_performance_level; do echo auto > "$f"; done'

[Install]
WantedBy=multi-user.target
```

Then run `sudo systemctl enable --now maya-amdgpu-dpm-high.service`. The
expert server prints `GPU power level: high` at startup, or a warning
with the current level. `python3 tools/ds4/doctor.py --expert-server-ssh HOST
--expert-server-service UNIT` reports the level of every amdgpu device on
the server and gives the command to fix it.

## Experimental prefill server

The same export format can be used for prefill. Start the expert server on
a dedicated port with the prefill arithmetic selected:

```sh
build-worker/maya-expert-server fe80::1234 45582 /path/to/experts.bin /path/to/experts.map --prefill
export MAYA_DS4_EXPERT_SERVER_PP_PEER=fe80::1234
export MAYA_DS4_EXPERT_SERVER_PP_PORT=45582
export MAYA_DS4_EXPERT_SERVER_PP_MAP=/path/to/experts.map
```

Prefill uses a gfx1151 expert server and two RDNA4 tensor-parallel ranks on
the lead with MXFP4 experts, the E8M0 FP8 prefill mode and pinned
packed expert shards. It can offload lightly routed experts whose
uploads have yet to be submitted on either rank. Both ranks retain
their local weights. On a failed RPC, both recompute the selected
shards before continuing, and later work stays local. Prefill and
decode have independent connections and distinct handshakes. Use
`--prefill-port` to serve both lanes with one resident set. The expert server
serializes use of the shared device buffers. The separate
`--prefill` mode can still serve prefill alone.

```sh
build-worker/maya-expert-server fe80::1234 45782 /path/to/weights.segments \
  /path/to/experts.map --segments --prefill-port 45821
```

Segment list rows use the format `<sha256> <path>`. Supply the files in
exact manifest order and split on expert boundaries. Startup verifies
each segment and the combined digest in the map before either listener
reports ready. The local R4 serving profile uses one 5,939-expert,
104 GiB set and the identical map on both hosts.

The connection gives each frame a 24 ms deadline. Set
`MAYA_DS4_EXPERT_SERVER_PP_TIMEOUT_US` to override it. Prefill reuses a pinned
host activation buffer per active chunk when possible. Set
`MAYA_DS4_EXPERT_SERVER_PP_PINNED=0` to compare pageable staging, or set
`MAYA_DS4_EXPERT_SERVER_PP_TRACE=1` to record the staging and join timings.
Both wire directions use FP32.

On the server, set `MAYA_DS4_EXPERT_SERVER_PINNED_IO=1` to receive decode
requests and send replies through one page-locked host buffer pair
instead of pageable memory. The server then logs
`Decode staging: pinned_io=1`. It applies to a decode-only server and to
the decode listener of a `--prefill-port` server. Prefill sessions keep
their own pageable buffers. A `--prefill` server ignores the setting. The
old name `MAYA_DS4_USB4_WORKER_PINNED_IO` still works.

On the lead, `MAYA_DS4_EXPERT_SERVER_DECODE_BALANCE=3` splits MXFP4 decode
steps of 1–5 rows between the CPU lane and the expert server instead of
sending every held pick. For each step it picks the rows, experts and
pick count that minimize the later of the two finish times, using the
measured transport and per-pick CPU costs in
`ds4_expert_server_finish_time.hpp`. A frame with a single expert still
leaves work on the CPU lane. The lead logs
`ds4: expert server decode split: exact for 1-5 rows`. Wider steps, the
single-GPU TP1 path and EXL3 keep their own dispatch. The old name
`MAYA_DS4_EVO_DECODE_BALANCE` still works. Other values print a note and
keep the default dispatch.

`MAYA_DS4_EXPERT_SERVER_DECODE_BALANCE=4` uses the same split with costs
fitted to measured decode calls. It charges the CPU lane per distinct
expert, because an expert's weights are read once for all of its rows. It
charges the expert server per row, per expert and per extra pick. An expert
is sent whole or not at all within the frame's rows. Override the costs with
`MAYA_DS4_EXPERT_SERVER_SPLIT_COSTS=cpu_base,cpu_expert,cpu_extra_pick,t1,t2,t3,t4,t5,remote_expert,remote_extra_pick`
(microseconds; `t1`–`t5` are the transport for 1–5 rows). The lead logs the
costs in use. On three R9700s with a Strix Halo expert server and the expert
cache, modes 3 and 4 ran at the same speed in a 16-run paired test, so mode 3
stays the recommended setting.

The default prefill admission considers batches of at least 2,048
rows. Set `MAYA_DS4_EXPERT_SERVER_PP_SHORT_MAX_ROWS=1024` to consider batches of
2–1,024 rows instead. Add `MAYA_DS4_EXPERT_SERVER_PP_BALANCE=1` to trim admitted
short-tail frames until their predicted finish fits the remaining
local copy window. Both settings apply only when the prefill endpoint
is configured. Verify routing and model quality for each serving
profile. See [local R9700 settings](LOCAL-R9700-SETTINGS.md) for the
RDNA4 lead profile tested with the shared expert server.

## Expert cache

With the expert cache, the server's slots follow the lead's recent decode routing instead of a fixed map. The lead
counts the routed experts its CPU lane computes during decode, as a score that decays with decode work, not time. When
an expert outside the server scores higher than the server's coldest held expert by a margin, the lead asks the server
to load it into that slot. The server reads the expert from a store holding every expert and checks the expert's
SHA-256. Nothing crosses the link but the request.

Each pick names its slot together with the slot's generation. The server answers a frame that names a generation it no
longer holds with a stale reply (no rows), and the lead computes those picks itself. A slot that changes while a frame
is in flight therefore costs time, never a wrong result. The decode and prefill connections share one table.

Export the store on the lead, streamed to the server (all 15,360 experts, about 289 GB):

```sh
python tools/ds4/export_expert_store.py /path/to/pack --index experts.store.index --stdout | \
  ssh expert-server 'cat > /path/experts.store'
scp experts.store.index expert-server:/path/experts.store.index
```

Start the server with the store, a control port and a file for its slot table. The table is saved after every load, and
a restart reloads it from the store, so the server comes back with the experts it held:

```sh
build-worker/maya-expert-server fe80::1234 45782 /path/to/weights.segments /path/to/experts.map --segments \
  --prefill-port 45821 --store /path/experts.store --control-port 45823 --cache-state /path/slots.state
```

On the lead, set `MAYA_DS4_EXPERT_CACHE=1` and `MAYA_DS4_EXPERT_SERVER_CONTROL_PORT=45823` with the usual decode
settings. Without them, or against a server without a control port, the map's slots stay fixed. The lead reports the
share of CPU-lane decode picks the server held, and its loads, once a minute:

```text
ds4: expert cache: 71.4% of 52310 CPU-lane decode picks held by the expert server; 212 loads (41.2 ms each), 0 failed, 0 stale replies in all
```

| Lead setting | Default | Meaning |
| --- | ---: | --- |
| `MAYA_DS4_EXPERT_CACHE_HALF_LIFE` | 100000 | CPU-lane decode picks for a pick's weight to halve |
| `MAYA_DS4_EXPERT_CACHE_MARGIN` | 1.25 | A newcomer must score above the coldest held expert times this, plus the bonus |
| `MAYA_DS4_EXPERT_CACHE_BONUS` | 4 | Picks |
| `MAYA_DS4_EXPERT_CACHE_INTERVAL_MS` | 100 | Minimum time between loads |

Loads copy on their own non-blocking stream, so a load never waits for decode work or holds it up. An earlier build
copied on a blocking stream and read each slot back through pageable memory on the default stream. Within minutes of
loading it put the server's decode kernels into a lasting slow state (about 130 ms a step instead of 55, with the GPU
waiting rather than computing). On the server, `MAYA_DS4_EXPERT_CACHE_VERIFY=1` reads each loaded slot back and
compares it with the store's bytes. It is for diagnosis; leave it off while serving (the store's SHA-256 already checks
every read).
The cache holds MXFP4 experts only. `tests/ds4_expert_server_cache_test.cpp` covers the table, policy, saved state,
control wire, stale replies and the store without a GPU.

## Other links

Both sides use IPv6 link-local addresses only, so the server is never
reachable through a router. To use a link other than `thunderbolt0`:

- On the lead, set `MAYA_DS4_EXPERT_SERVER_INTERFACE` to the interface
  name (for example `enp5s0`). It applies to the decode and prefill
  connections and to the carrier check before each reconnect.
- On the server, add `--interface enp5s0`. A named interface is matched
  exactly. An interface that is not `thunderbolt*` may be shared with
  other hosts, so the server refuses to start unless it also gets at
  least one `--allow-peer` with the lead's link-local address:

```sh
build-worker/maya-expert-server fe80::1234 45782 /path/to/weights.segments \
  /path/to/lead-map.tsv --segments --interface enp5s0 --allow-peer fe80::abcd
```

`--allow-peer` may be repeated. It is an address filter, not
authentication: any host on the same segment that can claim the lead's
link-local address can still connect. Use a direct cable or a segment
you trust. `python3 tools/ds4/doctor.py` pings link-local peers on the
same interface the lead uses.
