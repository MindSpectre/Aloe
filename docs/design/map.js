Aloe.map({
    "modules": [
        {
            "id": "core",
            "group": "common",
            "kind": "foundation",
            "page": "docs/architecture/core.md",
            "summary": "The small things every module links, with no dependencies: the version, the clock, SipHash-2-4 and random bytes, the guards.",
            "types": [
                "core::Clock — the TSC clock (core::TscClock), or steady_clock with USE_TSC_CLOCK=OFF",
                "core::TimePoint, core::Duration — every stamp and interval",
                "core::siphash and core::random_bytes — the keyed ISNs' hash and key",
                "the version, the guards, fixed strings"
            ],
            "subtargets": [
                "Core.Version",
                "Core.Clock",
                "Core.Values",
                "Core.Guards",
                "Core.FixedString",
                "Core.Hash",
                "Core.Random"
            ]
        },
        {
            "id": "execution",
            "group": "common",
            "kind": "foundation",
            "page": "docs/architecture/execution.md",
            "summary": "The one header that names stdexec, linked on demand by the runtime alone.",
            "types": [
                "execution::ex — senders, receivers and schedulers",
                "execution::task<T> — the coroutine task (P3552)",
                "execution::TaskEnvironment — a task bound to a scheduler"
            ],
            "subtargets": [
                "Execution.Facilities"
            ]
        },
        {
            "id": "log",
            "group": "common",
            "kind": "foundation",
            "page": "docs/architecture/log.md",
            "summary": "Named loggers over quill, linked on demand; nothing logs on a hot path.",
            "types": [
                "log::Logger, log::logger(name)",
                "log.info<\"text {}\">(value) — formatted at compile time"
            ],
            "subtargets": [
                "Log.Logger"
            ]
        },
        {
            "id": "wire",
            "group": "common",
            "kind": "foundation",
            "page": "docs/architecture/wire.md",
            "summary": "Addresses, headers and checksums by protocol: values and formats, no state. Links nothing.",
            "types": [
                "wire::MacAddress, wire::Ipv4Address",
                "wire::EthernetHeader, Ipv4Header, ArpPacket, IcmpHeader",
                "wire::TcpHeader, TcpOptions, TcpSequence",
                "the Internet checksum and the pseudo-header sum"
            ],
            "subtargets": [
                "Wire.Bytes",
                "Wire.Ethernet",
                "Wire.Ipv4",
                "Wire.Arp",
                "Wire.Icmp",
                "Wire.Tcp"
            ]
        },
        {
            "id": "device",
            "group": "common",
            "kind": "foundation",
            "page": "docs/architecture/device.md",
            "summary": "The Packet and Device concepts, the packet metadata and receive-side scaling. No DPDK.",
            "types": [
                "device::IsPacket — a move-only handle over one buffer, with headroom and the loan",
                "device::IsDevice — one port with N queues, queue i for shard i",
                "device::Capabilities — offloads, with a software fallback for each",
                "device::queue_for — which queue a flow lands on"
            ],
            "subtargets": [
                "Device.Steering",
                "Device.Packet",
                "Device.Device"
            ]
        },
        {
            "id": "stream",
            "group": "common",
            "kind": "foundation",
            "page": "docs/architecture/stream.md",
            "summary": "The zero-copy stream contract every protocol layer offers: concepts, events, errors. Header-only.",
            "types": [
                "stream::IsStream, stream::IsReadView",
                "stream::Events, stream::Event — edges a brick reports",
                "stream::Error",
                "stream::try_send — the copying convenience over prepare and commit"
            ],
            "subtargets": [
                "Stream.Contract"
            ]
        },
        {
            "id": "loop",
            "group": "common",
            "kind": "brick",
            "page": "docs/architecture/loop.md",
            "summary": "The bricks a loop is built from: the device queue with its transmit ring, the timer wheel, the work node, the run queue and the inbox.",
            "types": [
                "loop::ShardQueue<Device> — receive, allocate, transmit into a ring, flush",
                "loop::TimerWheel, loop::Timer — four levels of 256 slots",
                "loop::Work, RunQueue, Inbox — deferred work, same thread and cross-thread",
                "loop::ShardQueueCounters"
            ],
            "subtargets": [
                "Loop.Work",
                "Loop.Timer",
                "Loop.Counters",
                "Loop.Queue"
            ]
        },
        {
            "id": "net",
            "group": "common",
            "kind": "brick",
            "page": "docs/architecture/net.md",
            "summary": "The IP brick: IPv4 over a device queue, ICMP echo and error reports, neighbours from a static table or learned by ARP, datagrams sorted per transport.",
            "types": [
                "net::Ipv4<Device, Neighbours> — process, received(protocol), errors, send, prebuild, send_frame",
                "net::StaticNeighbours, net::LearnedNeighbours — the neighbour policy",
                "net::Ipv4Datagram<Packet> — one datagram for a transport",
                "net::ArpCache — the learning brick's table",
                "net::Ipv4Prebuilt — a destination's link and network headers"
            ],
            "subtargets": [
                "Net.Arp",
                "Net.Stack"
            ]
        },
        {
            "id": "tcp",
            "group": "common",
            "kind": "brick",
            "page": "docs/architecture/tcp.md",
            "summary": "TCP as a brick over IP: the handshake both ways, data held as received packets, SACK, window scaling, reliable send, RACK-TLP, NewReno, RFC 5961.",
            "types": [
                "tcp::Stack<Ip, CongestionControl, IcmpErrors, Mtu> — a facade over Receiver, ErrorProcessor, AckProcessor, Lifecycle and Transmitter",
                "tcp::Connection — one connection, a stream: unread, consume, writable_bytes, prepare, commit, shutdown_write",
                "tcp::ReadView<Packet> — iterate over chunks and count unread bytes with size_bytes()",
                "tcp::TcpConfig, tcp::TcpCounters",
                "tcp::NewReno, tcp::NoCongestionControl"
            ],
            "subtargets": [
                "Tcp.Table",
                "Tcp.Stack"
            ]
        },
        {
            "id": "runtime",
            "group": "common",
            "kind": "runtime",
            "page": "docs/architecture/runtime.md",
            "summary": "The loop written for you, built only from the bricks: shards on pinned threads, the scheduler, timer and connection senders, scope and task.",
            "types": [
                "runtime::Runtime — one Shard per queue, on pinned threads",
                "runtime::Shard, runtime::ShardContext — the step and what it owns",
                "runtime::Scheduler, runtime::TaskScope, runtime::task<T>",
                "runtime::Streams — accept, connect, readable, send, acked, close",
                "runtime::TcpStack — the ready-made stack"
            ],
            "subtargets": [
                "Runtime.Counters",
                "Runtime.Scope",
                "Runtime.Context",
                "Runtime.Scheduler",
                "Runtime.Task",
                "Runtime.Stream",
                "Runtime.Stack",
                "Runtime.Shard",
                "Runtime.Runtime"
            ]
        },
        {
            "id": "ethdev",
            "group": "devices",
            "kind": "backend",
            "page": "docs/architecture/device.md",
            "summary": "The DPDK device backend, the only module that links DPDK.",
            "types": [
                "ethdev::Eal — starts DPDK once per process",
                "ethdev::Port — one DPDK port, its queues, offloads and RSS",
                "ethdev::Packet — an mbuf handle; the loan is its reference count",
                "ethdev::register_thread() — a DPDK lcore for a runtime thread"
            ],
            "subtargets": [
                "Ethdev.Eal",
                "Ethdev.Packet",
                "Ethdev.Port"
            ]
        },
        {
            "id": "fabric",
            "group": "fixtures",
            "kind": "fixture",
            "page": "docs/architecture/fixtures.md",
            "summary": "The in-memory device backend for tests: deterministic, no root, no hugepages, with scripted impairment and a clock step.",
            "types": [
                "fabric::Fabric, fabric::Port — ports on one broadcast domain",
                "fabric::Packet",
                "impairment: loss, duplication, reordering, delay"
            ],
            "subtargets": [
                "Fabric.Packet",
                "Fabric.Fabric"
            ]
        },
        {
            "id": "frames",
            "group": "fixtures",
            "kind": "fixture",
            "page": "docs/architecture/fixtures.md",
            "summary": "Frame builders and a parser over the wire formats, for tests.",
            "types": [
                "frames::tcp_frame, frames::ipv4_frame — frame builders",
                "frames::TcpPeer — a scripted other end",
                "frames::ParsedFrame — a frame read back"
            ],
            "subtargets": [
                "Frames.Builders"
            ]
        },
        {
            "id": "scenario",
            "group": "fixtures",
            "kind": "fixture",
            "page": "docs/architecture/scenario.md",
            "summary": "Packetdrill-style scripts run against the TCP brick on the fabric: the parser, the runner, the harness and the capture.",
            "types": [
                "scenario::parse_script — a script's events",
                "scenario::Runner, scenario::Harness — run a script over the brick",
                "scenario::Capture — the state after every line (scenario_capture)"
            ],
            "subtargets": [
                "Scenario.Script",
                "Scenario.Run",
                "Scenario.Capture"
            ]
        }
    ],
    "external": [
        {
            "id": "dpdk",
            "label": "DPDK",
            "via": "Aloe::Dpdk",
            "summary": "Linked statically through one target, Aloe::Dpdk, by ethdev and the hello example."
        },
        {
            "id": "stdexec",
            "label": "stdexec",
            "via": "STDEXEC::stdexec",
            "summary": "Senders and receivers, named only by the execution module."
        },
        {
            "id": "quill",
            "label": "quill",
            "via": "quill::quill",
            "summary": "The logging backend, named only by the log module."
        },
        {
            "id": "gtest",
            "label": "gtest",
            "via": "GTest::gtest",
            "note": "tests only",
            "summary": "Every test binary; no module links it."
        }
    ],
    "consumers": [
        {
            "id": "example:ethernet_echo",
            "label": "ethernet_echo",
            "kind": "example",
            "page": "examples/ethernet_echo/ethernet_echo.cpp"
        },
        {
            "id": "example:hello",
            "label": "hello",
            "kind": "example",
            "page": "examples/hello/hello.cpp"
        },
        {
            "id": "example:http_get",
            "label": "http_get",
            "kind": "example",
            "page": "examples/http_get/http_get.cpp"
        },
        {
            "id": "example:ping_responder",
            "label": "ping_responder",
            "kind": "example",
            "page": "examples/ping_responder/ping_responder.cpp"
        },
        {
            "id": "example:reconnecting_client",
            "label": "reconnect",
            "kind": "example",
            "page": "examples/reconnecting_client/reconnecting_client.cpp"
        },
        {
            "id": "example:tcp_echo",
            "label": "tcp_echo",
            "kind": "example",
            "page": "examples/tcp_echo/tcp_echo.cpp"
        },
        {
            "id": "example:tcp_echo_tasks",
            "label": "tcp_echo_tasks",
            "kind": "example",
            "page": "examples/tcp_echo_tasks/tcp_echo_tasks.cpp"
        },
        {
            "id": "example:tick_to_order",
            "label": "tick_to_order",
            "kind": "example",
            "page": "examples/tick_to_order/tick_to_order.cpp"
        },
        {
            "id": "benchmark:tick_to_trade",
            "label": "tick_to_trade",
            "kind": "benchmark",
            "page": "docs/benchmarks/tick-to-trade.md"
        }
    ],
    "edges": [
        {
            "from": "benchmark:tick_to_trade",
            "to": "core",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "device",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "ethdev",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "frames",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "loop",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "net",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "runtime",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "stream",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "tcp",
            "via": []
        },
        {
            "from": "benchmark:tick_to_trade",
            "to": "wire",
            "via": []
        },
        {
            "from": "device",
            "to": "wire",
            "via": [
                "Device.Device",
                "Device.Steering"
            ]
        },
        {
            "from": "ethdev",
            "to": "core",
            "via": [
                "Ethdev.Packet",
                "Ethdev.Port"
            ]
        },
        {
            "from": "ethdev",
            "to": "device",
            "via": [
                "Ethdev.Packet",
                "Ethdev.Port"
            ]
        },
        {
            "from": "ethdev",
            "to": "dpdk",
            "via": [
                "Ethdev.Eal",
                "Ethdev.Packet"
            ]
        },
        {
            "from": "ethdev",
            "to": "wire",
            "via": [
                "Ethdev.Port"
            ]
        },
        {
            "from": "example:ethernet_echo",
            "to": "ethdev",
            "via": []
        },
        {
            "from": "example:ethernet_echo",
            "to": "log",
            "via": []
        },
        {
            "from": "example:ethernet_echo",
            "to": "runtime",
            "via": []
        },
        {
            "from": "example:hello",
            "to": "core",
            "via": []
        },
        {
            "from": "example:hello",
            "to": "dpdk",
            "via": []
        },
        {
            "from": "example:hello",
            "to": "execution",
            "via": []
        },
        {
            "from": "example:http_get",
            "to": "ethdev",
            "via": []
        },
        {
            "from": "example:http_get",
            "to": "fabric",
            "via": []
        },
        {
            "from": "example:http_get",
            "to": "runtime",
            "via": []
        },
        {
            "from": "example:ping_responder",
            "to": "ethdev",
            "via": []
        },
        {
            "from": "example:ping_responder",
            "to": "loop",
            "via": []
        },
        {
            "from": "example:ping_responder",
            "to": "net",
            "via": []
        },
        {
            "from": "example:reconnecting_client",
            "to": "fabric",
            "via": []
        },
        {
            "from": "example:reconnecting_client",
            "to": "runtime",
            "via": []
        },
        {
            "from": "example:tcp_echo",
            "to": "ethdev",
            "via": []
        },
        {
            "from": "example:tcp_echo",
            "to": "loop",
            "via": []
        },
        {
            "from": "example:tcp_echo",
            "to": "net",
            "via": []
        },
        {
            "from": "example:tcp_echo",
            "to": "tcp",
            "via": []
        },
        {
            "from": "example:tcp_echo_tasks",
            "to": "ethdev",
            "via": []
        },
        {
            "from": "example:tcp_echo_tasks",
            "to": "net",
            "via": []
        },
        {
            "from": "example:tcp_echo_tasks",
            "to": "runtime",
            "via": []
        },
        {
            "from": "example:tcp_echo_tasks",
            "to": "tcp",
            "via": []
        },
        {
            "from": "example:tick_to_order",
            "to": "fabric",
            "via": []
        },
        {
            "from": "example:tick_to_order",
            "to": "runtime",
            "via": []
        },
        {
            "from": "execution",
            "to": "stdexec",
            "via": [
                "Execution.Facilities"
            ]
        },
        {
            "from": "fabric",
            "to": "core",
            "via": [
                "Fabric.Fabric"
            ]
        },
        {
            "from": "fabric",
            "to": "device",
            "via": [
                "Fabric.Fabric",
                "Fabric.Packet"
            ]
        },
        {
            "from": "fabric",
            "to": "wire",
            "via": [
                "Fabric.Fabric"
            ]
        },
        {
            "from": "frames",
            "to": "device",
            "via": [
                "Frames.Builders"
            ]
        },
        {
            "from": "frames",
            "to": "wire",
            "via": [
                "Frames.Builders"
            ]
        },
        {
            "from": "log",
            "to": "core",
            "via": [
                "Log.Logger"
            ]
        },
        {
            "from": "log",
            "to": "quill",
            "via": [
                "Log.Logger"
            ]
        },
        {
            "from": "loop",
            "to": "core",
            "via": [
                "Loop.Queue",
                "Loop.Timer"
            ]
        },
        {
            "from": "loop",
            "to": "device",
            "via": [
                "Loop.Queue"
            ]
        },
        {
            "from": "loop",
            "to": "wire",
            "via": [
                "Loop.Queue"
            ]
        },
        {
            "from": "net",
            "to": "core",
            "via": [
                "Net.Arp",
                "Net.Stack"
            ]
        },
        {
            "from": "net",
            "to": "device",
            "via": [
                "Net.Stack"
            ]
        },
        {
            "from": "net",
            "to": "loop",
            "via": [
                "Net.Stack"
            ]
        },
        {
            "from": "net",
            "to": "wire",
            "via": [
                "Net.Arp",
                "Net.Stack"
            ]
        },
        {
            "from": "runtime",
            "to": "core",
            "via": [
                "Runtime.Context",
                "Runtime.Runtime",
                "Runtime.Scope",
                "Runtime.Stack",
                "Runtime.Stream"
            ]
        },
        {
            "from": "runtime",
            "to": "device",
            "via": [
                "Runtime.Runtime",
                "Runtime.Shard",
                "Runtime.Stack"
            ]
        },
        {
            "from": "runtime",
            "to": "execution",
            "via": [
                "Runtime.Runtime",
                "Runtime.Scheduler",
                "Runtime.Scope",
                "Runtime.Stream",
                "Runtime.Task"
            ]
        },
        {
            "from": "runtime",
            "to": "log",
            "via": [
                "Runtime.Context",
                "Runtime.Runtime",
                "Runtime.Scope"
            ]
        },
        {
            "from": "runtime",
            "to": "loop",
            "via": [
                "Runtime.Context",
                "Runtime.Counters",
                "Runtime.Runtime",
                "Runtime.Scheduler",
                "Runtime.Shard",
                "Runtime.Stack",
                "Runtime.Stream"
            ]
        },
        {
            "from": "runtime",
            "to": "net",
            "via": [
                "Runtime.Stack",
                "Runtime.Stream"
            ]
        },
        {
            "from": "runtime",
            "to": "stream",
            "via": [
                "Runtime.Stream"
            ]
        },
        {
            "from": "runtime",
            "to": "tcp",
            "via": [
                "Runtime.Stack",
                "Runtime.Stream"
            ]
        },
        {
            "from": "runtime",
            "to": "wire",
            "via": [
                "Runtime.Context",
                "Runtime.Stack"
            ]
        },
        {
            "from": "scenario",
            "to": "core",
            "via": [
                "Scenario.Capture",
                "Scenario.Run",
                "Scenario.Script"
            ]
        },
        {
            "from": "scenario",
            "to": "fabric",
            "via": [
                "Scenario.Run"
            ]
        },
        {
            "from": "scenario",
            "to": "frames",
            "via": [
                "Scenario.Run"
            ]
        },
        {
            "from": "scenario",
            "to": "loop",
            "via": [
                "Scenario.Run"
            ]
        },
        {
            "from": "scenario",
            "to": "net",
            "via": [
                "Scenario.Run"
            ]
        },
        {
            "from": "scenario",
            "to": "stream",
            "via": [
                "Scenario.Run"
            ]
        },
        {
            "from": "scenario",
            "to": "tcp",
            "via": [
                "Scenario.Run"
            ]
        },
        {
            "from": "scenario",
            "to": "wire",
            "via": [
                "Scenario.Capture",
                "Scenario.Run",
                "Scenario.Script"
            ]
        },
        {
            "from": "stream",
            "to": "core",
            "via": [
                "Stream.Contract"
            ]
        },
        {
            "from": "tcp",
            "to": "core",
            "via": [
                "Tcp.Stack",
                "Tcp.Table"
            ]
        },
        {
            "from": "tcp",
            "to": "device",
            "via": [
                "Tcp.Stack"
            ]
        },
        {
            "from": "tcp",
            "to": "loop",
            "via": [
                "Tcp.Stack"
            ]
        },
        {
            "from": "tcp",
            "to": "net",
            "via": [
                "Tcp.Stack"
            ]
        },
        {
            "from": "tcp",
            "to": "stream",
            "via": [
                "Tcp.Stack"
            ]
        },
        {
            "from": "tcp",
            "to": "wire",
            "via": [
                "Tcp.Stack",
                "Tcp.Table"
            ]
        }
    ]
});
