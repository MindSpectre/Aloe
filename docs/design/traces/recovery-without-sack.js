Aloe.trace({
  "id": "recovery-without-sack",
  "title": "Recovery without SACK",
  "summary": "Ten segments fill the window and the first is lost. This peer has no SACK, so each duplicate ACK stands for one segment it holds. The third marks the head lost: fast retransmit, at once and before any timer, under PRR's proportional step. The ACK of everything ends recovery with the window at the target; then the program closes.",
  "script": "tests/scenarios/tcp/recovery/fast-retransmit-on-three-dupacks.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    16,
    36
  ],
  "lanes": [
    "peer",
    "app",
    "lifecycle",
    "ack",
    "transmitter"
  ],
  "initial": {},
  "steps": [
    {
      "lane": "app",
      "call": "BasicRunner::try_accept",
      "at": "fixtures/scenario/run/runner.cpp",
      "text": "The handshake, as the Passive open trace follows it. This peer offers no SACK and states an MSS of 1000, so a segment carries 988 bytes and the window starts at ten of them, 9880.",
      "set": {
        "connection": {
          "state": "Established",
          "sack": false,
          "mss": 988,
          "snd.una": 1,
          "snd.nxt": 1
        },
        "congestion": {
          "cwnd": 9880,
          "recovery": "Open",
          "in_flight": 0,
          "lost_bytes": 0,
          "duplicate_acks": 0
        },
        "rtt": {
          "srtt": 0,
          "rto": 200000
        },
        "retransmission": {
          "queue": [],
          "queued_segments": 0
        }
      },
      "line": 16
    },
    {
      "lane": "transmitter",
      "from": "app",
      "call": "Transmitter::commit",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "A write of 9880 leaves as ten segments of 988, the whole window, in one burst: ten entries, each its own packet, each lent. Without SACK there is no tail probe; the first send armed the RTO.",
      "wire": {
        "dir": "out",
        "segment": "P. 8893:9881(988) ack 1 win 65535 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "connection": {
          "snd.nxt": 9881
        },
        "congestion": {
          "in_flight": 9880
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:989",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "989:1977",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "1977:2965",
              "packet": "P3",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "2965:3953",
              "packet": "P4",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "3953:4941",
              "packet": "P5",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "4941:5929",
              "packet": "P6",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "5929:6917",
              "packet": "P7",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "6917:7905",
              "packet": "P8",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "7905:8893",
              "packet": "P9",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "8893:9881",
              "packet": "P10",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ],
          "queued_segments": 10
        },
        "timers": {
          "timer": "Retransmit, at +200 ms"
        }
      },
      "line": 28
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "LossRecovery::count_duplicate",
      "at": "common/tcp/connection/detail/loss_recovery.hpp",
      "text": "The peer got everything but the first segment and answers each arrival with ACK 1. The first such ACK: no data, no advance, the same window, data in flight, so a duplicate, counted. Without SACK nothing says which segment arrived, so each duplicate stands for one: what is in flight reads 9880 - 988 = 8892 (Linux's tcp_add_reno_sack).",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 1 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "congestion": {
          "duplicate_acks": 1,
          "in_flight": 8892
        }
      },
      "line": 29,
      "see": "docs/architecture/tcp.md#congestion-control"
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "LossRecovery::count_duplicate",
      "at": "common/tcp/connection/detail/loss_recovery.hpp",
      "text": "The second duplicate: two segments held, 7904 in flight. Still Open; the window does not move.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 1 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "congestion": {
          "duplicate_acks": 2,
          "in_flight": 7904
        }
      },
      "line": 30
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::update_recovery",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The third duplicate. In Open, without SACK, the third is the signal (RFC 5681's fast retransmit), provided its ACK is past the last episode's point, so one loss is not repaired twice.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 1 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "congestion": {
          "duplicate_acks": 3,
          "in_flight": 6916
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "ack",
      "call": "Transmitter::mark_head_lost",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The head, 1:989, is marked lost: it owes a resend, and it no longer counts as in flight. 9880 - 2964 held - 988 lost = 5928.",
      "set": {
        "retransmission": {
          "queue": [
            {
              "range": "1:989",
              "packet": "P1",
              "reported": false,
              "lost": true,
              "lent": true
            },
            {
              "range": "989:1977",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "1977:2965",
              "packet": "P3",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "2965:3953",
              "packet": "P4",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "3953:4941",
              "packet": "P5",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "4941:5929",
              "packet": "P6",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "5929:6917",
              "packet": "P7",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "6917:7905",
              "packet": "P8",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "7905:8893",
              "packet": "P9",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "8893:9881",
              "packet": "P10",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "congestion": {
          "lost_bytes": 988,
          "in_flight": 5928
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "ack",
      "call": "Transmitter::begin_recovery",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "Recovery begins, its point SND.NXT, 9881. NewReno's target is max(9880 / 2, 2 × 988) = 4940. Without SACK, RecoverFS is the flight, 9880. 5928 in flight is above the target, so PRR takes its proportional step: ceil(988 × 4940 / 9880) = 494 more may go, a window of 5928 + 494 = 6422. Enough for the resend.",
      "set": {
        "congestion": {
          "recovery": "Recovery",
          "ssthresh": 4940,
          "cwnd": 6422,
          "recover": 9881,
          "RecoverFS": 9880
        }
      },
      "see": "docs/architecture/tcp.md#congestion-control"
    },
    {
      "lane": "transmitter",
      "call": "Transmitter::resend_lost",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The head's packet is still lent, so the device is asked to reclaim: the fabric gives back every finished loan at once. The headers are written over the old ones and the same packet is lent again; the mark clears and the resend counts against PRR. Had the device kept it, the resend would wait for the flush, and past retransmit_defers go as a copy.",
      "wire": {
        "dir": "out",
        "segment": "P. 1:989(988) ack 1 win 65535 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "retransmission": {
          "queue": [
            {
              "range": "1:989",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "989:1977",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "1977:2965",
              "packet": "P3",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "2965:3953",
              "packet": "P4",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "3953:4941",
              "packet": "P5",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "4941:5929",
              "packet": "P6",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "5929:6917",
              "packet": "P7",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "6917:7905",
              "packet": "P8",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "7905:8893",
              "packet": "P9",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "8893:9881",
              "packet": "P10",
              "reported": false,
              "lost": false,
              "lent": false
            }
          ]
        },
        "congestion": {
          "lost_bytes": 0,
          "in_flight": 6916
        }
      },
      "line": 32,
      "see": "docs/architecture/device.md#concepts-in-device"
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::acknowledge_data",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The resend fills the hole and the peer acknowledges everything. All ten entries are freed. The head was sent twice, so Karn's rule takes no sample from the entries; the echoed timestamp gives one of a single tick, 1 ms, and SRTT moves an eighth of the way to it, 125 µs.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 9881 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "connection": {
          "snd.una": 9881
        },
        "retransmission": {
          "queue": [],
          "queued_segments": 0
        },
        "congestion": {
          "in_flight": 0
        },
        "rtt": {
          "srtt": 125,
          "rto": 200125
        }
      }
    },
    {
      "lane": "ack",
      "call": "AckProcessor::end_on_this_ack",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "9881 covers the recovery point: the episode ends with the window at the target, 4940, and the connection is Open. With nothing in flight the timer stops. PRR spreading a deeper reduction over several ACKs, which this one-hole episode does not need, is what recovery/prr-spreads-the-reduction.pkt shows.",
      "set": {
        "congestion": {
          "recovery": "Open",
          "cwnd": 4940,
          "duplicate_acks": 0,
          "recover": null,
          "RecoverFS": null
        },
        "timers": {
          "timer": null
        }
      },
      "line": 33,
      "see": "docs/architecture/tcp.md#congestion-control"
    },
    {
      "lane": "lifecycle",
      "from": "app",
      "call": "Lifecycle::shutdown_write",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "Two seconds later the program closes. The FIN takes the node Established set aside, so it is queued and kept like data, and the state is FinWait1. The Close trace follows this.",
      "wire": {
        "dir": "out",
        "segment": "F. 9881:9881(0) ack 1 win 65535 <nop,nop,TS val 2000 ecr 100>"
      },
      "set": {
        "connection": {
          "state": "FinWait1",
          "snd.nxt": 9882
        },
        "retransmission": {
          "queue": [
            {
              "range": "9881:9882",
              "packet": "P11",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ],
          "queued_segments": 1
        },
        "congestion": {
          "in_flight": 1
        },
        "timers": {
          "timer": "Retransmit"
        }
      },
      "line": 35
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::acknowledge_data",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The FIN's ACK frees its entry. It left once, so it gives a sample from its own send, zero, and SRTT falls to 109 µs. The peer has not closed: FinWait2.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 9882 win 65535 <nop,nop,TS val 100 ecr 2000>"
      },
      "set": {
        "connection": {
          "state": "FinWait2",
          "snd.una": 9882
        },
        "retransmission": {
          "queue": [],
          "queued_segments": 0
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
      "line": 36
    }
  ]
});
