from __future__ import annotations

import gzip
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().with_name("verify-peer-image.py")
IMAGE = "training-runtime"
PLATFORM = "linux/amd64"
REPOSITORY = f"chainzano.com/naim/{IMAGE}"
INDEX = "application/vnd.oci.image.index.v1+json"
MANIFEST = "application/vnd.oci.image.manifest.v1+json"
CONFIG = "application/vnd.oci.image.config.v1+json"
LAYER = "application/vnd.oci.image.layer.v1.tar"


def digest(data):
    return f"sha256:{hashlib.sha256(data).hexdigest()}"


def layer_tar(name, data):
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w") as archive:
        info = tarfile.TarInfo(name)
        info.size = len(data)
        archive.addfile(info, io.BytesIO(data))
    return buffer.getvalue()


class VerifyPeerImageTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.release = root / "release.json"
        self.layout = root / "layout"
        self.blobs = self.layout / "blobs" / "sha256"
        self.blobs.mkdir(parents=True)
        self.layers = []
        self.diff_ids = []
        for number, compression in enumerate(("", "+gzip")):
            contents = layer_tar(f"input-{number}", b"local fixture")
            data = gzip.compress(contents, mtime=0) if compression else contents
            self.layers.append(self.write_blob(data, LAYER + compression))
            self.diff_ids.append(digest(contents))

    def blob(self, descriptor):
        return self.blobs / descriptor["digest"].removeprefix("sha256:")

    def write_blob(self, data, media_type):
        descriptor = {"mediaType": media_type, "digest": digest(data), "size": len(data)}
        self.blob(descriptor).write_bytes(data)
        return descriptor

    def write_json(self, document, media_type):
        return self.write_blob(json.dumps(document, sort_keys=True).encode(), media_type)

    def config(self, architecture, **overrides):
        document = {
            "architecture": architecture,
            "os": "linux",
            "config": {"Cmd": ["/usr/bin/fixture"]},
            "rootfs": {"type": "layers", "diff_ids": self.diff_ids},
        }
        document.update(overrides)
        return self.write_json(document, CONFIG)

    def manifest(self, config, layers=None):
        return self.write_json(
            {
                "schemaVersion": 2,
                "mediaType": MANIFEST,
                "config": config,
                "layers": self.layers if layers is None else layers,
            },
            MANIFEST,
        )

    def index(self, descriptors):
        return self.write_json(
            {"schemaVersion": 2, "mediaType": INDEX, "manifests": descriptors}, INDEX
        )

    def write_release(self, pinned, include_platforms=True):
        document = {
            "registry": "chainzano.com",
            "project": "naim",
            "tag": "abcdef0123",
            "images": {IMAGE: f"{REPOSITORY}@{pinned['digest']}"},
        }
        if include_platforms:
            document["platforms"] = {IMAGE: [PLATFORM, "linux/arm64"]}
        self.release.write_text(json.dumps(document), encoding="utf-8")

    def verify(self, platform=PLATFORM):
        return subprocess.run(
            [
                sys.executable,
                str(SCRIPT),
                "--release",
                str(self.release),
                "--layout",
                str(self.layout),
                "--image",
                IMAGE,
                "--platform",
                platform,
            ],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )

    def expect_verified(self, pinned, manifest, config, platform=PLATFORM):
        result = self.verify(platform)
        self.assertEqual(result.returncode, 0, result.stderr)
        receipt = json.loads(result.stdout)
        self.assertEqual(receipt["image"], f"{REPOSITORY}@{pinned['digest']}")
        self.assertEqual(receipt["platform"], platform)
        self.assertEqual(receipt["manifest_digest"], manifest["digest"])
        self.assertEqual(receipt["config_digest"], config["digest"])
        self.assertEqual(receipt["layer_pin"], digest(
            (platform + " " + json.dumps(self.diff_ids, separators=(",", ":"))).encode("ascii")))
        self.assertEqual(receipt["layers"], [layer["digest"] for layer in self.layers])

    def expect_refused(self):
        result = self.verify()
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertEqual(result.stdout, "")

    def test_layer_pin_matches_hostd_format(self):
        # Shared with peer_image_policy_tests.cpp. Layer contents stay opaque to
        # this verifier. The trusted configuration supplies the ordered diff IDs.
        self.diff_ids = ["sha256:" + ch * 64 for ch in "12"]
        self.write_release(self.manifest(self.config("amd64")))
        result = self.verify()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout)["layer_pin"],
                         "sha256:105ae906d0b3aabf4bff4f2bacbc6b27b1435585189ae85ad52fe619820d38e5")

    def verified_pins(self, config, **options):
        self.write_release(self.manifest(config, **options))
        result = self.verify()
        self.assertEqual(result.returncode, 0, result.stderr)
        receipt = json.loads(result.stdout)
        return receipt["layer_pin"], receipt["runtime_pin"]

    def test_runtime_pin_matches_hostd_format(self):
        # Shared with the Hostd C++ tests. Keep Unicode and array order.
        self.diff_ids = ["sha256:" + ch * 64 for ch in "12"]
        runtime = {
            "Cmd": ["/bin/run", "", "caf\u00e9"],
            "Entrypoint": ["sh", "-c"],
            "Env": ["LANG=C.UTF-8", "LABEL=\u96ea"],
            "Healthcheck": {
                "StartInterval": (1 << 63) - 1,
                "Test": ["CMD", "ready"],
                "Timeout": 1000000000,
                "Interval": 0,
                "Retries": None,
            },
            "User": "1000",
            "WorkingDir": "/srv/\u0434\u0430\u043d\u043d\u044b\u0435",
            "Shell": [],
            "StopSignal": None,
            "Labels": {"fixture": "ignored"},
        }
        layer, pin = self.verified_pins(self.config("amd64", config=runtime))
        self.assertEqual(layer,
                         "sha256:105ae906d0b3aabf4bff4f2bacbc6b27b1435585189ae85ad52fe619820d38e5")
        self.assertEqual(pin,
                         "sha256:8ed4d742b14be0bf493c843506c4474ac9c167da27ccdbfca1cb4ea83af59db8")
        reordered = dict(runtime, Env=list(reversed(runtime["Env"])))
        other_layer, other_pin = self.verified_pins(self.config("amd64", config=reordered))
        self.assertEqual(other_layer, layer)
        self.assertNotEqual(other_pin, pin)

    def test_runtime_pin_omits_empty_values(self):
        absent = self.write_json(
            {"architecture": "amd64", "os": "linux",
             "rootfs": {"type": "layers", "diff_ids": self.diff_ids}},
            CONFIG,
        )
        expected = self.verified_pins(absent)
        for runtime in (
            None, {},
            {"Cmd": [], "Env": None, "Entrypoint": [], "Shell": None, "User": "",
             "WorkingDir": None, "StopSignal": "", "Healthcheck": None},
            {"Healthcheck": {"Test": [], "Timeout": 0, "StartPeriod": None}},
        ):
            with self.subTest(runtime=runtime):
                self.assertEqual(self.verified_pins(self.config("amd64", config=runtime)), expected)

    def test_runtime_pin_is_null_without_layers(self):
        self.diff_ids = []
        self.assertEqual(self.verified_pins(self.config("amd64"), layers=[]), (None, None))

    def test_invalid_runtime_config_is_refused(self):
        cases = [
            [], {"Cmd": "run"}, {"Env": ["A=value", 1]}, {"Entrypoint": [None]},
            {"Shell": {}}, {"User": 0}, {"WorkingDir": []}, {"StopSignal": True},
            {"Healthcheck": []}, {"Healthcheck": {"Test": "NONE"}},
            {"Healthcheck": {"Unknown": None}}, {"Healthcheck": {"Timeout": True}},
            {"Healthcheck": {"Interval": -1}}, {"Healthcheck": {"Retries": 0.0}},
            {"Healthcheck": {"StartPeriod": "0"}}, {"Healthcheck": {"StartInterval": 1 << 63}},
        ]
        for runtime in cases:
            with self.subTest(runtime=runtime):
                self.write_release(self.manifest(self.config("amd64", config=runtime)))
                self.expect_refused()

    def test_direct_manifest(self):
        config = self.config("amd64")
        manifest = self.manifest(config)
        self.write_release(manifest, include_platforms=False)
        self.expect_verified(manifest, manifest, config)

    def test_docker_schema_two(self):
        self.layers = [self.layers[1]]
        self.diff_ids = [self.diff_ids[1]]
        self.layers[0]["mediaType"] = "application/vnd.docker.image.rootfs.diff.tar.gzip"
        config = self.config("amd64")
        config["mediaType"] = "application/vnd.docker.container.image.v1+json"
        media = "application/vnd.docker.distribution.manifest.v2+json"
        manifest = self.write_json(
            {"schemaVersion": 2, "mediaType": media, "config": config, "layers": self.layers},
            media,
        )
        self.write_release(manifest)
        self.expect_verified(manifest, manifest, config)

    def test_multiarch_index_with_attestation(self):
        config = self.config("amd64")
        amd64 = self.manifest(config)
        arm64 = self.manifest(self.config("arm64"))
        attestation = self.manifest(self.config("unknown"), layers=[])
        pinned = self.index(
            [
                {
                    **attestation,
                    "platform": {"os": "unknown", "architecture": "unknown"},
                    "annotations": {"vnd.docker.reference.type": "attestation-manifest"},
                },
                {**arm64, "platform": {"os": "linux", "architecture": "arm64"}},
                {**amd64, "platform": {"os": "linux", "architecture": "amd64"}},
            ]
        )
        self.write_release(pinned)
        self.expect_verified(pinned, amd64, config)

    def test_attestation_is_not_an_image(self):
        manifest = self.manifest(self.config("amd64"))
        manifest["platform"] = {"os": "linux", "architecture": "amd64"}
        manifest["annotations"] = {"vnd.docker.reference.type": "attestation-manifest"}
        self.write_release(self.index([manifest]))
        self.expect_refused()

    def test_duplicate_release_field(self):
        self.write_release(self.manifest(self.config("amd64")))
        original = self.release.read_text()
        self.release.write_text('{"tag":"other",' + original[1:])
        self.expect_refused()

    def test_arm64_variant(self):
        config = self.config("arm64")
        manifest = self.manifest(config)
        platform = {"os": "linux", "architecture": "arm64", "variant": "v8"}
        pinned = self.index([{**manifest, "platform": platform}])
        self.write_release(pinned)
        self.expect_verified(pinned, manifest, config, "linux/arm64")
        self.expect_refused()

    def test_release_excludes_platform(self):
        self.write_release(self.manifest(self.config("amd64")))
        release = json.loads(self.release.read_text())
        release["platforms"][IMAGE] = ["linux/arm64"]
        self.release.write_text(json.dumps(release))
        self.expect_refused()

    def test_wrong_repository(self):
        self.write_release(self.manifest(self.config("amd64")))
        release = json.loads(self.release.read_text())
        release["project"] = "other"
        self.release.write_text(json.dumps(release))
        self.expect_refused()

    def test_corrupt_manifest(self):
        manifest = self.manifest(self.config("amd64"))
        self.write_release(manifest)
        with self.blob(manifest).open("ab") as stream:
            stream.write(b" ")
        self.expect_refused()

    def test_corrupt_layer(self):
        self.write_release(self.manifest(self.config("amd64")))
        blob = self.blob(self.layers[0])
        data = bytearray(blob.read_bytes())
        data[-1] ^= 1
        blob.write_bytes(data)
        self.expect_refused()

    def test_corrupt_config(self):
        config = self.config("amd64")
        self.write_release(self.manifest(config))
        blob = self.blob(config)
        blob.write_bytes(blob.read_bytes().replace(b"amd64", b"arm64"))
        self.expect_refused()

    def test_platform_mismatch(self):
        manifest = self.manifest(self.config("arm64"))
        pinned = self.index(
            [{**manifest, "platform": {"os": "linux", "architecture": "amd64"}}]
        )
        self.write_release(pinned)
        self.expect_refused()

    def test_size_mismatch(self):
        wrong_size = {**self.layers[0], "size": self.layers[0]["size"] + 1}
        self.write_release(self.manifest(self.config("amd64"), [wrong_size, self.layers[1]]))
        self.expect_refused()

    def test_duplicate_matching_descriptors(self):
        first = self.manifest(self.config("amd64"))
        second = self.manifest(self.config("amd64"), layers=list(reversed(self.layers)))
        platform = {"os": "linux", "architecture": "amd64"}
        descriptors = [{**first, "platform": platform}, {**second, "platform": platform}]
        self.write_release(self.index(descriptors))
        self.expect_refused()

    def test_invalid_release(self):
        for document in ("invalid JSON", json.dumps({"images": {IMAGE: f"{REPOSITORY}:latest"}})):
            with self.subTest(document=document):
                self.release.write_text(document, encoding="utf-8")
                self.expect_refused()

    def test_missing_blob(self):
        manifest = self.manifest(self.config("amd64"))
        self.write_release(manifest)
        self.blob(self.layers[1]).unlink()
        self.expect_refused()


if __name__ == "__main__":
    unittest.main()
