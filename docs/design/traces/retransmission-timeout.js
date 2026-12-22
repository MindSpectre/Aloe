Aloe.trace({
  "id": "retransmission-timeout",
  "title": "Retransmission timeout",
  "summary": "One segment, never acknowledged, to a peer without SACK. The wheel fires the connection's RTO: what is out is marked lost, the connection enters the loss state with a window of one segment, the head's own packet goes again and the RTO doubles. The second expiry repeats it. The ACK that echoes the last resend ends the backoff and the episode.",
  "script": "tests/scenarios/tcp/rto/data-retransmitted-after-rto.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    14,
    24
  ],
  "lanes": [
    "peer",
    "app",
    "lifecycle",
    "ack",
    "transmitter",
    "wheel"
  ],
  "initial": {},
  "steps": [
    {
      "lane": "app",
      "call": "BasicRunner::try_accept",
      "at": "fixtures/scenario/run/runner.cpp",
      "text": "The handshake, as the Passive open trace follows it, with no SACK and a zero round trip: the RTO is rto_min, 200 ms.",
      "set": {
        "connection": {
          "state": "Established",
          "mss": 1448,
          "snd.una": 1,
          "snd.nxt": 1
        },
        "congestion": {
          "cwnd": 14480,
          "recovery": "Open",
          "in_flight": 0,
          "lost_bytes": 0
        },
        "rtt": {
          "srtt": 0,
          "rto": 200000,
          "retransmit_count": 0
        },
        "retransmission": {
          "queue": []
        }
      },
      "line": 14
    },
    {
      "lane": "transmitter",
      "from": "app",
      "call": "Transmitter::commit",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "100 bytes at 0 ms, kept as entry #0 and lent, as the Send and acknowledge trace follows. The first send into an empty queue arms the connection's wheel timer as the RTO; without SACK there is no tail probe first.",
      "wire": {
        "dir": "out",
        "segment": "P. 1:101(100) ack 1 win 65535 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "packets": {
          "P1": "1:101 · entry #0 · lent"
        },
        "connection": {
          "snd.nxt": 101
        },
        "congestion": {
          "in_flight": 100
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:101",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "timers": {
          "timer": "Retransmit, at 200 ms"
        }
      },
      "line": 17
    },
    {
      "lane": "wheel",
      "call": "TimerWheel::advance",
      "at": "common/loop/timer/timer_wheel.hpp",
      "text": "Nothing comes back. The loop checks the wheel every step. Within the same 1 ms tick it returns immediately if the due list is empty. At 200 ms the connection's node is due. The wheel unlinks it and calls its function, Stack::on_timer_fired, which finds the block the node belongs to.",
      "see": "docs/architecture/loop.md#key-types"
    },
    {
      "lane": "lifecycle",
      "from": "wheel",
      "call": "Lifecycle::on_timer",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "Every timer goes through the Lifecycle, since an expiry may end the connection: the Transmitter handles it by its kind, Retransmit here, and says whether the retries or the user timeout ran out."
    },
    {
      "lane": "transmitter",
      "from": "lifecycle",
      "call": "Transmitter::on_retransmit_timeout",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The user timeout and data_retries allow another attempt. mark_timeout marks everything outstanding lost. The retry count stays at zero until TX accepts the resend.",
      "set": {
        "retransmission": {
          "queue": [
            {
              "range": "1:101",
              "packet": "P1",
              "reported": false,
              "lost": true,
              "lent": true
            }
          ]
        },
        "congestion": {
          "lost_bytes": 100,
          "in_flight": 0
        },
        "timers": {
          "timer": null
        }
      },
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "transmitter",
      "call": "LossRecovery::on_timeout",
      "at": "common/tcp/connection/detail/loss_recovery.hpp",
      "text": "The loss state, until an ACK covers SND.NXT, 101. The first expiry of a run sets the policy's target, max(flight / 2, 2 × MSS) = 2896, and the window falls to one segment, 1448 (RFC 5681's loss window).",
      "set": {
        "congestion": {
          "recovery": "Loss",
          "ssthresh": 2896,
          "cwnd": 1448,
          "recover": 101
        }
      },
      "see": "docs/architecture/tcp.md#congestion-control"
    },
    {
      "lane": "transmitter",
      "call": "Transmitter::submit_head",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "resend() reuses the packet returned by the device. TX accepts it, so the lost mark clears and submit_head charges one retry. RttEstimator::back_off doubles the RTO to 400 ms. If the send had stalled, the same timer would have handled the local wait first.",
      "wire": {
        "dir": "out",
        "segment": "P. 1:101(100) ack 1 win 65535 <nop,nop,TS val 200 ecr 100>"
      },
      "set": {
        "retransmission": {
          "queue": [
            {
              "range": "1:101",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "congestion": {
          "lost_bytes": 0,
          "in_flight": 100
        },
        "rtt": {
          "retransmit_count": 1,
          "rto": 400000
        },
        "timers": {
          "timer": "Retransmit, at 600 ms"
        }
      },
      "line": 18
    },
    {
      "lane": "transmitter",
      "from": "wheel",
      "call": "Transmitter::on_retransmit_timeout",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "At 600 ms the second expiry takes the same path: the retry count is 2, the state stays Loss and the target stays, since only a run's first expiry sets it. The resend carries TS val 600 and the RTO doubles to 800 ms.",
      "wire": {
        "dir": "out",
        "segment": "P. 1:101(100) ack 1 win 65535 <nop,nop,TS val 600 ecr 100>"
      },
      "set": {
        "rtt": {
          "rto": 800000,
          "retransmit_count": 2
        },
        "timers": {
          "timer": "Retransmit, at 1400 ms"
        }
      },
      "line": 19
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::on_acknowledged",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The peer's ACK echoes 600, the last resend. The entry is freed. It was sent three times, so Karn's rule takes no sample from it, but the echo names the transmission answered: a sample of one tick, 1 ms, and SRTT 125 µs. The sample recomputes the RTO, which ends the backoff: 200.125 ms. The retry count clears.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 101 win 65535 <nop,nop,TS val 100 ecr 600>"
      },
      "set": {
        "packets": {
          "P1": null
        },
        "connection": {
          "snd.una": 101
        },
        "retransmission": {
          "queue": []
        },
        "congestion": {
          "in_flight": 0
        },
        "rtt": {
          "srtt": 125,
          "rto": 200125,
          "retransmit_count": 0
        }
      }
    },
    {
      "lane": "ack",
      "call": "AckProcessor::end_on_this_ack",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "101 covers the loss point: the state is Open again. In the loss state the policy hears the ACK first, but 100 bytes never filled the one-segment window, so slow start adds nothing and the window stays at 1448. Nothing is in flight; the timer stops. An echo older than the first resend would instead have shown the timeout needless and undone it.",
      "set": {
        "congestion": {
          "recovery": "Open",
          "recover": null
        },
        "timers": {
          "timer": null
        }
      },
      "line": 20
    },
    {
      "lane": "lifecycle",
      "from": "app",
      "call": "Lifecycle::shutdown_write",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "Two seconds later the program closes: the FIN, on its reserved node, kept and lent like data.",
      "wire": {
        "dir": "out",
        "segment": "F. 101:101(0) ack 1 win 65535 <nop,nop,TS val 2600 ecr 100>"
      },
      "set": {
        "connection": {
          "state": "FinWait1",
          "snd.nxt": 102
        },
        "retransmission": {
          "queue": [
            {
              "range": "101:102",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "congestion": {
          "in_flight": 1
        },
        "timers": {
          "timer": "Retransmit"
        }
      },
      "line": 23
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::acknowledge_data",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The FIN's ACK frees it and samples a zero round trip: SRTT 109 µs. FinWait2.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 102 win 65535 <nop,nop,TS val 100 ecr 2600>"
      },
      "set": {
        "connection": {
          "state": "FinWait2",
          "snd.una": 102
        },
        "retransmission": {
          "queue": []
        },
        "congestion": {
          "in_flight": 0
        },
        "rtt": {
          "srtt": 109,
          "rto": 200109
        },
        "timers": {
          "timer": null
        }
      },
      "line": 24
    }
  ]
});
