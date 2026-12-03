"""Small native build-record fixture for installer and packager unit tests."""

import hashlib
import json
import struct


def sampler_bundle(folder, installer, version, *, sources="a" * 64, marker=b"", revision=None):
    folder.mkdir(parents=True, exist_ok=True)
    header = bytearray(90)
    header[:2] = b"MZ"
    struct.pack_into("<I", header, 60, 64)
    header[64:68] = b"PE\0\0"
    struct.pack_into("<H", header, 68, 0x8664)
    struct.pack_into("<HH", header, 86, 0x2000, 0x20b)
    image = bytes(header) + b"python310.dll\0OpenMaya.dll\0PyInit__maya_pose\0" + marker
    (folder / installer.SAMPLER_FILE).write_bytes(image)
    receipt = folder / installer.SAMPLER_BUILD_FILE
    receipt.write_text(json.dumps({
        "target": installer.SAMPLER_TARGET,
        "sampler_abi": installer.SAMPLER_ABI,
        "component_version": version,
        "compiler": 194435228,
        "maya_api": 20240200,
        "source_revision": revision,
        "build_inputs_sha256": sources,
        "binary_sha256": hashlib.sha256(image).hexdigest(),
    }), encoding="utf-8")
    return receipt
