Aloe.trace({
  "id": "close",
  "title": "Close",
  "summary": "We close first, as Linux's close(2) does: the runner's close(4) is the brick's shutdown_write() and then release(), which with nothing unread hands the connection to the stack. The FIN takes the retransmission node Established set aside, so a full queue never keeps a connection from closing; it is kept and lent like data. The peer's ACK of it moves the released connection to FinWait2 on the FIN-WAIT-2 timer, and the peer's own FIN ends that timer and is answered at once. Once that last ACK has left, the connection enters TimeWait on its third timer for 60 seconds, raising nothing, since nobody owns it. The peer's FIN sent again a second later is acknowledged again and restarts the wait.",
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
      "text": "The handshake, as the Passive open trace follows it. Established set one send node aside for the FIN: the shard's free count shows it. Keepalive is off by default, so the connection's third timer is not armed.",
      "set": {
        "connection": {
          "state": "Established",
          "snd.una": 1,
          "snd.nxt": 1,
          "owned": true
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
      "lane": "app",
      "call": "BasicRunner::call_close",
      "at": "fixtures/scenario/run/runner.cpp",
      "text": "close(4) is Linux's close(2): nothing is unread, so the runner calls the brick's shutdown_write() and then release(), and descriptor 4 is free at once. The capture goes on listing the connection under 4 for as long as its slot is taken."
    },
    {
      "lane": "lifecycle",
      "from": "app",
      "call": "Lifecycle::shutdown_write",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "shutdown_write() in Established: FinWait1. The FIN takes its sequence number, SND.NXT, whether or not it can leave now, so the timer can always resend it; enqueue_fin puts it on the node set aside, not one of the shard's free ones.",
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
      }
    },
    {
      "lane": "lifecycle",
      "from": "app",
      "call": "Lifecycle::release",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "release() in FinWait1 with nothing unread: no RST. The close is under way and nothing was thrown away, so the stack takes the connection and finishes the close on its own.",
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "lifecycle",
      "call": "Lifecycle::hand_over",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "The hand-over: owned is false, so from here the connection raises no event; its pending events go and it leaves the event list, nothing held above a gap stays, and connections_released counts it. It goes on as a full connection: the FIN stays in the queue, lent, on the RTO, and the slot stays taken until the connection ends.",
      "set": {
        "connection": {
          "owned": false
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
      "text": "receive_ack sees our FIN acknowledged: FinWait2. Nobody owns the connection, so arm_fin_wait2 arms its third timer as the FIN-WAIT-2 timer, max(fin_wait2_timeout, 3.5 RTO): 60 s against 700 ms at an RTO of 200 ms. Should the peer's FIN never come, the expiry frees the slot and sends nothing.",
      "set": {
        "connection": {
          "state": "FinWait2"
        },
        "timers": {
          "life_timer": "FinWait2, at +60 s"
        }
      },
      "line": 14
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::receive_fin",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "A bare FIN arrives at RCV.NXT. This released connection has no SACK reports left. On an owned connection, a duplicate range entirely below the FIN survives for the next pure ACK. take_fin advances RCV.NXT before the receiver builds the ACK.",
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
      "text": "The released connection raises no event. The peer's FIN cancels the FIN-WAIT-2 timer. Only our ACK remains, so the receiver tries to send it immediately.",
      "set": {
        "timers": {
          "life_timer": null
        },
        "events": {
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
      "text": "TX accepted the ACK. maybe_finish counts connections_closed and finish takes this active close into TimeWait. A refusal would have started a one-shot tx_timeout grace period on the life-cycle timer while flush retried the ACK."
    },
    {
      "lane": "lifecycle",
      "call": "Lifecycle::enter_wait",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "TimeWait, counted in time_waits. The protocol is over as at Closed: the send timer and the delayed ACK's unarmed, the queue empty, nothing held above a gap. The flow stays in the table, and the block keeps RCV.NXT, SND.NXT, the edge last offered and the timestamps, which the wait's answers state; the limiter starts with no stamp. restart_wait arms the third timer for time_wait. An owned connection would raise Closed here, once; this one raises nothing and joins the list of released waits, whose oldest gives its slot to a new connection at a full table.",
      "set": {
        "connection": {
          "state": "TimeWait"
        },
        "events": {
          "finish_pending": null
        },
        "timers": {
          "life_timer": "TimeWait, at +60 s"
        },
        "shard": {
          "released_in_time_wait": 1
        }
      },
      "line": 16,
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "receiver",
      "from": "peer",
      "call": "Receiver::receive_time_wait",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "A second later the peer's FIN again, as if our ACK had been lost. The wait takes it step by step as Linux's tcp_timewait_state_process does, with none of the first checks: its stamp passes PAWS; it is not empty, not a SYN and not a RST, so it is step 4's: it carries an ACK, so it restarts the wait, and it occupies sequence space, so it is answered at once, never through the limiter. dropped_time_wait counts it.",
      "wire": {
        "dir": "in",
        "segment": "F. 1:1(0) ack 2 win 65535 <nop,nop,TS val 100 ecr 0>"
      }
    },
    {
      "lane": "lifecycle",
      "from": "receiver",
      "call": "Lifecycle::restart_wait",
      "at": "common/tcp/stack/detail/lifecycle.hpp",
      "text": "The wait's timer again for time_wait from now: one re-arm of the one timer, and the block keeps its place on the list of waits.",
      "set": {
        "timers": {
          "life_timer": "TimeWait, at +61 s"
        }
      },
      "line": 22
    },
    {
      "lane": "transmitter",
      "from": "receiver",
      "call": "Transmitter::send_pure_ack",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The answer, <SEQ=SND.NXT><ACK=RCV.NXT><CTL=ACK> with the edge restated: the same window, 65534, and TS val the clock's 1000 ms, echoing TS.Recent. The peer's close ends cleanly instead of in a RST.",
      "wire": {
        "dir": "out",
        "segment": ". 2:2(0) ack 2 win 65534 <nop,nop,TS val 1000 ecr 100>"
      },
      "line": 23
    },
    {
      "lane": "app",
      "call": "Stack::unlisten",
      "at": "common/tcp/stack/tcp_stack.hpp",
      "text": "Five quiet seconds: the wait sends nothing of its own. Then close(3) closes the listener and its port is free; the connection in TimeWait stays where it is, and its slot is freed when the wait ends, 60 seconds after the FIN again.",
      "set": {
        "shard": {
          "listening": null
        }
      },
      "line": 26
    }
  ]
});
