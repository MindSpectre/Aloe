<div align="center">

![Aloe](./docs/assets/aloe.svg)

**Low-latency TCP/IP for C++26 on Linux**

[Get started](docs/guides/getting-started.md) · [Examples](docs/guides/client-examples.md) · [Architecture](docs/architecture/overview.md)

</div>

Aloe is a userspace TCP/IP stack built on DPDK. Each connection stays on one core. Your application can read a market tick directly from the receive buffer and write an order into the outgoing packet.

Drive the [TCP brick](docs/architecture/tcp.md) from your own polling loop, or use `co_await` with the [runtime](docs/architecture/runtime.md), which runs one thread per queue.

## From tick to order

On one Ryzen 5 7600X core, the TCP brick took **180 ns at p50** and **290 ns at p99** to turn a 64-byte tick into a 128-byte order. The [benchmark](docs/benchmarks/established-tcp.md) used one established connection and an in-memory device, excluding NIC and wire latency.

The [Linux TCP comparison](docs/benchmarks/linux-tcp.md) measures round trips and throughput on a virtual link. Write size changed which stack led. Tail latency and bulk throughput remain under investigation.

## Try it locally

With the [toolchain](docs/guides/getting-started.md) installed, run this from the repository root. The two TCP stacks communicate in memory without root privileges, hugepages or a network card.

```sh
cmake --preset debug
cmake --build --preset debug \
  --target Aloe.Examples.TickToOrder
cd build/debug/examples/tick_to_order
./Aloe.Examples.TickToOrder
```

The [demo](https://github.com/MindSpectre/Aloe/blob/main/examples/tick_to_order/tick_to_order.cpp) runs the TCP brick and two runtime readers. Each should report `4 verified orders, 1 retry`.

<details>
<summary>Use Aloe in a CMake project</summary>

[Add Aloe to your project](https://github.com/MindSpectre/Aloe/blob/main/docs/guides/getting-started.md#use-aloe-in-a-cmake-project),
then include the modules you need. For example, `#include <aloe/tcp>` pairs with `Aloe::Common::Tcp`.

| Module | CMake target |
|---|---|
| [core](docs/architecture/core.md) | `Aloe::Common::Core` |
| [execution](docs/architecture/execution.md) | `Aloe::Common::Execution` |
| [log](docs/architecture/log.md) | `Aloe::Common::Log` |
| [wire](docs/architecture/wire.md) | `Aloe::Common::Wire` |
| [device](docs/architecture/device.md) | `Aloe::Common::Device` |
| [ethdev](docs/architecture/device.md) | `Aloe::Devices::Ethdev` |
| [loop](docs/architecture/loop.md) | `Aloe::Common::Loop` |
| [net](docs/architecture/net.md) | `Aloe::Common::Net` |
| [stream](docs/architecture/stream.md) | `Aloe::Common::Stream` |
| [tcp](docs/architecture/tcp.md) | `Aloe::Common::Tcp` |
| [runtime](docs/architecture/runtime.md) | `Aloe::Common::Runtime` |
| [fabric](docs/architecture/fixtures.md) | `Aloe::Fixtures::Fabric` |
| [frames](docs/architecture/fixtures.md) | `Aloe::Fixtures::Frames` |
| [scenario](docs/architecture/scenario.md) | `Aloe::Fixtures::Scenario` |

</details>

**Pre-v1.** Only `release-v1` will guarantee full API and ABI compatibility. The [public interfaces](docs/architecture/v1-contract.md) are under review. Other branches, including `main`, carry no compatibility guarantee.
[Roadmap](docs/roadmap.md) · [Contributing](https://github.com/MindSpectre/Aloe/blob/main/CONTRIBUTING.md) · [BSD 3-Clause](https://github.com/MindSpectre/Aloe/blob/main/LICENSE)
