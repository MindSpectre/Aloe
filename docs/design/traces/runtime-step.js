Aloe.trace({
  "id": "runtime-step",
  "title": "The runtime's step",
  "summary": "A task awaits readable on an established connection; ten bytes arrive. One step of the shard does everything: receive, the brick's processing, the wake pass that moves the parked wait to the run queue, the task resumed in run_once, its reply committed with the ACK the data was owed, and one flush. The runtime is the bricks' loop with that one extra pass, paid per awaited event, never per packet.",
  "script": null,
  "test": {
    "file": "tests/unit_tests/common/runtime/test_tcp_runtime.cpp",
    "name": "SameTickReplyPiggybacksAck"
  },
  "descriptor": null,
  "lanes": [
    "peer",
    "app",
    "runtime",
    "queue",
    "stack",
    "receiver",
    "transmitter"
  ],
  "initial": {
    "connection": {
      "state": "Established"
    },
    "shard": {
      "run queue": "empty"
    }
  },
  "steps": [
    {
      "lane": "app",
      "call": "WaitOperation::start",
      "at": "common/runtime/stream/stream_senders.hpp",
      "text": "The echo task, a runtime::task on the shard, does co_await stream.readable(1). The sender's operation state lives in the coroutine's frame, so nothing is allocated. start() reads the level first: data already unread would complete it inline. Nothing is, so it parks in the connection's wait slot, one pointer per kind, and registers stop callbacks on the slot's stop source and on the task's token. The task is suspended; the brick never stores a pointer to a waiter.",
      "set": {
        "shard": {
          "wait slot (readable)": "parked: the echo task's operation"
        }
      },
      "see": "docs/architecture/runtime.md#stream-senders-and-wait-slots"
    },
    {
      "lane": "runtime",
      "call": "Shard::step",
      "at": "common/runtime/shard/shard.hpp",
      "text": "The shard's thread runs a step. First set_now: every callback of the step reads the same stamp through the context.",
      "set": {
        "shard": {
          "phase": "1. set_now"
        }
      },
      "see": "docs/architecture/runtime.md#the-tick-and-its-hooks"
    },
    {
      "lane": "queue",
      "from": "peer",
      "call": "ShardQueue::receive",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "Receive: ten bytes of data in a burst.",
      "wire": {
        "dir": "in",
        "segment": "P. 1:11(10) ack 1"
      },
      "set": {
        "packets": {
          "P1": "10 bytes · the burst"
        },
        "shard": {
          "phase": "2. receive"
        }
      }
    },
    {
      "lane": "runtime",
      "from": "queue",
      "call": "TcpStack::on_receive",
      "at": "common/runtime/stack/tcp_runtime_stack.hpp",
      "text": "The receive hook runs IP and passes its TCP datagrams to Streams::process. This task parked on readable(1), so the bytes will queue. A task waiting on receive(handler) could handle an eligible span here, before the early flush. A receive_each handler can stay parked across several full offers in the burst. It applies local ICMP errors and forwards each other error to the sibling that owns the quoted flow. This burst has none. A learning stack also posts ARP resolutions to each sibling's inbox."
    },
    {
      "lane": "receiver",
      "from": "runtime",
      "call": "Receiver::receive_payload",
      "at": "common/tcp/stack/detail/receiver.hpp",
      "text": "The segment is in order: the packet is held, Readable is raised on the block, and the ACK policy says Flush, so the block goes on the ACK list. As in the Inbound data trace.",
      "set": {
        "packets": {
          "P1": "10 bytes · receive queue"
        },
        "events": {
          "flags": "Readable",
          "on lists": "event, ACK"
        }
      }
    },
    {
      "lane": "runtime",
      "from": "stack",
      "call": "Streams::deliver",
      "at": "common/runtime/stream/streams.hpp",
      "text": "on_tick: tcp.process with no datagrams publishes retry hints, then Streams::wake drains the brick with poll_event, the same drain a hand-written loop does. deliver() finds Readable, and the slot's parked readable wait, whose threshold of 1 the 10 unread bytes meet: queue() detaches it from the kind pointer, saves the outcome on the node and pushes the node on the run queue. No receiver is called from a wake pass.",
      "set": {
        "events": {
          "flags": null,
          "on lists": "ACK"
        },
        "shard": {
          "phase": "3. on_tick, the wake pass",
          "wait slot (readable)": "queued, still on the active list",
          "run queue": "the readable completion"
        }
      },
      "see": "docs/architecture/runtime.md#stream-senders-and-wait-slots"
    },
    {
      "lane": "queue",
      "from": "runtime",
      "call": "ShardQueue::flush",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "The early flush hands the transmit ring to the device, so control segments and immediate ACKs leave before any task runs. The ring is empty: the data's ACK waits on the stack's ACK list, not on the ring.",
      "set": {
        "shard": {
          "phase": "4. early flush"
        }
      }
    },
    {
      "lane": "runtime",
      "call": "ShardContext::run_once",
      "at": "common/runtime/context/shard_context.cpp",
      "text": "run_once takes the inbox and checks for forwarded ICMP errors. Here there are none. When present, up to 16 run with their wake pass before the timers advance. The shard then runs one chain of ready work. The chain holds the readable completion: WaitOperation::complete retires it from the slot's active list and completes its receiver with the saved outcome, and the task resumes right here. Work queued while the chain runs waits for the next step.",
      "set": {
        "shard": {
          "phase": "5. run_once",
          "wait slot (readable)": null,
          "run queue": "empty"
        }
      },
      "see": "docs/architecture/runtime.md#threading-contract"
    },
    {
      "lane": "transmitter",
      "from": "app",
      "call": "Transmitter::commit",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The task reads unread(), prepares 10 bytes in a fresh packet, copies, consumes the 10 it read and commits. Consuming first moves the window's edge before the segment is sealed, so the reply carries the ACK of the data and the window it answers: a segment with an ACK leaves the ACK list, and no pure ACK is owed any more. The reply is kept in the retransmission queue and lent. Then the echo loop goes round: it awaits readable(1) again, and ReadablePolicy::begin finds nothing unread, so the new operation parks in the same slot before run_once returns.",
      "set": {
        "packets": {
          "P1": null,
          "P2": "the reply · queue entry #0 · lent"
        },
        "retransmission": {
          "queue": [
            {
              "range": "1:11",
              "packet": "P2",
              "reported": false,
              "lost": false,
              "lent": true
            }
          ]
        },
        "events": {
          "on lists": null
        },
        "shard": {
          "tx_ring": 1,
          "wait slot (readable)": "parked again: the loop's next readable(1)"
        }
      }
    },
    {
      "lane": "runtime",
      "call": "TcpStack::on_flush",
      "at": "common/runtime/stack/tcp_runtime_stack.hpp",
      "text": "on_flush: the wake pass again, for events that timers and tasks raised, then tcp.flush: resends that waited for their packet, and the ordinary ACKs still owed. None is.",
      "set": {
        "shard": {
          "phase": "6. on_flush"
        }
      }
    },
    {
      "lane": "queue",
      "from": "runtime",
      "call": "ShardQueue::flush",
      "at": "common/loop/queue/shard_queue.hpp",
      "text": "The final flush: one frame, the reply with its ACK, no pure ACK before or after it, which is what the test asserts. The test ran two pieces of work in all, the accept's completion a step earlier and this readable one: the runtime's cost is per awaited event, a push, an indirect call and a resume, never per packet. The task waits in the slot for the next data.",
      "wire": {
        "dir": "out",
        "segment": "P. 1:11(10) ack 11"
      },
      "set": {
        "shard": {
          "phase": "7. final flush",
          "tx_ring": 0
        }
      },
      "see": "docs/architecture/overview.md#two-products"
    }
  ]
});
