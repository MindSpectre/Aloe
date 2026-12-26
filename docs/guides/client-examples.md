# Three TCP clients

Run these from the repository root after [setting up the toolchain](getting-started.md).
The default runs use two Aloe TCP stacks on an in-memory Ethernet link. They need no
root privileges, hugepages, network card or Internet access.

```sh
cmake --preset debug
cmake --build --preset debug --target Aloe.Examples.TickToOrder Aloe.Examples.HttpGet Aloe.Examples.ReconnectingClient
./build/debug/examples/tick_to_order/Aloe.Examples.TickToOrder
./build/debug/examples/http_get/Aloe.Examples.HttpGet
./build/debug/examples/reconnecting_client/Aloe.Examples.ReconnectingClient
```

The [shared setup](../../examples/support/demo_network.hpp) gives each endpoint a port,
an IPv4 address and a static neighbour. One thread advances the fabric and each endpoint
by one millisecond per step. Five simulated seconds bound the exchange. A parked task
gets a stop request before its shard is destroyed. These runs illustrate behavior.
For latency measurements use the [benchmark guide](../benchmarks/established-tcp.md).

## Turn a tick into an order

Start with [the trader](../../examples/tick_to_order/tick_to_order.cpp). Each 64-byte
tick begins with an ID. The trader writes that ID into every byte of a 128-byte order.
The peer checks every byte in sequence. The example runs the same exchange three times.

```text
brick  4 ticks, 4 verified orders, 1 retry
queued  4 ticks, 4 verified orders, 1 retry
persistent  4 ticks, 4 verified orders, 1 retry
```

| Path | Where the trader runs | How unread bytes get another turn |
|---|---|---|
| Brick | During TCP input in the application's loop | Drain queued data on the connection's events when credit returns. |
| Queued | A task receives a borrowed view from `read()` | Call `consume` with the processed prefix and wait for sufficient credit. |
| Persistent | A synchronous handler inside `receive_each` | Return the consumed count. `RetryWhenWritable{order_size}` waits for credit and rearms the handler on a short count. |

The venue sends one ordinary tick, splits the second after seven bytes, then sends the
last two together. The trader retains the ID and the number of bytes already consumed.
It never holds a view into the previous packet.

The trader has room for one unacknowledged segment. Its third order fills that slot.
When the fourth order cannot be sent, the trader leaves the bytes completing the fourth
tick unread. Once the ACK arrives, it retries. Update application state only after
`try_send(size, writer)` returns true, since the writer can run before a refusal.
See [direct delivery](../architecture/tcp.md#direct-application-delivery) and
[persistent receive](../architecture/runtime.md#persistent-receive).

## Fetch a quote over HTTP

[HttpGet](../../examples/http_get/http_get.cpp) makes one plain HTTP/1.0 request.
The local server checks the request and sends a JSON quote. It splits a header across
two writes, waiting for the first ACK in between. The client drains every readable
chunk before it waits again. The read borrows the queued packet data. This
application explicitly copies it into a string to print after the stream closes.
An empty successful read marks EOF. The task checks each stream result and
returns the first transport error to the caller. A successful `send` reports
the full byte count, which this client can ignore after checking for failure.
See the [runtime comparison](../benchmarks/runtime-contract.md).

```text
HTTP/1.0 200 OK
Content-Type: application/json
Content-Length: 32

{"symbol":"ALOE","price":10125}
```

The client requests `Connection: close`, limits the response to 1 MiB including headers
and uses one five-second deadline for connect, send, receive and close. It checks for
an HTTP status line prefix and the end of the headers. A zero exit status does not
imply a 2xx response or validate the body against Content-Length. The example leaves
redirects, chunk decoding, TLS and a general HTTP parser to later protocol work.

### Use a DPDK port

With arguments, the same `get` task runs on one runtime shard with learned neighbours.
Supply the IPv4 destination separately from the HTTP Host. For a nonstandard port,
include the port in Host if required by the server.

```text
Aloe.Examples.HttpGet <device> <local-ip/prefix> <gateway|-> <server-ip:port> <host> </path> [-- <EAL arguments...>]
```

On a configured data port, substitute your device, local address, gateway and an HTTP
server you want to query. Use `-` for a server on the same subnet. The shell can
resolve the name before Aloe starts.

```sh
host=example.com
ip=$(getent ahostsv4 "$host" | awk 'NR == 1 {print $1}')
./build/debug/examples/http_get/Aloe.Examples.HttpGet \
    0000:03:00.0 192.0.2.10/24 192.0.2.1 "$ip:80" "$host" /
```

The addresses above illustrate the argument order. Your data interface needs a
working route to the server. See [device setup](getting-started.md#manual-tests)
for the EAL options. A redirect to HTTPS will be printed as received.

## Reconnect with a deadline

[ReconnectingClient](../../examples/reconnecting_client/reconnecting_client.cpp)
drops the first outgoing frame. The SYN receives no reply. The first connect stops
after 100 simulated milliseconds and the second receives the greeting.

```text
attempt 1 timed out
attempt 2 received welcome
```

To drop every outgoing frame, run the following command. It prints three timeouts
and exits with status 1.

```sh
./build/debug/examples/reconnecting_client/Aloe.Examples.ReconnectingClient --outage
```

The example converts the stopped completion into an empty optional. Its only source of
stop during a normal attempt is the deadline. A service that also requests cancellation
must account for that before retrying. Refusal can be retried, while other stream errors
end this example. Backoff is 50 ms and then 100 ms. After the last attempt the
example reports `Refused` for a refusal or `TimedOut` for an expired deadline.
This conversion belongs to the retry loop. The runtime still delivers deadline
expiry through the stopped channel. The client retries only the open.
An application that has already sent a request needs its own rule for replay.
