Aloe.trace({
  "id": "close",
  "title": "Close",
  "summary": "We close first. The FIN takes the retransmission node Established set aside, so a full queue never keeps a connection from closing; it is kept and lent like data. The peer's ACK of it moves us to FinWait2, its own FIN is answered at once, and Closed is raised only after that last ACK has left. Releasing the connection gives the slot back. There is no TIME_WAIT in this phase.",
  "script": "tests/scenarios/tcp/close/local-close-then-remote-fin.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    10,
    26
  ],
  "lanes": [
    "peer",
    "app",
    "receiver",
    "lifecycle",
    "ack",
    "transmitter"
  ],
  "initial": {
    "shard": {
      "nodes_available": 2048,
      "send_nodes_available": 2048
    }
  },
  "steps": [
    {
      "lane": "app",
      "call": "BasicRunner::try_accept",
      "at": "fixtures/scenario/run/runner.cpp",
      "text": "The handshake, as the Passive open trace follows it. Established set one send node aside for the FIN: the shard's free count shows it.",
      "set": {
        "connection": {
          "state": "Established",
          "snd.una": 1,
          "snd.nxt": 1
        },
        "congestion": {
          "in_flight": 0
        },
        "receive": {
          "rcv.wnd": 65535
        },
        "retransmission": {
          "queue": [],
          "queued_segments": 0,
          "FIN node": "set aside"
        },
        "shard": {
          "send_nodes_available": 2047
        }
      },
      "line": 10
    },
    {
      "lane": "lifecycle",
      "from": "app",
      "call": "Lifecycle::close",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "close() in Established: FinWait1. The FIN takes its sequence number, SND.NXT, whether or not it can leave now, so the timer can always resend it; enqueue_fin puts it on the node set aside, not one of the shard's free ones.",
      "set": {
        "connection": {
          "state": "FinWait1",
          "snd.nxt": 2
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:2",
              "flags": "F.",
              "packet": "none yet",
              "reported": false,
              "lost": false,
              "lent": false
            }
          ],
          "queued_segments": 1,
          "FIN node": "in use"
        },
        "congestion": {
          "in_flight": 1
        }
      },
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "transmitter",
      "from": "lifecycle",
      "call": "Transmitter::transmit_entry",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The peer's window covers the FIN's number, so it goes now: a packet from allocate(), the headers written behind the frame template, lent to the device and kept in the entry. Nothing else was in flight, so the RTO is armed for it. Had the window been closed, the FIN would wait in the queue and zero-window probes would run.",
      "wire": {
        "dir": "out",
        "segment": "F. 1:1(0) ack 1 win 65535 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "packets": {
          "P1": "the FIN · queue entry #0 · lent"
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:2",
              "flags": "F.",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "timers": {
          "timer": "Retransmit, at +200 ms"
        }
      },
      "line": 13
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::acknowledge_data",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The peer acknowledges the FIN. Its entry is freed like any other, and its node goes back to the shard: no reservation remains. Nothing is in flight, so the timer stops.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 2 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P1": null
        },
        "connection": {
          "snd.una": 2
        },
        "congestion": {
          "in_flight": 0
        },
        "retransmission": {
          "queue": [],
          "queued_segments": 0,
          "FIN node": null
        },
        "timers": {
          "timer": null
        },
        "shard": {
          "send_nodes_available": 2048
        }
      }
    },
    {
      "lane": "lifecycle",
      "from": "receiver",
      "call": "Lifecycle::fin_acknowledged",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "receive_ack sees our FIN acknowledged: FinWait2. Our side is done; the peer may still send data, and the receive side takes it as before.",
      "set": {
        "connection": {
          "state": "FinWait2"
        }
      },
      "line": 14
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::receive_fin",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "The peer's FIN, in order at RCV.NXT. take_fin moves RCV.NXT past it; nothing above it is kept and no SACK block is reported any more.",
      "wire": {
        "dir": "in",
        "segment": "F. 1:1(0) ack 2 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "receive": {
          "rcv.nxt": 2,
          "peer closed": true
        }
      }
    },
    {
      "lane": "lifecycle",
      "from": "receiver",
      "call": "Lifecycle::peer_closed",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "PeerClosed is raised. In FinWait2 the close waits only on the ACK of this FIN, so the ACK goes at once, and the connection is marked to finish once it has left.",
      "set": {
        "events": {
          "flags": "PeerClosed",
          "finish_pending": true
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "receiver",
      "call": "Transmitter::send_pure_ack",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The ACK of the FIN. Its window is one byte smaller, 65534: the FIN took a sequence number, and the edge offered stays where it was.",
      "wire": {
        "dir": "out",
        "segment": ". 2:2(0) ack 2 win 65534 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "receive": {
          "rcv.wnd": 65534
        }
      }
    },
    {
      "lane": "lifecycle",
      "from": "receiver",
      "call": "Lifecycle::maybe_finish",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "The last ACK left, so the connection finishes: set_closed disarms both timers, drops what is left of the queue and releases anything held above a gap, and Closed is raised. A FIN-WAIT-2 timer and TIME_WAIT are the next part of phase 2.",
      "set": {
        "connection": {
          "state": "Closed"
        },
        "events": {
          "flags": "PeerClosed, Closed",
          "finish_pending": null
        }
      },
      "see": "docs/roadmap.md"
    },
    {
      "lane": "app",
      "from": "lifecycle",
      "call": "Lifecycle::release",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "The loop drains PeerClosed and Closed, and the program releases the connection, which it owned since Accepted. free_slot erases the flow key from the flow table, returns any held packets and gives the slot back to the table; the block is cleared for the next open.",
      "set": {
        "connection": {
          "state": null,
          "snd.una": null,
          "snd.nxt": null,
          "slot": "free"
        },
        "events": {
          "flags": null
        },
        "receive": {
          "rcv.nxt": null,
          "rcv.wnd": null,
          "peer closed": null
        }
      },
      "line": 16
    },
    {
      "lane": "app",
      "call": "Stack::unlisten",
      "at": "common/tcp/stack/tcp_stack.hpp",
      "text": "Five quiet seconds: nothing is resent, since a closed connection has no timer. Then the listener closes and its port is free.",
      "set": {
        "shard": {
          "listening": null
        }
      },
      "line": 26
    }
  ]
});
