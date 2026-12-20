Aloe.trace({
  "id": "passive-open",
  "title": "Passive open",
  "summary": "A peer's SYN, from the burst it arrives in to the connection the program accepts: the IP brick sorts it out, the Receiver finds no flow and a listener, the Lifecycle takes a slot and numbers the ISN, the Transmitter keeps the SYN-ACK in the retransmission queue and lends its packet to the device, and the peer's ACK frees it. Then one segment of data, held as the packet it came in.",
  "script": "tests/scenarios/tcp/handshake/passive-open-negotiates-sack-and-window-scale.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    11,
    14
  ],
  "lanes": [
    "peer",
    "app",
    "queue",
    "ipv4",
    "stack",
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
      "call": "Stack::listen",
      "at": "common/tcp/stack/tcp_stack.hpp",
      "text": "The program listens. The script's socket and bind are bookkeeping in the runner; listen(3, 1) is tcp::Stack::listen, which puts port 8080 in the connection table's listeners. Nothing else exists yet: every slot, node and list was allocated when the stack was built.",
      "set": {
        "shard": {
          "listening": "port 8080"
        }
      },
      "line": 6,
      "see": "docs/architecture/tcp.md#key-types"
    },
    {
      "lane": "queue",
      "from": "peer",
      "call": "ShardQueue::receive",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "The SYN arrives. The loop asks the shard's queue for a burst; the device fills packets from the queue's own pool, one frame each. From here on the frame is moved, never copied.",
      "wire": {
        "dir": "in",
        "segment": "S 0:0(0) win 65535 <mss 1460,sackOK,TS val 100 ecr 0,nop,wscale 7>"
      },
      "set": {
        "packets": {
          "P1": "the SYN's frame · the burst"
        }
      },
      "see": "docs/architecture/loop.md#key-types"
    },
    {
      "lane": "ipv4",
      "from": "queue",
      "call": "Input::receive",
      "at": "common/net/ipv4/stack/detail/ipv4_input.hpp",
      "text": "Ipv4::process hands each frame to its input part: an Ethernet header for our MAC, an IPv4 header that parses, a checksum the device verified or the brick computes, a source that is not a martian, a destination that is ours and no fragment. TCP to our unicast address is moved, packet and all, into the TCP list as an Ipv4Datagram. IP calls nobody above it.",
      "set": {
        "packets": {
          "P1": "the SYN · IPv4's TCP list"
        }
      },
      "see": "docs/architecture/net.md#key-types"
    },
    {
      "lane": "stack",
      "from": "ipv4",
      "call": "Stack::process",
      "at": "common/tcp/stack/tcp_stack.hpp",
      "text": "The loop passes ip.received(Tcp) to the TCP brick. Stack::process records the stamp every connection reads until the next process, publishes the retry hints that waited, and hands each datagram to the Receiver."
    },
    {
      "lane": "receiver",
      "from": "stack",
      "call": "Receiver::on_datagram",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "The header and its options are parsed; the MSS, SACK-permitted and the window scale mean something only on a SYN. The checksum is checked, then the flow key (remote address and port, local port) is looked up in the flow table under the hash the card's RSS gave. No flow, a SYN without ACK, and port 8080 listens: a passive open."
    },
    {
      "lane": "receiver",
      "call": "Receiver::passive_open",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "Three refusals come first, each answered with nothing or a RST and none taking a slot: no next hop for the source (a static brick knows only its table), an MSS below min_peer_mss, or no retransmission-queue node free for the SYN-ACK."
    },
    {
      "lane": "lifecycle",
      "from": "receiver",
      "call": "Lifecycle::accept_slot",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "A slot from the table: the flow key goes into the flow table, the block is SynReceived and not yet the application's. open() numbers it: the ISN is SipHash-2-4 of the flow under a key the stack drew from the kernel, plus a clock that ticks every 64 ns (RFC 6528), so an attacker off the path cannot predict it. The RTO starts at rto_initial, 1 s, with no sample.",
      "set": {
        "connection": {
          "state": "SynReceived",
          "owner": "the stack, until Accepted",
          "iss": "SipHash(flow) + clock",
          "snd.una": 0,
          "snd.nxt": 0
        },
        "rtt": {
          "rto": 1000000
        }
      },
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "receiver",
      "from": "lifecycle",
      "call": "Receiver::open_receive",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "Back in passive_open, the SYN's options settle the connection: the peer's MSS 1460, its window 65535 (a SYN's window is never scaled), TS.Recent 100, SACK in use, and window scaling both ways: the peer shifts by 7, we by 3. payload_mss() is now final, 1460 less the 12 bytes of the timestamp option. open_receive sets RCV.NXT past the SYN and the budget: half of 512 slots of 1448 bytes, 370688.",
      "set": {
        "connection": {
          "mss": 1448,
          "timestamps": true,
          "sack": true,
          "window_scaling": true,
          "window_shift": 3,
          "peer_window_shift": 7,
          "snd.wnd": 65535
        },
        "receive": {
          "rcv.nxt": 1,
          "receive_budget": 370688
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "receiver",
      "call": "Transmitter::queue_control",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The SYN-ACK gets an entry at the tail of the retransmission queue, on a node from the shard's send pool, before it is ever sent: every segment that occupies sequence space is kept until an ACK covers it. It has no packet yet.",
      "set": {
        "connection": {
          "snd.nxt": 1
        },
        "retransmission": {
          "queue": [
            {
              "range": "0:1",
              "flags": "S.",
              "packet": "none yet",
              "reported": false,
              "lost": false,
              "lent": false
            }
          ]
        },
        "shard": {
          "send_nodes_available": 2047
        }
      }
    },
    {
      "lane": "transmitter",
      "call": "Transmitter::transmit_entry",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "An entry without a packet takes one from the IP brick's allocate(), a packet of the queue's pool with headroom for every header, and emit() describes the segment: ACK of RCV.NXT, the window from ReceiveWindow::handshake, and on a handshake segment the MSS, SACK-permitted and window scale options.",
      "set": {
        "packets": {
          "P2": "the SYN-ACK · queue entry #0"
        },
        "retransmission": {
          "queue": [
            {
              "range": "0:1",
              "flags": "S.",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": false
            }
          ]
        }
      }
    },
    {
      "lane": "transmitter",
      "call": "SegmentWriter::send",
      "at": "common/tcp/stack/detail/segment_writer.hpp",
      "text": "The connection's frame template, the 34 bytes of Ethernet and IPv4 header to the peer from Ipv4::prebuild, is built once and copied in front; the TCP header and options are written behind it. The SYN-ACK states 65535 unscaled, and the edge it offers is recorded.",
      "set": {
        "receive": {
          "rcv.wnd": 65535
        },
        "connection": {
          "frame template": "built: MAC, IPv4 header"
        }
      },
      "see": "docs/architecture/net.md#key-types"
    },
    {
      "lane": "ipv4",
      "from": "transmitter",
      "call": "Output::send_frame",
      "at": "common/net/ipv4/stack/detail/ipv4_output.hpp",
      "text": "IP finishes the frame in place: total length, identification, the IPv4 checksum and the TCP checksum, or the device's offload. Then packet.lend(): a second handle to the same buffer goes on the shard queue's transmit ring, and the entry keeps the packet, which is now lent and must not be written.",
      "set": {
        "packets": {
          "P2": "the SYN-ACK · queue entry #0 · lent to the device"
        },
        "retransmission": {
          "queue": [
            {
              "range": "0:1",
              "flags": "S.",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "shard": {
          "tx_ring": 1
        }
      },
      "see": "docs/architecture/device.md#concepts-in-device"
    },
    {
      "lane": "transmitter",
      "from": "ipv4",
      "call": "Transmitter::arm_after_send",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The first transmission into an empty queue arms the connection's wheel timer as the RTO, 1 s from now; no tail probe is scheduled during a handshake. Back in Stack::process, the SYN's own packet, which nothing kept, returns to the pool.",
      "set": {
        "timers": {
          "timer": "Retransmit, at +1 s"
        },
        "packets": {
          "P1": null
        }
      },
      "line": 8
    },
    {
      "lane": "queue",
      "from": "app",
      "call": "ShardQueue::flush",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "The loop flushes: Stack::flush finds nothing waiting, and ShardQueue::flush hands the ring to the device in one burst. The device reads the lent buffer; the entry still holds it.",
      "wire": {
        "dir": "out",
        "segment": "S. 0:0(0) ack 1 win 65535 <mss 1460,sackOK,TS val 0 ecr 100,nop,wscale 3>"
      },
      "set": {
        "shard": {
          "tx_ring": 0
        }
      },
      "line": 9
    },
    {
      "lane": "queue",
      "from": "peer",
      "call": "ShardQueue::receive",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "The peer's ACK arrives in the next burst. By now the device is done with the SYN-ACK and the loan is back: the fabric returns it at the queue's next receive, a card when it completes the send.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 1 win 512 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P2": "the SYN-ACK · queue entry #0",
          "P3": "the ACK · the burst"
        },
        "retransmission": {
          "queue": [
            {
              "range": "0:1",
              "flags": "S.",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": false
            }
          ]
        }
      }
    },
    {
      "lane": "receiver",
      "from": "queue",
      "call": "Receiver::receive_synchronized",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "Through Input::receive and Stack::process as the SYN went, the ACK finds its flow this time, a SynReceived block. Its ACK must be of the SYN-ACK exactly, or it is reset. PAWS passes, the sequence check finds it at RCV.NXT, it carries no RST or SYN, accept_ack finds nothing past SND.NXT, and TS.Recent moves. Then receive_ack.",
      "set": {
        "packets": {
          "P3": "the ACK · Receiver"
        }
      },
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "ack",
      "from": "receiver",
      "call": "AckProcessor::handshake_acknowledged",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The ACK covers the SYN-ACK's entry: it is unlinked, its node goes back to the send pool and its packet to the queue's pool. The echoed timestamp is a round-trip sample, zero in this harness, so the RTO falls to rto_min, 200 ms; nothing is in flight, so the timer is disarmed.",
      "set": {
        "connection": {
          "snd.una": 1
        },
        "retransmission": {
          "queue": []
        },
        "packets": {
          "P2": null
        },
        "rtt": {
          "srtt": 0,
          "rto": 200000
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
      "call": "Lifecycle::accepted",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "Established. A node of the send pool is set aside for the FIN, which only shutdown_write() may take, so a full queue can never keep a connection from closing. The congestion window starts at ten segments, 14480, and the connection is the application's: Accepted is raised and the block linked on the stack's event list.",
      "set": {
        "connection": {
          "state": "Established",
          "owner": "the application"
        },
        "congestion": {
          "cwnd": 14480,
          "recovery": "Open"
        },
        "events": {
          "flags": "Accepted",
          "on lists": "event"
        },
        "shard": {
          "send_nodes_available": 2047
        }
      },
      "see": "docs/architecture/tcp.md#congestion-control"
    },
    {
      "lane": "app",
      "from": "lifecycle",
      "call": "Stack::poll_event",
      "at": "common/tcp/stack/tcp_stack.hpp",
      "text": "The loop drains: poll_event pops the block off the event list and returns its flags as a snapshot, clearing them; the flags are edges, raised once. The ACK's packet, kept by nothing, went back to the pool when the Receiver returned.",
      "set": {
        "events": {
          "flags": null,
          "on lists": null,
          "drained": "Accepted"
        },
        "packets": {
          "P3": null
        }
      },
      "line": 10
    },
    {
      "lane": "app",
      "call": "BasicRunner::try_accept",
      "at": "fixtures/scenario/run/runner.cpp",
      "text": "The script's accept is the program taking the connection the event named; the scenario runner binds it to descriptor 4. Nothing in the stack moves. From here the capture can see the connection, and every value marked checked is what the run recorded after this line.",
      "set": {
        "events": {
          "drained": null
        }
      },
      "line": 11
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::receive_payload",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "1000 bytes arrive at RCV.NXT. The packet itself is held: receive.hold() links it on the connection's receive queue using the connection's reserved node, and unread() will be a view over its payload. Readable is raised, and the ACK policy says when to answer: one segment short of a full one, at the flush. The Inbound data trace follows this in detail.",
      "wire": {
        "dir": "in",
        "segment": "P. 1:1001(1000) ack 1 win 512 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P4": "1000 bytes · the receive queue, held"
        },
        "receive": {
          "rcv.nxt": 1001,
          "held": [
            {
              "range": "1:1001",
              "packet": "P4"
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
      "text": "At the flush the ACK goes: RCV.NXT 1001, and the window is the budget less what is unread, 369688, written as 46211 units of 8. That offer is recorded as the new edge. A pure ACK is not kept, so no entry is made.",
      "wire": {
        "dir": "out",
        "segment": ". 1:1(0) ack 1001 win 46211 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "receive": {
          "rcv.wnd": 369688
        },
        "events": {
          "on lists": "event"
        }
      },
      "line": 14,
      "see": "docs/architecture/tcp.md#design-notes"
    }
  ]
});
