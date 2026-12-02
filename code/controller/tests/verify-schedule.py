"""Exercise negotiated scheduling through the synthetic controller simulator."""
import json
from contextlib import contextmanager
from copy import deepcopy
from pathlib import Path
import subprocess
import sys

from jsonschema import Draft202012Validator, FormatChecker

WIRE = Path(__file__).resolve().parents[3] / "contracts" / "zone-a" / "v1"
EXT = "schedule-controls-v1"


def read(name):
    return json.loads((WIRE / name).read_text(encoding="utf-8"))


def read_validators():
    base = read("exchange.schema.json")
    extension = read("schedule-controls.schema.json")
    Draft202012Validator.check_schema(extension)
    return tuple(Draft202012Validator(doc, format_checker=FormatChecker()) for doc in (base, extension))


@contextmanager
def controller(sim):
    v1, extension = read_validators()
    response = next(v["document"] for v in read("vectors.json") if v["name"] == "desired")
    config = response["desired_config"]
    config["schedule"]["enabled"] = False
    config["schedule_controls"] = {"version": EXT, "timezone": "Asia/Saigon", "reservations": [], "blocks": []}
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
            yield call, exchange, config, v1, extension
        finally:
            p.stdin.write("quit\n")
            p.stdin.flush()
            assert p.wait(timeout=10) == 0


def blocks(sim):
    with controller(sim) as (call, exchange, config, v1, schema):
        config["schedule_controls"]["blocks"] = [
            {"block_id": 3, "kind": "once", "start_at": "2026-11-18T00:01:00Z",
             "end_at": "2026-11-18T00:03:00Z"},
        ]
        v1.validate(call("snapshot"))
        schema.validate(config["schedule_controls"])
        ack = exchange(config)
        assert ack.get("schedule_controls", {}).get("applied") is True, "missing negotiated block application"
        schema.validate(ack["schedule_controls"])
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
    print("PASS schedule wire 3a (negotiation, boundary, attribution, old app, replay)")


def reservations(sim):
    with controller(sim) as (call, exchange, config, v1, schema):
        config["schedule_controls"]["reservations"] = [
            {"reservation_id": 7, "at": "2026-11-18T00:02:00Z", "duration_seconds": 15},
            {"reservation_id": 1, "at": "2026-11-18T00:01:00+00:00", "duration_seconds": 30},
        ]
        schema.validate(config["schedule_controls"])
        ack = exchange(config)
        assert ack.get("schedule_controls", {}).get("applied") is True, "missing negotiated queue application"
        call("advance 60000")
        report = call("snapshot")
        active = report["snapshot"]["active_session"]
        ref = {"reservation_id": 1, "scheduled_at": "2026-11-18T00:01:00.000Z"}
        schema.validate(report["schedule_controls"])
        assert report["schedule_controls"]["active_reservation"] == ref
        assert active["trigger_source"] == "reservation"
        started = next(e for e in report["reports"] if e["kind"] == "session_started")
        occurrence = next(e for e in report["reports"] if e["kind"] == "occurrence_decided")
        assert active["session_id"] == started["session_id"] == occurrence["session_id"]
        assert started["config_ref"] == occurrence["config_ref"] == config["config_ref"]
        assert occurrence["payload"] == {
            "occurrence_id": "zone-a.r.1", "scheduled_at": ref["scheduled_at"], "reservation": ref,
            "disposition": "started",
        }
        assert started["payload"]["reservation"] == ref
        old = exchange(negotiated=False)
        v1.validate(old)
        assert old["snapshot"]["active_session"]["trigger_source"] == "schedule"
        assert not old["reports"]
        stop = {
            "request_id": "stop-legacy", "kind": "stop", "zone_id": "zone-a", "binding_ref": "zone-a-v1",
            "boot_id": report["boot_id"], "confirmed_at": ref["scheduled_at"],
        }
        stopped = exchange(negotiated=False, stops=[stop])
        v1.validate(stopped)
        assert stopped["snapshot"]["output"] == "off"
        assert any(e["kind"] == "stop_processed" and e["request_id"] == stop["request_id"]
                   for e in stopped["reports"])
        again = exchange()
        assert occurrence in again["reports"]
        ended = next(e for e in again["reports"] if e["kind"] == "session_ended")
        assert ended["session_id"] == active["session_id"] and ended["payload"]["reservation"] == ref
        exchange(acked_event_ids=[e["event_id"] for e in again["reports"]])
        call("reboot")
        call("clock synced")
        exchange()
        call("advance 60000")
        active = call("snapshot")["schedule_controls"]["active_reservation"]
        assert active["reservation_id"] == 7
    print("PASS schedule wire 3b (reservation/session links, legacy STOP and reports, reboot)")


def malformed(sim):
    with controller(sim) as (call, exchange, config, v1, schema):
        legacy = deepcopy(config)
        del legacy["schedule_controls"]
        current = exchange(legacy, negotiated=False)
        v1.validate(current)
        call("start")
        stop = {
            "request_id": "stop-invalid-bundle", "kind": "stop", "zone_id": "zone-a", "binding_ref": "zone-a-v1",
            "boot_id": current["boot_id"], "confirmed_at": "2026-11-18T00:00:00Z",
        }
        config["config_ref"] = "time-fraction"
        ext = config["schedule_controls"]
        ext["blocks"] = [{"block_id": 1, "kind": "once", "start_at": "2026-11-18T00:02:00.00001Z",
                          "end_at": "2026-11-18T00:03:00Z"}]
        assert not schema.is_valid(ext)
        result = exchange(config, stops=[stop])
        assert result["control_epoch"] == 1 and result["snapshot"]["output"] == "off"
        assert result["snapshot"]["applied_config_ref"] == legacy["config_ref"]
        assert any(e["kind"] == "config_rejected" and e["config_ref"] == config["config_ref"]
                   for e in result["reports"])
        for field, items in (
            ("blocks", [{"block_id": i + 1, "kind": "weekly", "days_of_week": [1, 7],
                         "start_local_time": "22:00", "duration_minutes": 2000} for i in range(17)]),
            ("reservations", [{"reservation_id": 1, "at": "2026-11-18T00:02:00Z", "duration_seconds": 15},
                              {"reservation_id": 2, "at": "2026-11-18T00:02:00Z", "duration_seconds": 30}]),
        ):
            bad = deepcopy(config)
            bad["config_ref"] = "invalid-" + field
            bad["schedule_controls"].update(blocks=[], reservations=[])
            bad["schedule_controls"][field] = items
            result = exchange(bad)
            assert any(e["kind"] == "config_rejected" and e["config_ref"] == bad["config_ref"]
                       for e in result["reports"])
        maximum = deepcopy(config)
        maximum["config_ref"] = "maximum"
        maximum["schedule_controls"]["blocks"] = [
            {"block_id": i + 1, "kind": "weekly", "days_of_week": [7, 1], "start_local_time": "22:00",
             "duration_minutes": 600} for i in range(16)
        ]
        maximum["schedule_controls"]["reservations"] = [
            {"reservation_id": i + 1, "at": f"2026-11-18T01:{i:02d}:00Z", "duration_seconds": 15}
            for i in range(16)
        ]
        schema.validate(maximum["schedule_controls"])
        result = exchange(maximum)
        assert result["snapshot"]["applied_config_ref"] == "maximum"
    print("PASS schedule wire validation (STOP with malformed config, exact minute, caps, duplicate slot)")


if __name__ == "__main__":
    sim = Path(sys.argv[1])
    if "--reservations-only" in sys.argv:
        reservations(sim)
    else:
        blocks(sim)
        reservations(sim)
        malformed(sim)
