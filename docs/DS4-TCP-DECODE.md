# Decode expert offload over USB4 TCP

A Linux Maya lead can send some DeepSeek Q4_K_XL CPU-fallback
expert work to a second Linux host with a Radeon iGPU. The worker
loads its selected experts once. The lead sends activations, expert
IDs and router weights, then combines the worker's partial sums
with local work. The lead retains its CPU fallback weights and
can finish the same decode step if the connection fails.

This opt-in path targets the DeepSeek V4.1 Flash 1017 MXFP4 expert
geometry and a tensor-parallel Linux ROCm lead. The tested worker
was Strix Halo `gfx1151`. The transport requires little-endian
hosts and a trusted direct USB4 link on `thunderbolt0`. The model
and prompt stay on the lead. Routed activations and metadata cross
the cable without encryption.

## Build and prepare the pack

In a configured Maya ROCm build, enable
`-DMAYA_BUILD_DS4_TCP_WORKER=ON` on the helper and build the
`maya-ds4-tcp-worker` target. The target links OpenSSL Crypto to
verify the resident expert payload at startup. For example, with
a system ROCm SDK and its OpenSSL development headers installed:

```sh
cmake -S . -B build-worker -DMAYA_ENABLE_CUDA=OFF -DMAYA_ENABLE_HIP=ON \
  -DMAYA_PREFILL_MMQ=ON -DCMAKE_HIP_ARCHITECTURES=gfx1151 \
  -DMAYA_BUILD_DS4_TCP_WORKER=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build-worker --target maya-ds4-tcp-worker -j
```

Use the normal ROCm build of `maya-ds4` on the lead. Write an ordered
text file containing one `layer expert` pair per line from your
residency selection. Export from the same Q4_K_XL pack the lead uses.

```sh
python3 tools/ds4/export_tcp_experts.py /path/to/pack experts.txt /path/to/export
```

Each selected expert takes 18,800,640 bytes plus worker overhead.
Copy `experts.bin` and `experts.map` together to the worker. Keep
the identical map on the lead. The worker verifies the digest on
the first line of the map against the loaded weights, and the lead
uses that digest in the connection handshake.

## Launch

Use the worker's IPv6 link-local address without the scope suffix as
the first argument. The worker and lead both resolve the scope from
their local `thunderbolt0` interface.

```sh
build-worker/maya-ds4-tcp-worker fe80::1234 45581 /path/to/experts.bin /path/to/experts.map
```

Wait for the worker to report readiness. Add the following to the
lead's engine environment, substituting the same address and port.

```sh
export MAYA_DS4_USB4_PEER=fe80::1234
export MAYA_DS4_USB4_PORT=45581
export MAYA_DS4_USB4_MAP=/path/to/experts.map
export MAYA_DS4_USB4_TIMEOUT_US=12000
```

Start `maya-ds4` normally. All three connection settings are required
to activate offload. The lead prints the connection outcome and reports
sent, answered and fallback counts when the CPU lane exits. Following a
bad reply, timeout or disconnect, it closes the lane and recomputes the
original CPU job. Restart the lead to reconnect. Prefill, the MTP draft
lane, and model modes outside the supported expert geometry use the
existing local path. Speculative target verification can use offload.

Run the host-only regression with `ctest -R ds4_tcp_decode_test` from
a tests-enabled build. It covers normal replies, truncated replies,
wrong sequence IDs, nonfinite results and send failure.
