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

The next independent candidates are `experiment/single-send` and `experiment/persistent-receive`.
Both start with direct delivery in the brick and the runtime. The first asks how much a single
in-place send saves over prepare and commit. The second asks how much a reader saves by remaining
armed between fully consumed offers. Compare each to its own parent using the same application.
Record instructions and latency through both TX acceptance and the end of the step.
