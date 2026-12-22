# TCP experiments

The local branch `experiment/adopted` points to the last accepted baseline. Start each candidate
there. Advance that branch to a candidate only after adoption. If a candidate is dropped, leave
the baseline in place and keep the measurements with the candidate. When two siblings both look
useful, rerun the second on top of the first before attributing a combined gain.

| Base | Change | Decision | Evidence |
|---|---|---|---|
| `d94e35e` | Ordinary ACKs and single-entry retirement, `6377719` | Kept in the baseline | [ACK measurements](tick-to-trade.md) |
| `4f2eec6` | Direct delivery to a brick callback, `fa4b1a7` | Adopted on `experiment/direct-bricks` | [TCP](../architecture/tcp.md) |
| `28482ef` | Direct delivery to a one-shot receive sender, `46fec15` | Adopted on `experiment/direct-runtime` | [Runtime](../architecture/runtime.md#direct-receive) |
| `e551c49` | Single-operation send, `a8749e6` | Adopted from `experiment/single-send` | [Writer](../architecture/tcp.md#sending-one-segment-in-place) · [Measurements](tick-to-trade.md#single-operation-send-on-2026-12-21) |
| `e551c49` | Persistent receive, `4fd9862` | Adopted from `experiment/persistent-receive` | [Reader](../architecture/runtime.md#persistent-receive) · [Measurements](tick-to-trade.md#persistent-receive-on-2026-12-21) |
| `8f0f7bb` | Empty packet cleanup, `31f4ceb` | Adopted from `experiment/empty-packet` | [Measurements](tick-to-trade.md#empty-packet-cleanup-on-2026-12-22) |
| `8f0f7bb` | In-place retransmission nodes, `d685869` | Adopted from `experiment/retransmission-node` | [Measurements](tick-to-trade.md#retransmission-node-reuse-on-2026-12-22) |
| `39a1f81` | Skip surplus credit checks, `7e039c4` | Adopted from `experiment/ack-credit` | [Credit](tick-to-trade.md#ack-credit-after-a-full-drain-on-2026-12-22) |
| `39a1f81` | Separate ordinary ACK handling, `0d07209` | Adopted from `experiment/ack-boundaries` | [Dispatch](tick-to-trade.md#ack-dispatch-retirement-and-delivery-samples-on-2026-12-22) |

## ACK credit and dispatch adopted on 2026-12-22

The current baseline combines `fcb0d77` and `4915695`. The one-flow direct brick used
3,943 instructions to TX, down from 4,153. The two changes overlap by seven instructions.
Median TX latency in the software ring moved from 290 to 270 ns for the brick and held at
300 ns for the persistent runtime. Use the combined implementation as the next control.

## Packet and node baseline adopted on 2026-12-22

The merge at `39a1f81` combined `aed5b9c` and `aa5ed2e`. Both started at `8f0f7bb`.
In the previous combined trial, the direct brick used 4,153 instructions to TX for one active
connection, down from 4,455. The persistent runtime used 4,345, down from 4,753. The savings
overlap because an in-place queue entry also removes work on empty packet handles.

## In-place send and persistent receive adopted on 2026-12-22

Both branches started at `e551c49`. Their merge at `8f0f7bb` combined `28ead95` and `8763874`.

For fixed-size replies use `try_send(n, writer)` with the direct brick callback or the runtime's
`receive_each(handler)`. Keep `prepare` and `commit` for variable-length encoding and `receive`
for a task that needs a completion after each offer.

The [combined measurements](results/2026-12-21-4fd9862-persistent.csv) use variant `both`. At 256 established connections the full step took 5,033 instructions
and 360 ns at p50, down from 5,827 and 410 ns. TX acceptance took 340 ns at p50, down from
360 ns. These software-ring measurements used one outstanding request globally. For the brick,
the [single-binary control](results/2026-12-21-a8749e6-send-layout.csv) and separate builds
agreed on the instruction saving but differed on the direction of the latency change.
