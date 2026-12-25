Aloe.trace({
  "id": "loss-with-sack",
  "title": "Loss with SACK",
  "summary": "Four small segments leave and the first is lost. The peer's SACK block marks the other three reported on the scoreboard; RACK, with no reordering seen, judges the first lost on that same ACK; recovery begins with PRR's bound, and the entry's own packet goes again, its headers rewritten in place. The ACK past the recovery point ends the episode at the policy's target.",
  "script": "tests/scenarios/tcp/rack/three-reported-segments-mark-at-once.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    16,
    28
  ],
  "lanes": [
    "peer",
    "app",
    "queue",
    "receiver",
    "ack",
    "transmitter"
  ],
  "initial": {},
  "steps": [
    {
      "lane": "app",
      "call": "BasicRunner::try_accept",
      "at": "fixtures/scenario/run/runner.cpp",
      "text": "The handshake, as the Passive open trace follows it, with SACK and window scaling, and a round trip: the peer's ACK comes 10 ms after the SYN-ACK, so SRTT is 10 ms, and the RTO is SRTT plus the larger of 4 × RTTVAR and rto_min, 210 ms, as Linux bounds it. RACK's reordering window is a quarter of the minimum round trip, 2.5 ms (times a multiplier that grows with reordering seen, never more than SRTT), while nothing is reported.",
      "set": {
        "connection": {
          "state": "Established",
          "sack": true,
          "snd.una": 1,
          "snd.nxt": 1
        },
        "congestion": {
          "cwnd": 14480,
          "recovery": "Open",
          "in_flight": 0,
          "reported_bytes": 0,
          "lost_bytes": 0,
          "duplicate_acks": 0,
          "reordering_window": 2500
        },
        "rtt": {
          "srtt": 10000,
          "rto": 210000
        },
        "retransmission": {
          "queue": []
        }
      },
      "line": 16
    },
    {
      "lane": "transmitter",
      "from": "app",
      "call": "Transmitter::commit",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "Four writes of 100 bytes at 10 ms, each its own segment, each kept in the queue and lent, as the Send and acknowledge trace follows one. With SACK in use, each send re-arms the connection's timer as the tail probe, 2 × SRTT after the last send, rather than the RTO.",
      "wire": {
        "dir": "out",
        "segment": "P. 301:401(100) ack 1 win 46336 <nop,nop,TS val 10 ecr 110>"
      },
      "set": {
        "packets": {
          "P1": "1:101 · entry #0",
          "P2": "101:201 · entry #1",
          "P3": "201:301 · entry #2",
          "P4": "301:401 · entry #3"
        },
        "connection": {
          "snd.nxt": 401
        },
        "congestion": {
          "in_flight": 400
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:101",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "101:201",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "201:301",
              "packet": "P3",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "301:401",
              "packet": "P4",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "timers": {
          "timer": "TailProbe, 20 ms after the last send"
        }
      },
      "line": 25,
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "queue",
      "from": "peer",
      "call": "ShardQueue::receive",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "At 20 ms the peer's ACK: still 1, since 1:101 never arrived, with a SACK block for the three it holds. The device finished the four sends by now and every loan is back.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 1 win 512 <nop,nop,TS val 120 ecr 10,nop,nop,sack 101:401>"
      },
      "set": {
        "packets": {
          "P5": "the ACK · the burst"
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:101",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "101:201",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "201:301",
              "packet": "P3",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "301:401",
              "packet": "P4",
              "reported": false,
              "lost": false,
              "lent": false
            }
          ]
        }
      }
    },
    {
      "lane": "ack",
      "from": "receiver",
      "call": "AckProcessor::read_blocks",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "Through the Receiver's checks the ACK reaches on_ack, which reads the SACK option first. The block lies between SND.UNA and SND.NXT, so Transmitter::report marks the entries it covers reported: the scoreboard. They stay queued, since a peer may renege on what it reported, until a cumulative ACK frees them. Each newly reported entry advances RACK: its segment is now the most recently sent one delivered, 301:401, sent at 10 ms.",
      "set": {
        "retransmission": {
          "queue": [
            {
              "range": "1:101",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": false
            },
            {
              "range": "101:201",
              "packet": "P2",
              "reported": true,
              "lost": false,
              "lent": false
            },
            {
              "range": "201:301",
              "packet": "P3",
              "reported": true,
              "lost": false,
              "lent": false
            },
            {
              "range": "301:401",
              "packet": "P4",
              "reported": true,
              "lost": false,
              "lent": false
            }
          ]
        },
        "congestion": {
          "reported_bytes": 300,
          "in_flight": 100
        },
        "packets": {
          "P5": null
        }
      },
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "ack",
      "call": "AckProcessor::process_ack",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The ACK moves nothing, carries no data and keeps the window while data is in flight. AckProcessor::process_ack uses the original window to identify and count a duplicate ACK.",
      "set": {
        "congestion": {
          "duplicate_acks": 1
        }
      }
    },
    {
      "lane": "transmitter",
      "from": "ack",
      "call": "Rack::detect",
      "at": "common/tcp/connection/detail/rack.hpp",
      "text": "RACK walks the queue from its head. The reordering window is zero now: no reordering has been seen and three segments are reported, and it would be zero in recovery too, so RACK is as quick as three duplicate ACKs (RFC 8985 6.2). 1:101 was sent before RACK's segment and is not reported; it is lost once its send time plus the round trip plus the window has passed: 10 + 10 + 0 = 20 ms, now. Marked lost.",
      "set": {
        "retransmission": {
          "queue": [
            {
              "range": "1:101",
              "packet": "P1",
              "reported": false,
              "lost": true,
              "lent": false
            },
            {
              "range": "101:201",
              "packet": "P2",
              "reported": true,
              "lost": false,
              "lent": false
            },
            {
              "range": "201:301",
              "packet": "P3",
              "reported": true,
              "lost": false,
              "lent": false
            },
            {
              "range": "301:401",
              "packet": "P4",
              "reported": true,
              "lost": false,
              "lent": false
            }
          ]
        },
        "congestion": {
          "lost_bytes": 100,
          "in_flight": 0,
          "reordering_window": 0
        }
      },
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "transmitter",
      "from": "ack",
      "call": "Transmitter::begin_recovery",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "A loss with the state Open begins recovery. Its point is SND.NXT, 401: an ACK that covers it ends the episode. NewReno's target, max(flight / 2, 2 × MSS), is 2896. PRR (RFC 9937) steers the window from here: RecoverFS is 400 - 300 + 300 = 400, and with nothing in flight, below the target, its conservative bound lets out what the ACK delivered, 300 bytes.",
      "set": {
        "congestion": {
          "recovery": "Recovery",
          "ssthresh": 2896,
          "cwnd": 300,
          "recover": 401,
          "RecoverFS": 400
        }
      },
      "see": "docs/architecture/tcp.md#congestion-control"
    },
    {
      "lane": "transmitter",
      "call": "Transmitter::resend_lost",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "Resends go before new data. The lost entry's packet is back from the device, so the headers are written over the old ones, a new timestamp among them, and the same packet is lent again. The mark is cleared and the resend counted out against PRR. The undo record keeps its range, 1:101, so even after the packet is freed only a matching duplicate report can undo this reduction. Nothing is left waiting for RACK, so the timer becomes the RTO.",
      "wire": {
        "dir": "out",
        "segment": "P. 1:101(100) ack 1 win 46336 <nop,nop,TS val 20 ecr 120>"
      },
      "set": {
        "packets": {
          "P1": "1:101 · entry #0 · resent in place, lent"
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:101",
              "packet": "P1",
              "reported": false,
              "lost": false,
              "lent": true
            },
            {
              "range": "101:201",
              "packet": "P2",
              "reported": true,
              "lost": false,
              "lent": false
            },
            {
              "range": "201:301",
              "packet": "P3",
              "reported": true,
              "lost": false,
              "lent": false
            },
            {
              "range": "301:401",
              "packet": "P4",
              "reported": true,
              "lost": false,
              "lent": false
            }
          ]
        },
        "congestion": {
          "lost_bytes": 0,
          "in_flight": 100
        },
        "timers": {
          "timer": "Retransmit, at +210 ms"
        }
      },
      "line": 27
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::acknowledge_data",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "At 30 ms the resend's ACK covers everything. All four entries are freed, their nodes and packets back. The head was sent twice, so Karn's rule takes no sample from it; the echoed timestamp, the resend's, gives one of 10 ms.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 401 win 512 <nop,nop,TS val 130 ecr 20>"
      },
      "set": {
        "packets": {
          "P1": null,
          "P2": null,
          "P3": null,
          "P4": null
        },
        "connection": {
          "snd.una": 401
        },
        "retransmission": {
          "queue": []
        },
        "congestion": {
          "in_flight": 0,
          "reported_bytes": 0
        }
      }
    },
    {
      "lane": "ack",
      "call": "AckRecovery::end_on_this_ack",
      "at": "common/tcp/stack/detail/ack_recovery.hpp",
      "text": "401 covers the recovery point: the episode ends, and the window is set to the target, 2896 (RFC 9937's completion). Open again, no duplicates counted, nothing in flight, so the timer stops, and RACK's window is back to a quarter of the minimum round trip.",
      "set": {
        "congestion": {
          "recovery": "Open",
          "cwnd": 2896,
          "duplicate_acks": 0,
          "reordering_window": 2500,
          "recover": null,
          "RecoverFS": null
        },
        "timers": {
          "timer": null
        }
      },
      "line": 28
    }
  ]
});
