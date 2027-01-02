"""Opt-in private box probe over the existing authored-room event overlay."""
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
SOURCES = [Path(__file__).resolve(), HERE/"RoomBox.h"]
MARKER = "RVX_ROOM_BOX "
CENTER = [3.8125, .625, -1.875]
EXTENT = [1.5, 1.25, 1.125]
BLEND = .375
BOX = dict(center=CENTER, extent=EXTENT, blendDistance=BLEND,
           boxProjectionSize=[2*x for x in EXTENT], boxProjectionOffset=[0., 0., 0.],
           priority=100, nearClip=.100000001, farClip=100, useBoxProjection=True,
           useHDR=True, hasValidData=True, shape="Box", assetSource="Custom")


def transform(text):
    setup = "    m_failure.clear();"
    ready = "    if (m_roomGI && !m_giEnabled && m_scene.IsFullyResident() && m_environment.IsValid())\n    {"
    if ("RoomBox" in text or text.count("CoatEvent::CaptureEvidence(") != 1 or
            text.count(setup) != 1 or text.count(ready) != 1 or text.count("        m_giEnabled = true;") != 1):
        raise ValueError("Expected the single room event overlay before the box probe")
    text = text.replace(setup, setup+"""
    if (!RoomBox::Enabled().has_value())
    {
        error = "Expected the private room probe selector to be 0 or 1";
        return false;
    }""")
    return '#include "RoomBox.h"\n'+text.replace(ready, ready+"""
        if (!RoomBox::Install(context, m_environment))
        {
            m_failure = "Failed to bind the room reflection probe to the resident environment";
            return;
        }""")


def _unique(pairs):
    row = dict(pairs)
    if len(row) != len(pairs):
        raise ValueError("Duplicate room probe field")
    return row


def verify(folder, enabled):
    lines = (Path(folder)/"host.log").read_text(encoding="utf8", errors="replace").splitlines()
    events = [line for line in lines if "RVX_ROOM_BOX" in line]
    if type(enabled) is not bool or len(events) != 1 or not events[0].startswith(MARKER):
        raise ValueError("Expected exactly one room probe event")
    row = json.loads(events[0][len(MARKER):], object_pairs_hook=_unique)
    if not isinstance(row, dict) or row.get("enabled") is not enabled:
        raise ValueError("Mismatched probe selection")
    for key in ("skybox", "prefilteredEnvironmentAssetId", "entity"):
        value = row.get(key)
        if type(value) is not int or not 0 <= value < 2**64 or (value == 0) != (key == "entity" and not enabled):
            raise ValueError("Invalid room probe identity: "+key)
    expected = {"enabled", "skybox", "prefilteredEnvironmentAssetId", "entity"}
    if enabled:
        expected.update(BOX)
        expected.add("customCubemapAssetId")
        if (row["entity"] == row["skybox"] or type(row.get("customCubemapAssetId")) is not int or
                row["customCubemapAssetId"] != row["prefilteredEnvironmentAssetId"]):
            raise ValueError("Probe cubemap does not match the published environment")
        for key, value in BOX.items():
            actual = row.get(key)
            if (actual != value or (type(value) is bool and actual is not value) or
                    (type(value) is list and any(type(v) not in (float, int) for v in actual))):
                raise ValueError("Unexpected room probe setting: "+key)
    if set(row) != expected:
        raise ValueError("Unexpected room probe event schema")
    return row
