"""Exercise negotiated scheduling through the synthetic controller simulator."""
import json
from pathlib import Path
import subprocess
import sys

from jsonschema import Draft202012Validator, FormatChecker

WIRE = Path(__file__).resolve().parents[3] / "contracts" / "zone-a" / "v1"
EXT = "schedule-controls-v1"


def read(name):
    return json.loads((WIRE / name).read_text(encoding="utf-8"))


def main(sim):
    v1 = Draft202012Validator(read("exchange.schema.json"), format_checker=FormatChecker())
    response = next(v["document"] for v in read("vectors.json") if v["name"] == "desired")
    config = response["desired_config"]
    config["schedule"]["enabled"] = False
    config["schedule_controls"] = {
        "version": EXT, "timezone": "Asia/Saigon", "reservations": [],
        "blocks": [{"block_id": 3, "kind": "once", "start_at": "2026-11-18T00:01:00Z",
                    "end_at": "2026-11-18T00:03:00Z"}],
    }
    with subprocess.Popen([sim], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, encoding="utf-8") as p:
        def call(command):
            p.stdin.write(command + "\n")
            p.stdin.flush()
            reply = json.loads(p.stdout.readline())
            assert "error" not in reply, (command, reply)
            return reply

        def exchange(desired_config=None, negotiated=True, **kwargs):
            body = {**response, "desired_config": desired_config, **kwargs}
            if negotiated:
                body["schedule_extension"] = EXT
            else:
                v1.validate(body)
            return call("exchange " + json.dumps(body, separators=(",", ":")))

        try:
            v1.validate(call("snapshot"))
            ack = exchange(config)
            assert ack.get("schedule_controls", {}).get("applied") is True, "missing negotiated block application"
            assert ack["reports"][0]["payload"]["schedule_controls"] == EXT
            call("advance 50000")
            started = call("start")
            assert started["snapshot"]["output"] == "on"
            # No controller tick between the start and civil block boundary.
            call("gap 10000")
            report = call("snapshot")
            closed = next(e for e in report["reports"] if e["kind"] == "session_ended")
            assert closed["payload"]["reason"] == "BLOCK_WINDOW_ACTIVE"
            assert closed["payload"]["outcome"] == "stopped"
            assert closed["payload"]["output_duration_seconds"] == 10
            assert closed["payload"]["block"] == {"config_ref": "cfg-1", "block_id": 3}
            assert report["schedule_controls"]["active_block"] == closed["payload"]["block"]
            assert call("start")["opens"] == 1
            old = exchange(negotiated=False)
            v1.validate(old)
            assert closed["event_id"] not in {r["event_id"] for r in old["reports"]}
            exchange(negotiated=False, acked_event_ids=[closed["event_id"]])
            again = exchange()
            assert closed in again["reports"], "unsent extension report was lost or changed"
        finally:
            p.stdin.write("quit\n")
            p.stdin.flush()
            assert p.wait(timeout=10) == 0
    print("PASS schedule wire 3a (negotiation, boundary, attribution, old app, replay)")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
