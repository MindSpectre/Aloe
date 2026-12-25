Aloe.trace({
  "id": "above-a-gap",
  "title": "Above a gap",
  "summary": "Two segments arrive above two gaps and are held, as the packets they came in, on a second chain ordered by sequence; each is answered at once with SACK blocks, newest first. The segments that fill the gaps join the held run to the in-order chain by moving nodes, not bytes, and each block leaves as RCV.NXT passes it. The read sees one stream.",
  "script": "tests/scenarios/tcp/sack/blocks-leave-as-the-gap-fills.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    12,
    24
  ],
  "lanes": [
    "peer",
    "app",
    "stack",
    "receiver",
    "transmitter"
  ],
  "initial": {
    "shard": {
      "nodes_available": 2048
    }
  },
  "steps": [
    {
      "lane": "app",
      "call": "BasicRunner::try_accept",
      "at": "fixtures/scenario/run/runner.cpp",
      "text": "The handshake runs as the Passive open trace follows it: SACK in use, window scaling both ways (we shift by 3), a budget of 370688 bytes. The SYN-ACK offered 65535 unscaled, so the edge stands at 65536.",
      "set": {
        "connection": {
          "state": "Established",
          "mss": 1448,
          "sack": true,
          "window_scaling": true,
          "window_shift": 3
        },
        "receive": {
          "rcv.nxt": 1,
          "rcv.wnd": 65535,
          "receive_budget": 370688,
          "unread": 0,
          "held": [],
          "out_of_order_segments": 0,
          "out_of_order_bytes": 0,
          "above the gap": []
        }
      },
      "line": 12
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::receive_payload",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "The first 1000 bytes use the connection's reserved receive node. All 2048 shared nodes are still available. The ACK is due at the flush.",
      "wire": {
        "dir": "in",
        "segment": "P. 1:1001(1000) ack 1 win 512 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P1": "1:1001 · receive queue"
        },
        "receive": {
          "rcv.nxt": 1001,
          "unread": 1000,
          "held": [
            {
              "range": "1:1001",
              "packet": "P1"
            }
          ]
        },
        "shard": {
          "nodes_available": 2048
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "stack",
      "call": "Transmitter::send_pure_ack",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The flush's ACK states the budget less what is unread, 369688, in units of 8: 46211. The edge moves to 370689.",
      "wire": {
        "dir": "out",
        "segment": ". 1:1(0) ack 1001 win 46211 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "receive": {
          "rcv.wnd": 369688,
          "edge offered": 370689
        }
      },
      "line": 15
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::receive_synchronized",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "Bytes 2001 to 3001 arrive while 1001 to 2001 are missing. The sequence number differs from RCV.NXT, so the receiver uses the general sequence check. The payload fits inside the edge above a gap. Its ACK is checked as any other, then receive_above_gap.",
      "wire": {
        "dir": "in",
        "segment": "P. 2001:3001(1000) ack 1 win 512 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P2": "2001:3001 · Receiver"
        }
      },
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "receiver",
      "call": "ReassemblyQueue::insert",
      "at": "common/tcp/connection/detail/reassembly_queue.hpp",
      "text": "The packet is held on the reassembly queue, a second chain of nodes from the same pool, kept in sequence order; overlaps are trimmed and duplicates reported. Both chains count against receive_segments. SackBlocks::held records the range, the newest block first.",
      "set": {
        "packets": {
          "P2": "2001:3001 · reassembly queue"
        },
        "receive": {
          "above the gap": [
            {
              "range": "2001:3001",
              "packet": "P2"
            }
          ],
          "out_of_order_segments": 1,
          "out_of_order_bytes": 1000,
          "sack blocks": "2001:3001"
        },
        "shard": {
          "nodes_available": 2047
        }
      }
    },
    {
      "lane": "receiver",
      "call": "AckPolicy::on_out_of_order",
      "at": "common/tcp/connection/detail/ack_policy.hpp",
      "text": "When to answer: with SACK, the first three segments above a gap since RCV.NXT last moved are answered at once, three duplicate ACKs being what starts a peer's fast retransmit; any more wait for the flush. This is the first: at once."
    },
    {
      "lane": "transmitter",
      "from": "receiver",
      "call": "Transmitter::send_pure_ack",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "A duplicate ACK of 1001 that restates the edge, 46211, and carries the SACK option beside the timestamps: up to three blocks fit there, four without timestamps.",
      "wire": {
        "dir": "out",
        "segment": ". 1:1(0) ack 1001 win 46211 <nop,nop,TS val 0 ecr 100,nop,nop,sack 2001:3001>"
      },
      "line": 17
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "SackBlocks::held",
      "at": "common/tcp/connection/detail/sack_blocks.hpp",
      "text": "Bytes 4001 to 5001 arrive above a second gap: held the same way, answered at once, the second of three. The blocks go newest first, so the ACK reports 4001:5001, then 2001:3001.",
      "wire": {
        "dir": "in",
        "segment": "P. 4001:5001(1000) ack 1 win 512 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P3": "4001:5001 · reassembly queue"
        },
        "receive": {
          "above the gap": [
            {
              "range": "2001:3001",
              "packet": "P2"
            },
            {
              "range": "4001:5001",
              "packet": "P3"
            }
          ],
          "out_of_order_segments": 2,
          "out_of_order_bytes": 2000,
          "sack blocks": "4001:5001, 2001:3001"
        },
        "shard": {
          "nodes_available": 2046
        }
      },
      "line": 19
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::receive_below_held",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "1001 to 2001 fills the first gap. In order, on a connection that holds something above: the packet is held on the receive queue as P4, and Readable is raised once for it and the run it joins.",
      "wire": {
        "dir": "in",
        "segment": "P. 1001:2001(1000) ack 1 win 512 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P4": "1001:2001 · receive queue"
        },
        "receive": {
          "rcv.nxt": 2001,
          "unread": 2000,
          "held": [
            {
              "range": "1:1001",
              "packet": "P1"
            },
            {
              "range": "1001:2001",
              "packet": "P4"
            }
          ]
        },
        "shard": {
          "nodes_available": 2045
        }
      }
    },
    {
      "lane": "receiver",
      "call": "Receiver::join",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "join() takes the run that now follows RCV.NXT, 2001:3001, off the reassembly queue and splices it onto the receive queue: the node moves chains, the packet never moves. RCV.NXT jumps to 3001, and SackBlocks::advanced drops the block RCV.NXT passed.",
      "set": {
        "packets": {
          "P2": "2001:3001 · receive queue"
        },
        "receive": {
          "rcv.nxt": 3001,
          "unread": 3000,
          "held": [
            {
              "range": "1:1001",
              "packet": "P1"
            },
            {
              "range": "1001:2001",
              "packet": "P4"
            },
            {
              "range": "2001:3001",
              "packet": "P2"
            }
          ],
          "above the gap": [
            {
              "range": "4001:5001",
              "packet": "P3"
            }
          ],
          "out_of_order_segments": 1,
          "out_of_order_bytes": 1000,
          "sack blocks": "4001:5001"
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "receiver",
      "call": "Transmitter::send_pure_ack",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "Data below what is held above is acknowledged at once. The ACK of 3001 reports what is still held, 4001:5001. Its window: the budget less what is unread puts the edge at 3001 + 367688 = 370689, where it already stands, so the field is (370689 - 3001) / 8 = 45961.",
      "wire": {
        "dir": "out",
        "segment": ". 1:1(0) ack 3001 win 45961 <nop,nop,TS val 0 ecr 100,nop,nop,sack 4001:5001>"
      },
      "set": {
        "receive": {
          "rcv.wnd": 367688
        }
      },
      "line": 21
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::join",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "3001 to 4001 fills the second gap: held as P5, then join takes 4001:5001 too. RCV.NXT is 5001, nothing is held above and no block is left, so the ACK at once carries no SACK option: ack 5001, win (370689 - 5001) / 8 = 45711.",
      "wire": {
        "dir": "in",
        "segment": "P. 3001:4001(1000) ack 1 win 512 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P3": "4001:5001 · receive queue",
          "P5": "3001:4001 · receive queue"
        },
        "receive": {
          "rcv.nxt": 5001,
          "unread": 5000,
          "rcv.wnd": 365688,
          "held": [
            {
              "range": "1:1001",
              "packet": "P1"
            },
            {
              "range": "1001:2001",
              "packet": "P4"
            },
            {
              "range": "2001:3001",
              "packet": "P2"
            },
            {
              "range": "3001:4001",
              "packet": "P5"
            },
            {
              "range": "4001:5001",
              "packet": "P3"
            }
          ],
          "above the gap": [],
          "out_of_order_segments": 0,
          "out_of_order_bytes": 0,
          "sack blocks": null
        },
        "shard": {
          "nodes_available": 2044
        }
      },
      "line": 23
    },
    {
      "lane": "receiver",
      "from": "app",
      "call": "Receiver::consume",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "The read's view walks five packets in sequence order, two of which arrived out of order, and consume(5000) frees them all. The budget would now offer 370688, more than the threshold past the edge but less than twice the 365688 on offer: no update of its own.",
      "set": {
        "packets": {
          "P1": null,
          "P2": null,
          "P3": null,
          "P4": null,
          "P5": null
        },
        "receive": {
          "unread": 0,
          "held": []
        },
        "shard": {
          "nodes_available": 2048
        }
      },
      "line": 24
    }
  ]
});
