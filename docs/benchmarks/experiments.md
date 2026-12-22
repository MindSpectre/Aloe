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

## Combined baseline adopted on 2026-12-22

Both branches started at `e551c49`. The adopted baseline combines their tips `28ead95` and
`8763874`. Start the next experiment from `experiment/adopted` so it includes both changes.

For fixed-size replies use `try_send(n, writer)` with the direct brick callback or the runtime's
`receive_each(handler)`. Keep `prepare` and `commit` for variable-length encoding and `receive`
for a task that needs a completion after each offer.

Use the [combined measurements](results/2026-12-21-4fd9862-persistent.csv) (variant `both`)
as the runtime reference. At 256 established connections the full step took 5,033 instructions
and 360 ns at p50, down from 5,827 and 410 ns. TX acceptance took 340 ns at p50, down from
360 ns. These software-ring measurements used one outstanding request globally. For the brick,
the [single-binary control](results/2026-12-21-a8749e6-send-layout.csv) and separate builds
agreed on the instruction saving but differed on the direction of the latency change.
