"""Exercise the example programs over their own TCP peers, without a NIC."""

import subprocess
import sys
import unittest


def run(binary, *args, success=True):
    result = subprocess.run([binary, *args], capture_output=True, timeout=10, check=False)
    if result.returncode != (0 if success else 1):
        raise AssertionError(f"{result.args} returned {result.returncode}: {result.stdout!r} {result.stderr!r}")
    return result


class Examples(unittest.TestCase):
    def test_orders(self):
        # One ordinary tick, one split between sends and two delivered together.
        # The second order in the pair must survive a full transmit queue.
        output = run(ticks).stdout.decode().splitlines()
        self.assertEqual(output, [
            f"{mode}  4 ticks, 4 verified orders, 1 retry"
            for mode in ("brick", "queued", "persistent")
        ])

    def test_http(self):
        response = run(http).stdout
        body = b'{"symbol":"ALOE","price":10125}\n'
        self.assertEqual(response, b"HTTP/1.0 200 OK\r\nContent-Type: application/json\r\n"
                         + f"Content-Length: {len(body)}\r\n\r\n".encode() + body)

    def test_http_invalid_arguments(self):
        for host, path in [("bad\r\nHost: injection", "/"), ("venue", "path"), ("venue", "/sp ace")]:
            result = run(http, "port", "192.0.2.1/24", "-", "192.0.2.2:80", host, path, success=False)
            self.assertIn(b"usage", result.stderr)

    def test_unreachable_peer_is_a_failure(self):
        # The null PMD accepts frames and never answers an ARP request.
        device = ["net_null0", "192.0.2.1/24"]
        eal = ["--", "--no-huge", "--in-memory", "--no-pci", "--no-telemetry", "-m", "128", "--vdev=net_null0"]
        for binary in (echo, echo_tasks):
            with self.subTest(client=binary):
                result = run(binary, *device, "--connect", "192.0.2.2:7", "--learn-arp", *eal, success=False)
                self.assertIn(b"echo failed", result.stderr)
        result = run(http, *device, "-", "192.0.2.2:80", "venue.test", "/quote", *eal, success=False)
        self.assertIn(b"neighbour unresolved", result.stderr)

    def test_retry_after_deadline(self):
        result = run(reconnect)
        self.assertIn(b"attempt 1 deadline exceeded", result.stdout)
        self.assertIn(b"attempt 2 received welcome", result.stdout)

    def test_retry_limit(self):
        result = run(reconnect, "--outage", success=False)
        self.assertEqual(result.stdout.count(b"deadline exceeded"), 3)
        self.assertNotIn(b"received welcome", result.stdout)
        self.assertIn(b"deadline exceeded", result.stderr)


if __name__ == "__main__":
    _, ticks, http, reconnect, echo, echo_tasks = sys.argv
    unittest.main(argv=[sys.argv[0]])
