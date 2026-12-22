Aloe.trace({
  "id": "tail-loss-probe",
  "title": "Tail loss probe",
  "summary": "Three segments leave and nothing comes back. A lost tail draws no duplicate ACKs, so without help only the RTO would find it. Two round trips after the burst the tail probe sends the last segment again, marking nothing and leaving the window alone (RFC 8985 7). The ACK that follows lands on the probe's end, which may answer either copy: the probe leaves flight, its verdict stays open.",
  "script": "tests/scenarios/tcp/tlp/the-tail-of-a-burst-is-probed.pkt",
  "congestion": "newreno",
  "test": null,
  "descriptor": 4,
  "bound": [
    14,
    23
  ],
  "lanes": [
    "peer",
    "app",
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
      "text": "The handshake with SACK, and a round trip of 10 ms: SRTT 10 ms, RTO 210 ms. A tail probe is only for a connection that uses SACK, whose ACKs can tell the probe's verdict.",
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
          "lost_bytes": 0
        },
        "rtt": {
          "srtt": 10000,
          "rto": 210000,
          "retransmit_count": 0
        },
        "retransmission": {
          "queue": []
        },
        "timers": {
          "tail_probe_in_flight": false,
          "tail_probe_verdict_open": false
        }
      },
      "line": 14
    },
    {
      "lane": "transmitter",
      "from": "app",
      "call": "Transmitter::arm_tail_probe",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "Three writes of 100 at 10 ms, each kept and lent. The first send into an empty queue already establishes that a lone segment is in flight. After each send the connection's timer is the tail probe's, from TailProbe::wait: two SRTTs, plus tail_probe_ack_delay (40 ms) while a lone segment is out, since the peer's delayed ACK waits for a second one. With three out, 2 × 10 = 20 ms: the probe is due at 30 ms, well before the RTO's moment at 220 ms.",
      "wire": {
        "dir": "out",
        "segment": "P. 201:301(100) ack 1 win 46336 <nop,nop,TS val 10 ecr 110>"
      },
      "set": {
        "packets": {
          "P1": "1:101 · entry #0 · lent",
          "P2": "101:201 · entry #1 · lent",
          "P3": "201:301 · entry #2 · lent"
        },
        "connection": {
          "snd.nxt": 301
        },
        "congestion": {
          "in_flight": 300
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
            }
          ]
        },
        "timers": {
          "timer": "TailProbe, at 30 ms (the RTO's moment 220 ms)"
        }
      },
      "line": 21,
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "transmitter",
      "from": "wheel",
      "call": "Transmitter::on_tail_probe_timeout",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "At 30 ms nothing has come back, and the wheel fires the timer through Lifecycle::on_timer. A probe may go: none is in flight or pending, and a round-trip sample was taken since the last one, so a connection that hears nothing does not probe forever."
    },
    {
      "lane": "transmitter",
      "call": "Transmitter::resend",
      "at": "common/tcp/stack/detail/transmitter.hpp",
      "text": "The probe is the last segment sent, 201:301 (RFC 8985 7.3), in its own packet: still lent, so the device is asked to reclaim, and the fabric gives back every finished loan. New headers, TS val 30, lent again. Nothing is marked lost and the window is untouched: a probe is not a loss. The probe is in flight with its verdict open, and the timer goes back to the RTO's moment. A recovery that starts while this probe is in flight will include 201:301 in its undo record.",
      "wire": {
        "dir": "out",
        "segment": "P. 201:301(100) ack 1 win 46336 <nop,nop,TS val 30 ecr 110>"
      },
      "set": {
        "packets": {
          "P1": "1:101 · entry #0",
          "P2": "101:201 · entry #1",
          "P3": "201:301 · entry #2 · probed, lent"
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
              "lent": true
            }
          ]
        },
        "timers": {
          "timer": "Retransmit, at 220 ms",
          "tail_probe_in_flight": true,
          "tail_probe_verdict_open": true
        }
      },
      "line": 22,
      "see": "docs/architecture/tcp.md#design-notes"
    },
    {
      "lane": "ack",
      "from": "peer",
      "call": "AckProcessor::on_acknowledged",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The peer acknowledges all three, echoing the probe's stamp. The entries are freed. One of them left twice, so Karn's rule takes no sample from them; the echo gives one tick, 1 ms, and SRTT moves an eighth of the way: 8.875 ms.",
      "wire": {
        "dir": "in",
        "segment": ". 1:1(0) ack 301 win 512 <nop,nop,TS val 130 ecr 30>"
      },
      "set": {
        "packets": {
          "P1": null,
          "P2": null,
          "P3": null
        },
        "connection": {
          "snd.una": 301
        },
        "congestion": {
          "in_flight": 0
        },
        "retransmission": {
          "queue": []
        },
        "rtt": {
          "srtt": 8875,
          "rto": 208875
        }
      }
    },
    {
      "lane": "ack",
      "call": "AckProcessor::on_probe_ack",
      "at": "common/tcp/stack/detail/ack_processor.hpp",
      "text": "The ACK reached the probe's end: the probe is no longer in flight. Its verdict stays open, since an ACK exactly at the end may answer the original or the probe. A duplicate report of the probe would close it as needless; an ACK past its end with none would say it repaired a loss, and the window would be cut once to the target. Nothing is in flight, so the timer stops.",
      "set": {
        "timers": {
          "timer": null,
          "tail_probe_in_flight": false
        }
      },
      "line": 23
    }
  ]
});
