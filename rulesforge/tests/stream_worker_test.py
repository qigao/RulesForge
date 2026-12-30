import json
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest


WORKER = pathlib.Path(sys.argv.pop(1))
FIXTURE = pathlib.Path(sys.argv.pop(1))

RULES = """import schema "order.schema"
declare WindowAmount result: double end
declare Delivery sink: String, body: String end
rule "Dispatch window amount"
when
    $amount: WindowAmount(result > 0) from accumulate(
        $order: Order() over window:time(100ms) from entry-point "orders",
        sum($order.amount)
    )
then
    call "pricing.calculate"($amount.result) into $price
    if ($price.total > 30.0) {
        insert Delivery { sink = "alerts", body = "high" }
    } else {
        insert Delivery { sink = "alerts", body = "normal" }
    }
end
"""


def frame(data):
    return struct.pack(">I", len(data)) + data


def field(value):
    return struct.pack(">H", len(value)) + value


def validate_route(entry_point, fact_type):
    return frame(b"V" + field(entry_point) + field(fact_type))


def push(time, event_id):
    return frame(
        b"P" + struct.pack(">q", time) + field(event_id) + field(b"orders") +
        field(b"Order") + b'{"amount":15,"total":0,"done":false}'
    )


def watermark(time):
    return frame(b"W" + struct.pack(">q", time))


def ack(batch_id):
    return frame(b"A" + struct.pack(">Q", batch_id))


def batch(batch_id, expired=0, body=None):
    header = b"B" + struct.pack(">QBQH", batch_id, 0, expired, int(body is not None))
    return frame(header if body is None else header + field(b"alerts") + field(body))


class WorkerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.bundle_dir = pathlib.Path(self.tmp.name) / "verified bundle"
        shutil.copytree(FIXTURE, self.bundle_dir)
        (self.bundle_dir / "pricing.rfl").write_text(RULES, encoding="utf-8")

    def run_worker(self, data, bundle="bundle.json"):
        return subprocess.run(
            [str(WORKER), str(self.bundle_dir / bundle)],
            input=data, capture_output=True, timeout=12, check=False,
        )

    def test_window_outputs_and_ordered_acknowledgement(self):
        result = self.run_worker(
            watermark(100) + push(200, b"later") + push(110, b"earlier") +
            ack(2) + ack(1) + ack(2) + ack(3) +
            watermark(110) + ack(4) + watermark(200) + ack(5) +
            watermark(210) + ack(6) + frame(b"D") + ack(7)
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(
            result.stdout,
            frame(b"R") + batch(1) + batch(2) + batch(3) +
            frame(b"E" + struct.pack(">I", 2)) + frame(b"K") * 3 +
            batch(4, body=b"normal") + frame(b"K") +
            batch(5, body=b"high") + frame(b"K") +
            batch(6, expired=1, body=b"normal") + frame(b"K") +
            batch(7) + frame(b"K"),
        )

    def test_keyed_filter_survives_capacity_rejection_and_rebuilds_on_replay(self):
        bundle = self.bundle_dir / "bundle.json"
        program = json.loads(bundle.read_text(encoding="utf-8"))
        program["bindings"][0].update(
            parameters=["string", "string", "double"],
            state={"key_parameters": [0, 1], "max_keys": 2},
        )
        bundle.write_text(json.dumps(program), encoding="utf-8")
        with (self.bundle_dir / "order.schema").open("a", encoding="utf-8") as schema:
            schema.write("\nmessage Sample { string device; string point; double value; }\n")
        (self.bundle_dir / "pricing.toad").write_text("""
function calculate(device, point, x, prior) {
    if (prior == null) { return map {total: x}; };
    return map {total: 0.5 * prior.total + 0.5 * x};
};
export("calculate");
""", encoding="utf-8")
        (self.bundle_dir / "pricing.rfl").write_text("""
import schema "order.schema"
declare Delivery sink: String, body: String end
rule "Filter"
when
    $s: Sample() from entry-point "samples"
then
    call "pricing.calculate"($s.device, $s.point, $s.value) into $ema
    if ($ema.total > 30) {
        insert Delivery { sink = "alerts", body = "high" }
    } else {
        insert Delivery { sink = "alerts", body = "normal" }
    }
end
""", encoding="utf-8")

        def sample(time, device, value):
            payload = {"device": device, "point": "temp", "value": value}
            return frame(b"P" + struct.pack(">q", time) + field(str(time).encode()) +
                         field(b"samples") + field(b"Sample") + json.dumps(payload).encode())

        events = (sample(1, "a", 20) + ack(1) + sample(2, "b", 80) + ack(2) +
                  sample(3, "c", 99) + sample(4, "a", 40) + ack(3) + sample(5, "a", 50) + ack(4))
        expected = (frame(b"R") + batch(1, body=b"normal") + frame(b"K") +
                    batch(2, body=b"high") + frame(b"K") + frame(b"E" + struct.pack(">I", 10)) +
                    batch(3, body=b"normal") + frame(b"K") + batch(4, body=b"high") + frame(b"K"))
        for _ in range(2):
            result = self.run_worker(events)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, expected)

    def test_route_validation_preserves_the_first_batch(self):
        result = self.run_worker(
            validate_route(b"orders", b"Order") +
            validate_route(b"unknown", b"Order") +
            validate_route(b"orders", b"Price") +
            validate_route(b"orders", b"UnknownType") +
            watermark(100) + push(100, b"event") + ack(1) + ack(2)
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        invalid_route = frame(b"E" + struct.pack(">I", 2))
        self.assertEqual(
            result.stdout,
            frame(b"R") + frame(b"K") + invalid_route * 3 +
            batch(1) + batch(2, body=b"normal") + frame(b"K") * 2,
        )

    def test_oversize_and_unsettled_shutdown_fail(self):
        result = self.run_worker(struct.pack(">I", 1024 * 1024 + 1))
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, frame(b"R"))
        self.assertIn(b"invalid request size", result.stderr)

        result = self.run_worker(watermark(100) + ack(1) + push(100, b"event"))
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, frame(b"R") + batch(1) + frame(b"K") + batch(2, body=b"normal"))
        self.assertIn(b"unacknowledged batches", result.stderr)

    def test_missing_program_cannot_become_ready(self):
        result = self.run_worker(b"", bundle="missing.json")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, frame(b"E" + struct.pack(">I", 3)))


if __name__ == "__main__":
    unittest.main()
