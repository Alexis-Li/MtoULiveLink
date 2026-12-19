"""Test-peer declarations for the default character space."""

def level_world(revision=1):
    return {
        "mode": "level_world",
        "space_revision": revision,
        "anchor": {
            "location_cm": [0, 0, 0],
            "rotation_deg": {"roll": 0, "pitch": 0, "yaw": 0},
            "scale": [1, 1, 1],
        },
    }
