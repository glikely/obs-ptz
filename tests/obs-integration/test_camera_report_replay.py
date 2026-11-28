"""Camera reports replayed: ptzsim as the camera a report was made of.

Given a report with --visca-report, ptzsim answers what the camera answered
as it did, and refuses what it refused (see scripts/ptzsim/backends/
visca_report.py). So each report sent in, kept in tests/camera-reports/,
is a camera the plugin is tested against: the command set the plugin
chooses for it must ask it only for what it has.
"""

import json
import time
from pathlib import Path

import pytest

from conftest import REPO_ROOT
from test_camera_report import report
from test_visca_profiles import camera

REPORTS = sorted((REPO_ROOT / "tests" / "camera-reports").glob("*.json"))


def replaying(made, tmp_path):
    """ptzsim's arguments to be the camera `made` is a report of"""
    path = tmp_path / "replayed.json"
    path.write_text(json.dumps(made))
    return {"flags": ("--visca-report", str(path))}


def test_a_replayed_camera_answers_as_the_camera_did(request, obs_world, tmp_path):
    """A report of the replayed camera is the report it was replayed from"""
    sim, _, device_name = camera(request, obs_world, tmp_path)
    made = report(obs_world, tmp_path, device_name)

    (tmp_path / "replay").mkdir()
    replay, state, device_name = camera(request, obs_world, tmp_path / "replay", sim_args=replaying(made, tmp_path))
    assert (state["vendor_id"], state["model_id"]) == (0x0109, 0x2020)
    again = report(obs_world, tmp_path / "replay", device_name)

    assert again["camera"] == made["camera"]
    assert again["command_set"] == made["command_set"]
    assert {i["inquiry"]: i for i in again["inquiries"]} == {i["inquiry"]: i for i in made["inquiries"]}
    assert {c["key"]: c for c in again["commands"]} == {c["key"]: c for c in made["commands"]}
    assert again["draft_command_set"] == made["draft_command_set"]


def test_a_replayed_camera_refuses_what_the_camera_did(request, obs_world, tmp_path):
    """And doesn't answer what it didn't, and takes what it took, as ptzsim
    has it, so what is set shows in what is read back"""
    made = {
        "report": "obs-ptz camera report", "format": 1, "protocol": "visca",
        "camera": {"vendor_id": "0123", "model_id": "0009", "rom_version": "0001"},
        "inquiries": [
            {"inquiry": "81090002ff", "reply": "9050012300090001ff"},
            {"inquiry": "81090400ff", "reply": "905002ff"},
            {"inquiry": "81090435ff", "reply": "905000ff"},
            {"inquiry": "81090447ff", "reply": "905000000000ff"},
        ],
        "commands": [
            {"key": "wb_mode", "command": "8101043500ff", "result": "completed"},
            {"key": "ae_mode", "command": "8101043900ff", "result": "syntax error"},
        ],
    }
    sim, state, device_name = camera(request, obs_world, tmp_path, sim_args=replaying(made, tmp_path),
                                   read={"wb_mode", "zoom_pos"})
    assert (state["vendor_id"], state["model_id"]) == (0x0123, 0x0009)
    # what isn't in the report isn't there: ae_mode isn't read
    assert "ae_mode" not in state
    assert sim.syntax_errors() > 0

    obs_world.set_device_state(device_name, wb_mode=1)
    obs_world.wait_for_device_state(device_name, tmp_path / "set.json", lambda r: r["state"]["wb_mode"] == 1,
                                    timeout=10)
    errors = sim.syntax_errors()
    obs_world.set_device_state(device_name, ae_mode=3)
    sim.wait_for(lambda s: s["visca_syntax_errors"] > errors)
    assert sim.state()["visca"]["ae_mode"] == 0


@pytest.mark.parametrize("path", REPORTS, ids=[p.stem for p in REPORTS])
def test_the_plugin_asks_a_reported_camera_only_for_what_it_has(request, obs_world, tmp_path, path):
    """The command set the plugin chooses for each camera that has been
    reported asks it for nothing it doesn't have: when it first reads
    everything, and then one inquiry a second. One the plugin has no command
    set for gets the generic one,
    which finds out what the camera doesn't have by asking."""
    made = json.loads(Path(path).read_text())
    # over the link it was made over: a camera can answer with 0xff in a reply,
    # which only VISCA-over-IP's framing carries
    sim, state, device_name = camera(request, obs_world, tmp_path, read={"model_id"},
                                   sim_args={"flags": ("--visca-report", str(path)),
                                             "udp": made.get("type") == "visca-over-ip"})
    if state.get("model_name") is None or made.get("command_set") == "generic":
        pytest.skip("the plugin has no command set for it")
    # from the first request: one the camera doesn't have is asked once,
    # and not again; everything is read when the device connects, then one
    # inquiry a second
    time.sleep(12)
    assert sim.syntax_errors() == 0


def test_a_reply_too_short_to_read_isnt_asked_for_again_at_once(request, obs_world, tmp_path):
    """An OBSBOT Tail Air answers the iris inquiry with 90 50 00 00 ff, too
    short for the iris. It used to be asked again as soon as it was
    answered, as fast as the link went, and nothing else was read; now it
    is taken as one the camera doesn't have"""
    made = {
        "report": "obs-ptz camera report", "format": 1, "protocol": "visca",
        "camera": {"vendor_id": "0123", "model_id": "0009", "rom_version": "0001"},
        "inquiries": [
            {"inquiry": "81090002ff", "reply": "9050012300090001ff"},
            {"inquiry": "81090400ff", "reply": "905002ff"},
            {"inquiry": "81090447ff", "reply": "905000000000ff"},
            {"inquiry": "8109044bff", "reply": "90500000ff"},
        ],
        "commands": [],
    }
    sim, state, device_name = camera(request, obs_world, tmp_path, sim_args=replaying(made, tmp_path),
                                   read={"zoom_pos"})
    time.sleep(5)
    counts = sim.state()["visca_inquiry_counts"]
    assert 0 < counts.get("8109044b", 0) <= 2, counts
    assert counts.get("81090447", 0) >= 10, counts
