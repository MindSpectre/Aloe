Aloe.trace({
  "id": "send-and-ack",
  "title": "Send and acknowledge",
  "summary": "A write of 2500 bytes to a peer whose MSS is 1000 leaves as three segments in one burst. Each is written into a packet the application prepares, and that packet, not a copy, becomes an entry of the retransmission queue, lent to the device while it transmits. Each ACK frees what it covers: the node goes back to the send pool, the round trip is sampled, the RTO restarts or stops.",
  "script": "tests/scenarios/tcp/data/write-segments-by-peer-mss.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    11,
    19
  ],
  "lanes": [
    "peer",
    "app",
    "queue",
    "ipv4",
    "stack",
    "receiver",
    "ack",
    "transmitter"
  ],
  "initial": {
    "shard": {
      "send_nodes_available": 2048
    }
  },
  "steps": [
    {
      "lane": "app",
      "call": "BasicRunner::try_accept",
      "at": "fixtures/scenario/run/runner.cpp",
      "text": "The handshake runs as the Passive open trace follows it. The peer's SYN states an MSS of 1000, so a segment carries 988 bytes beside the timestamp option, and the window starts at ten of them, 9880. Established set one send node aside for the FIN.",
      "set": {
        "connection": {
          "state": "Established",
          "mss": 988,
          "snd.una": 1,
          "snd.nxt": 1,
          "unacknowledged": 0
        },
        "congestion": {
          "cwnd": 9880,
          "in_flight": 0,
          "delivered": 0
        },
        "rtt": {
          "srtt": 0,
          "rto": 200000
        },
        "retransmission": {
          "queue": []
        },
        "shard": {
          "send_nodes_available": 2047
        }
      },
      "line": 11
    },
    {
      "lane": "app",
      "call": "Connection::try_send",
      "at": "common/tcp/connection/tcp_connection.hpp",
      "text": "The script's write follows the same loop as try_send(bytes). It prepares a span, copies bytes into it and commits them until all bytes are accepted or a step fails. The return value counts the bytes committed.",
      "see": "docs/architecture/stream.md"
    },
    {
      "lane": "transmitter",
      "from": "app",
      "call": "Transmitter::writable_bytes",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "How much may go now: at most one segment, and no more than the room the peer's window and the congestion window leave after what is in flight, within the send cap. Nothing is in flight, so 988."
    },
    {
      "lane": "transmitter",
      "call": "Transmitter::prepare",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "prepare(2500) takes a packet from the IP brick's allocate(), with 128 bytes of headroom for every header, and appends 988 bytes: the span it returns lies inside the packet that will leave. The packet is the application's until it commits.",
      "set": {
        "packets": {
          "P1": "988 bytes · prepared, the application writes into it"
        },
        "connection": {
          "prepared": "P1, 988 bytes"
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "app",
      "call": "Transmitter::commit",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "commit(988) checks the windows again. It calls send_payload, the same helper used by the single-segment writer. The queue acquires a blank node from the shard's send pool. The transmitter moves the packet into that node and sets the first sequence to 1 with PSH and ACK. The queue links it at the tail. The entry owns the packet from here until an ACK covers it.",
      "set": {
        "packets": {
          "P1": "988 bytes · queue entry #0"
        },
        "connection": {
          "prepared": null
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:989",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": false
            }
          ]
        },
        "shard": {
          "send_nodes_available": 2046
        }
      }
    },
    {
      "lane": "transmitter",
      "call": "SegmentWriter::send",
      "at": "common/tcp/stack/detail/segment_writer.hpp",
      "text": "The headers go into the headroom in front of the payload: the frame template the handshake built (Ethernet and IPv4, 34 bytes) is copied, then the TCP header with ACK 1, the window and the timestamps. A resend later writes over the same bytes."
    },
    {
      "lane": "ipv4",
      "from": "transmitter",
      "call": "Output::send_frame",
      "at": "common/net/ipv4/stack/detail/ipv4_output.hpp",
      "text": "IP fills the lengths and checksums and puts a loan of the packet on the transmit ring. When checksumming in software, the sender sums complete network words and adds an odd final byte in the high position. The entry keeps P1, lent: nothing writes into it until the device gives it back.",
      "set": {
        "packets": {
          "P1": "988 bytes · queue entry #0 · lent"
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:989",
              "packet": "P1",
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
      "text": "SND.NXT moves to 989. The first transmission into an empty queue arms the RTO for 200 ms. The sender knows a segment is in flight. This peer has no SACK, so no tail probe is scheduled. WindowUse records the send: 988 in flight leaves 8892 of the window, more than a segment, so the window did not limit it.",
      "set": {
        "connection": {
          "snd.nxt": 989,
          "unacknowledged": 988
        },
        "congestion": {
          "in_flight": 988
        },
        "timers": {
          "timer": "Retransmit, at +200 ms"
        }
      },
      "see": "docs/architecture/tcp.md#congestion-control"
    },
    {
      "lane": "transmitter",
      "from": "app",
      "call": "Transmitter::commit",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The copying try_send(bytes) loop runs twice more, committing 988 bytes from 989 and the last 524 from 1977. The RTO is already armed for the queue's head.",
      "set": {
        "packets": {
          "P2": "988 bytes · queue entry #1 · lent",
          "P3": "524 bytes · queue entry #2 · lent"
        },
        "connection": {
          "snd.nxt": 2501,
          "unacknowledged": 2500
        },
        "congestion": {
          "in_flight": 2500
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
              "range": "1977:2501",
              "packet": "P3",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "shard": {
          "send_nodes_available": 2044,
          "tx_ring": 3
        }
      }
    },
    {
      "lane": "queue",
      "from": "app",
      "call": "ShardQueue::flush",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "The loop flushes: the three frames go to the device in one transmit burst. Many small messages in one tick leave as that many segments, posted together, never coalesced.",
      "wire": {
        "dir": "out",
        "segment": "P. 1:989(988) ack 1 win 65535 <nop,nop,TS val 0 ecr 100>"
      },
      "set": {
        "shard": {
          "tx_ring": 0
        }
      },
      "line": 14,
      "see": "docs/architecture/overview.md#layers"
    },
    {
      "lane": "queue",
      "from": "peer",
      "call": "ShardQueue::receive",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "The peer acknowledges the first segment.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 989 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P4": "the ACK · the burst"
        }
      }
    },
    {
      "lane": "receiver",
      "from": "queue",
      "call": "Receiver::receive_ack",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "Through IPv4 and Stack::process the ACK reaches its connection; the checks pass and receive_ack hands it to the AckProcessor."
    },
    {
      "lane": "ack",
      "from": "receiver",
      "call": "AckProcessor::acknowledge_data",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "989 is past SND.UNA: Transmitter::acknowledge frees entry #0 whole. Its node goes back to the send pool; the queue drops its handle on P1, and the buffer returns to the pool when the device drops its own. The entry left once, so it gives a round-trip sample (Karn's rule): zero here. 1512 bytes are still in flight, so the RTO restarts from now.",
      "set": {
        "packets": {
          "P1": "freed by the queue; back to the pool when the device lets go",
          "P4": null
        },
        "connection": {
          "snd.una": 989,
          "unacknowledged": 1512
        },
        "congestion": {
          "in_flight": 1512,
          "delivered": 988
        },
        "retransmission": {
          "queue": [
            {
              "range": "989:1977",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "1977:2501",
              "packet": "P3",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "timers": {
          "timer": "Retransmit, restarted at +200 ms"
        },
        "shard": {
          "send_nodes_available": 2045
        }
      }
    },
    {
      "lane": "ack",
      "call": "NewReno::on_ack",
      "at": "common/tcp/congestion/newreno.hpp",
      "text": "The policy hears of 988 bytes acknowledged. In slow start it grows only while the window is in use: less than twice the largest flight of the round (Linux's tcp_is_cwnd_limited). 9880 is more than 2 × 2500, the application was the limit, and the window stays. Acked is raised; Writable is not, since writable_bytes() was already a whole segment.",
      "set": {
        "events": {
          "raised": "Acked, drained by the loop"
        }
      },
      "line": 15,
      "see": "docs/architecture/tcp.md#congestion-control"
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::process_ack",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The second ACK frees entry #1. The third covers the whole remaining flight. ControlBlock::has_ack_blockers() finds no pending work that requires the general path. AckProcessor::process_ack with FlightStatus::Drained retires entry #2, the only original segment left. The previous SND.UNA gives the reordering boundary. Rack::on_flight_acked ends the round and clears the detection flag because there is nothing left to mark. LossRecovery::on_ack uses FlightStatus::Drained to deliver the policy sample and slide the recovery point. Credit was already at one full payload MSS, so the final ACK cannot increase it. The RTO stops and the queue returns every send node but the one reserved for the FIN.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 2501 win 65535 <nop,nop,TS val 100 ecr 0>"
      },
      "set": {
        "packets": {
          "P1": null,
          "P2": null,
          "P3": null
        },
        "connection": {
          "snd.una": 2501,
          "unacknowledged": 0
        },
        "congestion": {
          "in_flight": 0,
          "delivered": 2500
        },
        "retransmission": {
          "queue": []
        },
        "timers": {
          "timer": null
        },
        "events": {
          "raised": null
        },
        "shard": {
          "send_nodes_available": 2047
        }
      },
      "line": 19
    }
  ]
});
