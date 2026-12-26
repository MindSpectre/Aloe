# Window reopening verification

The production change is commit `379712aac09a669a002ac49e8c27d7c3b0bb7e1b` on `fix/tcp-window-reopen`. This experiment branch includes that commit and the standalone harness. For the stack before the fix with the same replay driver, check out `e62af67` in a separate worktree.

Both 16-flow batches now finish with the original echo loop. All [12 checks](replays.csv) returned the full expected data, closed every connection and left no packet loans, connection slots or pending timers. Release, ASan with UBSan, and release with `ALOE_TEST_GENERAL_ACKS` all passed with software and emulated offload checksums. The steps column counts simulated loop steps including setup and teardown. It is independent of wall time.

The fix changes the sequence comparison threshold after a successful zero-window probe only when the recorded sequence lies beyond the currently advertised receive edge. It leaves acknowledgement ordering and send credit intact. The five new unit cases run in both checksum modes. Before the change, the three progress cases failed in both modes. Both negative controls already passed. With the change, all ten tests pass.

The follow-up test budget is shorter than the eight-hour baseline. A second ASan process covers later batches from the same workload, beginning at batch 600,000. Its results must be reported separately because both processes can cover some of the same batches. The original eight-hour run remains a failed run.
