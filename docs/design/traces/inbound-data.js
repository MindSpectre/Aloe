Aloe.trace({
  "id": "inbound-data",
  "title": "Inbound data",
  "summary": "Two segments in order and two reads. Each segment's packet is held on the connection's receive queue, not copied; the ACK goes at the flush; a read is a view over the held packets, and consuming it returns them to the pool. The window the ACKs offer follows RFC 1122's rule against silly windows, and a read sends an update of its own only when it would at least double the window on offer.",
  "script": "tests/scenarios/tcp/data/inbound-data-is-acked-at-flush.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    13,
    21
  ],
  "lanes": [
    "peer",
    "app",
    "queue",
    "ipv4",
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
      "text": "The handshake runs as the Passive open trace follows it, with two differences: this peer offers neither SACK nor window scaling, and the script pins receive_segments to 4. The budget is half of 4 slots of 1448 bytes, 2896, so the SYN-ACK offered 2896 and the edge stands at 2897. The silly-window threshold is min(budget / 2, MSS), 1448: the edge moves only by that much or more.",
      "set": {
        "connection": {
          "state": "Established",
          "mss": 1448,
          "timestamps": true,
          "sack": false,
          "window_scaling": false,
          "snd.una": 1,
          "snd.nxt": 1
        },
        "receive": {
          "rcv.nxt": 1,
          "edge offered": 2897,
          "rcv.wnd": 2896,
          "receive_budget": 2896,
          "unread": 0,
          "held": [],
          "out_of_order_segments": 0
        }
      },
      "line": 13,
      "see": "docs/architecture/tcp.md#configuration"
    },
    {
      "lane": "queue",
      "from": "peer",
      "call": "ShardQueue::receive",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "1000 bytes arrive in a burst, in a packet of the queue's pool.",
      "wire": {
        "dir": "in",
        "segment": "P. 1:1001(1000) ack 1 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P1": "1000 bytes · the burst"
        }
      }
    },
    {
      "lane": "ipv4",
      "from": "queue",
      "call": "Input::receive",
      "at": "common/net/ipv4/stack/detail/ipv4_input.hpp",
      "text": "IPv4 checks the frame and moves the packet into its TCP list.",
      "set": {
        "packets": {
          "P1": "1000 bytes · IPv4's TCP list"
        }
      }
    },
    {
      "lane": "stack",
      "from": "ipv4",
      "call": "Stack::process",
      "at": "common/tcp/stack/tcp_stack.hpp",
      "text": "This trace uses queued delivery. The TCP brick takes the list and records the stamp. TcpOptions::parse_aligned_timestamps returns the timestamp value and echo to the receiver. After PAWS, it recognizes PSH and ACK at RCV.NXT with 1000 bytes inside the window and skips the general sequence check. The optional third argument to process offers eligible in-order bytes directly to a callback."
    },
    {
      "lane": "receiver",
      "from": "stack",
      "call": "Receiver::receive_synchronized",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "The receiver finds the established connection. It can reuse its last slot when that slot is indexed and the remote address and both ports match. PAWS passes (TS 100 is not older than TS.Recent), and the sequence check finds the payload at RCV.NXT and inside the edge: in order. Its ACK of 1 is acceptable and moves nothing on the send side, where nothing is in flight.",
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "receiver",
      "call": "ReceiveQueue::hold",
      "at": "common/tcp/connection/detail/receive_queue.hpp",
      "text": "receive_payload checks that the peer has not closed, that nothing waits above a gap and that the connection holds fewer than receive_segments packets. With queued delivery, hold() moves the packet handle into the connection's reserved node and records the payload length and offset of 66 bytes. A direct handler consuming all the bytes would leave the reserve untouched. RCV.NXT and the unread count move by 1000. Nothing was copied.",
      "set": {
        "packets": {
          "P1": "1000 bytes · receive queue, held at offset 66"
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
      "lane": "receiver",
      "call": "AckPolicy::on_data",
      "at": "common/tcp/connection/detail/ack_policy.hpp",
      "text": "Readable is raised. The ACK policy decides when to answer: nothing refused ahead, nothing held above, no delayed ACK configured, and 1000 bytes is less than a full segment, so Flush: the block goes on the stack's ACK list. Every second full-sized segment would be answered at once.",
      "set": {
        "events": {
          "flags": "Readable",
          "on lists": "event, ACK"
        }
      },
      "see": "docs/architecture/tcp.md#configuration"
    },
    {
      "lane": "app",
      "from": "stack",
      "call": "Stack::poll_event",
      "at": "common/tcp/stack/tcp_stack.hpp",
      "text": "The loop drains Readable. A program would read now or later; the event is an edge and does not come again for the same bytes.",
      "set": {
        "events": {
          "flags": null,
          "on lists": "ACK",
          "drained": "Readable"
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "stack",
      "call": "Transmitter::send_pure_ack",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "Stack::flush walks the ACK list and sends one pure ACK. Its window: the budget less what is unread would put the edge at 1001 + 1896 = 2897, no further than the edge already offered, so the edge stays and the field states 2897 - 1001 = 1896. A pure ACK is a fresh packet, sent and forgotten.",
      "wire": {
        "dir": "out",
        "segment": ". 1:1(0) ack 1001 win 1896 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "receive": {
          "rcv.wnd": 1896
        },
        "events": {
          "on lists": null,
          "drained": null
        }
      },
      "line": 16,
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "app",
      "call": "Connection::unread",
      "at": "common/tcp/connection/tcp_connection.hpp",
      "text": "The program calls unread() to borrow a ReadView. Each chunk points into one held packet. Here size_bytes() reports 1000 bytes, which the script reads. A decoder could parse them in place.",
      "set": {
        "packets": {
          "P1": "1000 bytes · receive queue · read through the view"
        }
      }
    },
    {
      "lane": "receiver",
      "from": "app",
      "call": "Receiver::consume",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "consume(1000) returns the packet to the device and restores the connection's reservation. Should a window update go now? Only when the window the budget allows, here 2896, is at least twice the window on offer, 1896, and moves the edge by the threshold: Linux's doubling rule. It is not, so nothing is sent.",
      "set": {
        "packets": {
          "P1": null
        },
        "receive": {
          "unread": 0,
          "held": []
        },
        "shard": {
          "nodes_available": 2048
        }
      },
      "line": 17
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::receive_payload",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "The next 1000 bytes take the same path and are held as P2. Readable again, and Flush again.",
      "wire": {
        "dir": "in",
        "segment": "P. 1001:2001(1000) ack 1 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P2": "1000 bytes · receive queue, held"
        },
        "receive": {
          "rcv.nxt": 2001,
          "unread": 1000,
          "held": [
            {
              "range": "1001:2001",
              "packet": "P2"
            }
          ]
        },
        "events": {
          "flags": "Readable",
          "on lists": "event, ACK"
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
      "text": "At the flush: the budget would put the edge at 2001 + 1896 = 3897, only 1000 past the edge offered, short of the 1448 threshold. RFC 1122 says not to advertise a small advance, so the edge stays at 2897 and the window shrinks to what is left of it, 896.",
      "wire": {
        "dir": "out",
        "segment": ". 1:1(0) ack 2001 win 896 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "receive": {
          "rcv.wnd": 896
        },
        "events": {
          "flags": null,
          "on lists": null
        }
      },
      "line": 19
    },
    {
      "lane": "receiver",
      "from": "app",
      "call": "ReceiveWindow::update_due",
      "at": "common/tcp/connection/detail/receive_window.hpp",
      "text": "The second read consumes P2. Now the budget allows 2896 from RCV.NXT, an edge at 4897, 2000 past the one offered and at least twice the 896 on offer: an update is due, and the block goes on the ACK list.",
      "set": {
        "packets": {
          "P2": null
        },
        "receive": {
          "unread": 0,
          "held": []
        },
        "events": {
          "on lists": "ACK"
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
      "text": "The flush sends the window update, a pure ACK of the same number stating the whole budget, 2896. The edge moves to 4897.",
      "wire": {
        "dir": "out",
        "segment": ". 1:1(0) ack 2001 win 2896 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "receive": {
          "rcv.wnd": 2896,
          "edge offered": 4897
        },
        "events": {
          "on lists": null
        }
      },
      "line": 21
    }
  ]
});
