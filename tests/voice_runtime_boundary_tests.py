"""Private-network lifecycle and actual host alias admission controls.

Run only after source review. No model, GPU or production operation is needed.
Network lifecycle uses controlled command results; real bind tests are explicit.
"""
import ast
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

if sys.platform != "linux":
    print("The voice host boundary requires the Linux runtime")
    raise SystemExit(77)

SOURCE = Path(__file__).resolve().parents[1] / "scripts/naim-runtime-network.py"
spec = importlib.util.spec_from_file_location("runtime_network", SOURCE)
boundary = importlib.util.module_from_spec(spec)
spec.loader.exec_module(boundary)


def network(identifier="a" * 64):
    return {"Name": "naim-synthetic-voice-model-private-mesh-v1", "Id": identifier,
            "Driver": "bridge", "Internal": True, "EnableIPv6": False,
            "Containers": {}, "Labels": {"io.naim.model-boundary-purpose": "voice-model"}}


class RecordFolderTests(unittest.TestCase):
    def test_hostd_looks_for_the_records_where_the_program_keeps_them(self):
        hostd = SOURCE.parents[1] / "hostd"
        header = (hostd / "include/naim/host/app/hostd_compose_runtime_support.h").read_text()
        self.assertIn(f'kRuntimeNetworkRecords = "{boundary.STATE}";', header)
        self.assertNotIn(str(boundary.LEGACY_STATE),
                         (hostd / "src/app/hostd_compose_runtime_support.cpp").read_text())


class RuntimeImageDependencyTests(unittest.TestCase):
    def test_alignment_runtime_packages_are_declared(self):
        root = Path(__file__).resolve().parents[1]
        worker = ast.parse((root / "runtime/voice-maker/alignment.py").read_text())
        imports = set()
        for node in ast.walk(worker):
            if isinstance(node, ast.Import):
                imports.update(alias.name.split(".")[0] for alias in node.names)
            elif isinstance(node, ast.ImportFrom) and node.module:
                imports.add(node.module.split(".")[0])
        server = (root / "runtime/voice-maker/Dockerfile.in").read_text()
        recipe = (root / "runtime/voice-maker-deps/Dockerfile.in").read_text()
        for module, requirement in {
                "ctc_segmentation": "ctc-segmentation==1.7.5",
                "phonemizer": "phonemizer==3.3.0",
                "silero_vad": "silero-vad==6.2.3"}.items():
            with self.subTest(module=module):
                self.assertIn(module, imports)
                self.assertIn(requirement, recipe)
        self.assertIn("onnxruntime==1.30.0", recipe)
        self.assertIn("runtime/voice-maker/alignment.py", server)
        # The server image must build without package or model servers. The
        # published dependency image has the packages and the model.
        for command in ("apt-get", "pip install", "snapshot_download"):
            with self.subTest(command=command):
                self.assertNotIn(command, server)
                self.assertIn(command, recipe)
        for package in ("espeak-ng", "ffmpeg", "python3-dev"):
            self.assertIn(package, recipe)
        # The two images must use the same model folder.
        cache = "/opt/naim/phoneme-alignment"
        self.assertIn(f"NAIM_VOICE_ALIGNMENT_CACHE={cache}", server)
        self.assertIn(f"cache_dir='{cache}'", recipe)


class GuardRestoreTests(unittest.TestCase):
    """A host restart removes the nft tables; Docker keeps the networks and starts their containers."""

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        root = Path(self.directory.name)
        for name, value in (("STATE", root / "state"), ("LEGACY_STATE", root / "legacy")):
            patcher = mock.patch.object(boundary, name, value)
            patcher.start()
            self.addCleanup(patcher.stop)
        boundary.STATE.mkdir()
        self.name = network()["Name"]
        self.table, self.rules = boundary.network_guard(network(), purpose="voice-model")
        boundary.record_path(self.name).write_text(json.dumps(
            {"id": "a" * 64, "name": self.name, "purpose": "voice-model"}))
        boundary.rules_path(self.name).write_text(self.rules)

    def restore(self, tables):
        calls = []
        lock = mock.MagicMock()
        with mock.patch.object(boundary, "admission_lock", return_value=lock), \
                mock.patch.object(boundary, "read_record", side_effect=lambda name: json.loads(
                    boundary.record_path(name).read_text())), \
                mock.patch.object(boundary, "read_rules", side_effect=lambda name, table: (
                    boundary.rules_path(name).read_text() if boundary.rules_path(name).exists() else None)), \
                mock.patch.object(boundary, "has_table", side_effect=lambda table: table in tables), \
                mock.patch.object(boundary, "run", side_effect=lambda args, **kwargs: calls.append((args, kwargs))):
            result = boundary.restore_guards()
        return result, calls

    def test_restart_installs_the_stored_guard_without_docker(self):
        result, calls = self.restore(set())
        self.assertTrue(result)
        self.assertEqual(calls, [([boundary.NFT, "-f", "-"], {"input": self.rules})])

    def test_present_guard_is_kept(self):
        result, calls = self.restore({self.table})
        self.assertTrue(result)
        self.assertEqual(calls, [])

    def test_record_without_stored_rules_waits_for_the_next_apply(self):
        boundary.rules_path(self.name).unlink()
        result, calls = self.restore(set())
        self.assertTrue(result)
        self.assertEqual(calls, [])

    def test_record_under_a_foreign_file_name_is_refused(self):
        boundary.record_path(self.name).rename(boundary.STATE / ("b" * 64 + ".json"))
        result, calls = self.restore(set())
        self.assertFalse(result)
        self.assertEqual(calls, [])

    def test_stored_rules_only_make_the_table_of_their_record(self):
        private = os.stat_result((0o100600, 0, 0, 1, 0, 0, 10, 0, 0, 0))
        for text in ("table inet naim_rt_" + "b" * 64 + " {\n}\n",
                     self.rules + "table inet other {\n}\n"):
            with self.subTest(text=text[:40]):
                boundary.rules_path(self.name).write_text(text)
                with mock.patch.object(boundary.os, "fstat", return_value=private), \
                        self.assertRaises(ValueError):
                    boundary.read_rules(self.name, self.table)
        boundary.rules_path(self.name).write_text(self.rules)
        with mock.patch.object(boundary.os, "fstat", return_value=private):
            self.assertEqual(boundary.read_rules(self.name, self.table), self.rules)

    def test_record_removed_during_the_scan_is_skipped(self):
        calls = []
        with mock.patch.object(boundary, "admission_lock", return_value=mock.MagicMock()), \
                mock.patch.object(boundary, "read_record", return_value=None), \
                mock.patch.object(boundary, "run", side_effect=lambda args, **kwargs: calls.append(args)):
            self.assertTrue(boundary.restore_guards())
        self.assertEqual(calls, [])

    def on_docker_host(self, networks, tables, action):
        """Run the action on a host with these Docker networks and nft tables. It changes the two."""
        def run(args, **kwargs):
            if args[:5] == boundary.DOCKER + ["network", "ls"]:
                selected = args[args.index("--filter") + 1]
                rows = [row for row in networks if not selected.startswith("id=") or row["Id"] == selected[3:]]
                return SimpleNamespace(stdout="\n".join(
                    row["Name" if args[-1] == "{{.Name}}" else "Id"] for row in rows))
            if args[:5] == boundary.DOCKER + ["network", "rm"]:
                networks[:] = [row for row in networks if row["Id"] != args[5]]
            elif args == [boundary.NFT, "-f", "-"]:
                tables[boundary.GUARD_RULES.fullmatch(kwargs["input"])["table"]] = kwargs["input"]
            elif args[:5] == [boundary.NFT, "-j", "list", "table", "inet"]:
                return SimpleNamespace(stdout=json.dumps({"nftables": [args[5]] if args[5] in tables else []}))
            elif args[:4] == [boundary.NFT, "delete", "table", "inet"]:
                del tables[args[4]]
            else:
                self.fail("unexpected command: " + " ".join(args))
            return SimpleNamespace(stdout="")

        def read_record(name):
            path = boundary.record_path(name)
            row = json.loads(path.read_text()) if path.exists() else None
            if row is not None and set(row) != {"id", "name", "purpose"}:
                raise ValueError("runtime guard admission is invalid")
            return row
        with mock.patch.object(boundary, "admission_lock", return_value=mock.MagicMock()), \
                mock.patch.object(boundary, "read_record", side_effect=read_record), \
                mock.patch.object(boundary, "read_rules", side_effect=lambda name, table: (
                    boundary.rules_path(name).read_text() if boundary.rules_path(name).exists() else None)), \
                mock.patch.object(boundary, "inspect_network", side_effect=lambda key: next(
                    row for row in networks if key in (row["Name"], row["Id"]))), \
                mock.patch.object(boundary, "has_table", side_effect=lambda table: table in tables), \
                mock.patch.object(boundary, "run", side_effect=run):
            return action()

    def restore_with_docker(self, networks, tables):
        self.assertTrue(self.on_docker_host(
            networks, tables, lambda: boundary.restore_guards(from_docker=True)))

    def remove(self, networks, tables, name, purpose):
        self.on_docker_host(networks, tables, lambda: boundary.execute(SimpleNamespace(
            network=name, remove=True, ensure=False, network_id=None, purpose=purpose)))

    def test_docker_network_without_stored_rules_gets_its_guard(self):
        boundary.rules_path(self.name).unlink()
        control = dict(network("c" * 64), Name="naim-synthetic-control-mesh-v1",
                       Labels={boundary.PURPOSE_LABEL: "control"})
        tables = {}
        self.restore_with_docker([network(), control], tables)
        self.assertEqual(tables, {self.table: self.rules})
        self.assertEqual(boundary.rules_path(self.name).read_text(), self.rules)
        # A control mesh needs its controller address: the next plane start makes its guard.
        self.assertFalse(boundary.rules_path(control["Name"]).exists())

    def test_network_that_was_made_again_gets_its_own_guard(self):
        networks, tables = [network("b" * 64)], {}
        table, rules = boundary.network_guard(networks[0], purpose="voice-model")
        self.restore_with_docker(networks, tables)
        self.assertEqual(tables, {table: rules})
        self.assertEqual(json.loads(boundary.record_path(self.name).read_text())["id"], "b" * 64)
        self.assertEqual(boundary.rules_path(self.name).read_text(), rules)
        # The next restart of the host needs only the stored files.
        tables.clear()
        self.on_docker_host(networks, tables, boundary.restore_guards)
        self.assertEqual(tables, {table: rules})

    def test_network_that_was_made_again_is_removed(self):
        networks, tables = [network("b" * 64)], {}
        self.restore_with_docker(networks, tables)
        self.remove(networks, tables, self.name, "voice-model")
        self.assertEqual((networks, tables), ([], {}))
        self.assertFalse(boundary.record_path(self.name).exists())

    def test_control_network_that_was_made_again_is_removed(self):
        name = "naim-synthetic-control-mesh-v1"
        boundary.forget_network(self.name)
        boundary.record_path(name).write_text(json.dumps(
            {"id": "a" * 64, "name": name, "purpose": "control"}))
        boundary.rules_path(name).write_text(self.rules)
        networks, tables = [dict(network("b" * 64), Name=name,
                                 Labels={boundary.PURPOSE_LABEL: "control"})], {}
        self.restore_with_docker(networks, tables)
        self.assertEqual(tables, {})
        self.assertFalse(boundary.rules_path(name).exists())
        self.remove(networks, tables, name, "control")
        self.assertEqual(networks, [])

    def test_damaged_record_does_not_leave_the_network_without_its_guard(self):
        record = boundary.record_path(self.name)
        good = json.loads(record.read_text())
        for rules_stay in (False, True):
            for text in ("{", "{}"):
                with self.subTest(text=text, rules_stay=rules_stay):
                    record.write_text(text)
                    boundary.rules_path(self.name).write_text(self.rules)
                    if not rules_stay:
                        boundary.rules_path(self.name).unlink()
                    tables = {}
                    with contextlib.redirect_stderr(io.StringIO()) as messages:
                        self.on_docker_host([network()], tables,
                                            lambda: boundary.restore_guards(from_docker=True))
                    self.assertEqual(tables, {self.table: self.rules})
                    self.assertIn(self.name, messages.getvalue())
                    self.assertEqual(json.loads(record.read_text()), good)
                    self.assertEqual(boundary.rules_path(self.name).read_text(), self.rules)

    def test_plane_start_repairs_a_damaged_record(self):
        record = boundary.record_path(self.name)
        good = json.loads(record.read_text())
        record.write_text("{}")
        boundary.rules_path(self.name).unlink()
        networks = [network(), dict(network("c" * 64), Name="naim-synthetic-mesh")]
        tables = {}
        args = SimpleNamespace(network=self.name, remove=False, ensure=True, network_id=None,
                               purpose="voice-model", plane="synthetic", controller_host=None,
                               controller_port=None)
        with mock.patch.object(boundary, "prepare_model_state"), \
                mock.patch.object(boundary.Path, "is_dir", return_value=True), \
                contextlib.redirect_stderr(io.StringIO()) as messages:
            self.on_docker_host(networks, tables, lambda: boundary.execute(args))
        self.assertEqual(tables, {self.table: self.rules})
        self.assertIn(self.name, messages.getvalue())
        self.assertEqual(json.loads(record.read_text()), good)
        self.assertEqual(boundary.rules_path(self.name).read_text(), self.rules)

    def test_guard_comes_before_the_record(self):
        boundary.rules_path(self.name).unlink()
        tables, seen = {}, []

        def restore():
            with mock.patch.object(boundary, "read_record", side_effect=lambda name: seen.append(dict(tables))):
                boundary.guard_docker_networks({"restored": 0, "failed": 0, "missing_rules": 0})
        self.on_docker_host([network()], tables, restore)
        self.assertEqual(seen, [{self.table: self.rules}])

    def test_stored_rules_of_the_same_network_stay(self):
        boundary.rules_path(self.name).write_text(self.rules + "\n")
        self.restore_with_docker([network()], {self.table: self.rules})
        self.assertEqual(boundary.rules_path(self.name).read_text(), self.rules + "\n")

    def test_boot_restore_does_not_use_docker(self):
        with mock.patch.object(boundary, "guard_docker_networks") as docker, \
                mock.patch.object(boundary, "restore_stored_guards"):
            boundary.restore_guards()
        docker.assert_not_called()

    def test_control_guard_has_the_accepted_shape(self):
        control = dict(network(), Name="naim-synthetic-control-mesh-v1",
                       IPAM={"Config": [{"Subnet": "10.9.0.0/24", "Gateway": "10.9.0.1"}]})
        _, rules = boundary.network_guard(control, "host-gateway", 18080, purpose="control")
        self.assertIsNotNone(boundary.GUARD_RULES.fullmatch(rules))
        self.assertIsNone(boundary.GUARD_RULES.fullmatch(rules.replace("drop", "accept")))

    def test_removal_forgets_the_stored_rules(self):
        boundary.forget_network(self.name)
        self.assertFalse(boundary.record_path(self.name).exists())
        self.assertFalse(boundary.rules_path(self.name).exists())


class LifecycleTests(unittest.TestCase):
    def test_recreated_name_has_distinct_guard(self):
        first, _ = boundary.network_guard(network(), purpose="voice-model")
        second, _ = boundary.network_guard(network("b" * 64), purpose="voice-model")
        self.assertNotEqual(first, second)

    def test_failed_or_raced_delete_retains_guard(self):
        for reason in ("new endpoint attached", "daemon unavailable"):
            with self.subTest(reason=reason), mock.patch.object(boundary, "run") as run, \
                    mock.patch.object(boundary, "remove_deleted_guard") as cleanup:
                run.side_effect = subprocess.CalledProcessError(1, "docker", stderr=reason)
                with self.assertRaises(subprocess.CalledProcessError):
                    boundary.remove_network(network(), "voice-model", "a" * 64)
                cleanup.assert_not_called()
                self.assertEqual(run.call_args.args[0][-1], "a" * 64)

    def test_foreign_identity_cannot_remove_guard(self):
        with mock.patch.object(boundary, "run") as run:
            with self.assertRaises(ValueError):
                boundary.remove_network(network("b" * 64), "voice-model", "a" * 64)
            run.assert_not_called()

    def test_active_network_cannot_be_removed(self):
        active = network()
        active["Containers"] = {"synthetic": {}}
        with mock.patch.object(boundary, "run") as run:
            with self.assertRaises(ValueError):
                boundary.remove_network(active, "voice-model", "a" * 64)
            run.assert_not_called()

    def test_successful_delete_precedes_exact_guard_cleanup(self):
        calls = []
        with tempfile.TemporaryDirectory() as directory, mock.patch.object(boundary, "STATE", Path(directory)), \
                mock.patch.object(boundary, "run", side_effect=lambda args: calls.append(args)), \
                mock.patch.object(boundary, "remove_deleted_guard", side_effect=lambda value: calls.append(value)):
            boundary.remove_network(network(), "voice-model", "a" * 64)
        self.assertEqual(calls, [boundary.DOCKER + ["network", "rm", "a" * 64], "a" * 64])

    def test_crash_recovery_does_not_touch_recreated_network(self):
        args = SimpleNamespace(network=network()["Name"], remove=True, ensure=False,
                               network_id=None, purpose="voice-model")
        previous = {"id": "a" * 64, "name": args.network, "purpose": args.purpose}
        with tempfile.TemporaryDirectory() as directory, mock.patch.object(boundary, "STATE", Path(directory)), \
                mock.patch.object(boundary, "read_record", return_value=previous), \
                mock.patch.object(boundary, "network_exists", return_value=False), \
                mock.patch.object(boundary, "remove_deleted_guard") as cleanup, \
                mock.patch.object(boundary, "inspect_network") as inspect:
            boundary.execute(args)
            cleanup.assert_called_once_with("a" * 64)
            inspect.assert_not_called()

    def remove_without_record(self, networks, tables, network_id=None, delete_error=None,
                              nft_error=None):
        """Remove the model network after a hostd replacement lost its record.

        Return the changes that Docker and nft made. The host keeps its networks and tables.
        self.record is the record that stays after the removal.
        """
        name = network()["Name"]
        networks, tables, changes = list(networks), set(tables), []

        def run(args, **_):
            if args[:3] == boundary.DOCKER and args[3:5] == ["network", "ls"]:
                flag = args[args.index("--filter") + 1]
                if flag.startswith("id="):
                    found = [row["Id"] for row in networks if row["Id"].startswith(flag[3:])]
                else:
                    self.assertEqual(flag, "name=^" + name + "$")
                    found = [row["Id"][:12] for row in networks if row["Name"] == name]
                return SimpleNamespace(stdout="".join(value + "\n" for value in found))
            if args[:3] == boundary.DOCKER and args[3:5] == ["network", "inspect"]:
                found = [row for row in networks if row["Id"].startswith(args[5])]
                if len(found) != 1:
                    raise subprocess.CalledProcessError(1, args)
                return SimpleNamespace(stdout=json.dumps(found))
            if args[:3] == boundary.DOCKER and args[3:5] == ["network", "rm"]:
                if delete_error:
                    raise delete_error
                changes.append(("network", args[5]))
                networks[:] = [row for row in networks if row["Id"] != args[5]]
                return SimpleNamespace(stdout="")
            if args == [boundary.NFT, "--json", "list", "tables"]:
                if nft_error:
                    raise nft_error
                rows = [{"table": {"family": "inet", "name": table}} for table in sorted(tables)]
                return SimpleNamespace(stdout=json.dumps({"nftables": rows}))
            if args[:4] == [boundary.NFT, "delete", "table", "inet"]:
                changes.append(("guard", args[4]))
                tables.remove(args[4])
                return SimpleNamespace(stdout="")
            self.fail("unexpected command: " + " ".join(args))

        args = SimpleNamespace(network=name, remove=True, ensure=False, network_id=network_id,
                               purpose="voice-model")
        with tempfile.TemporaryDirectory() as directory, \
                mock.patch.object(boundary, "STATE", Path(directory)), \
                mock.patch.object(boundary, "run", side_effect=run):
            try:
                boundary.execute(args)
            finally:
                self.changes = changes
                path = boundary.record_path(name)
                self.record = json.loads(path.read_text()) if path.exists() else None
        return changes

    def assert_refused(self, error, *args, **kwargs):
        with self.assertRaises(error):
            self.remove_without_record(*args, **kwargs)
        self.assertEqual(self.changes, [])

    def test_replaced_hostd_removes_the_network_that_its_guard_proves(self):
        guard = "naim_rt_" + "a" * 64
        self.assertEqual(self.remove_without_record([network()], {guard, "naim_rt_" + "b" * 64}),
                         [("network", "a" * 64), ("guard", guard)])
        self.assertIsNone(self.record)

    def test_absent_network_without_a_record_is_a_no_op(self):
        self.assertEqual(self.remove_without_record([], {"naim_rt_" + "a" * 64}), [])

    def test_network_without_a_record_needs_the_guard_of_its_exact_id(self):
        # A host restart removes the guards, but Docker keeps its networks.
        for tables in (set(), {"naim_rt_" + "b" * 64}, {"naim_rt_" + "a" * 12}):
            with self.subTest(tables=tables):
                self.assert_refused(ValueError, [network()], tables)
                self.assertIsNone(self.record)

    def test_network_without_a_record_needs_a_successful_guard_check(self):
        self.assert_refused(subprocess.CalledProcessError, [network()], {"naim_rt_" + "a" * 64},
                            nft_error=subprocess.CalledProcessError(1, "nft"))
        self.assertIsNone(self.record)

    def test_network_without_a_record_needs_its_purpose_label(self):
        guard = {"naim_rt_" + "a" * 64}
        for labels in (None, {}, {"io.naim.model-boundary-purpose": "inference-model"}):
            with self.subTest(labels=labels):
                row = network()
                row["Labels"] = labels
                self.assert_refused(ValueError, [row], guard)
                self.assertIsNone(self.record)

    def test_network_without_a_record_needs_its_exact_name(self):
        # The network can be replaced between the list and the inspection.
        other = network()
        other["Name"] = "naim-other-voice-model-private-mesh-v1"
        args = SimpleNamespace(network=network()["Name"], purpose="voice-model")
        with mock.patch.object(boundary, "inspect_network", return_value=other), \
                mock.patch.object(boundary, "has_table", return_value=True), \
                mock.patch.object(boundary, "store_record") as store:
            with self.assertRaises(ValueError):
                boundary.recover_record("a" * 12, args)
            store.assert_not_called()

    def test_network_without_a_record_must_be_private(self):
        guard = {"naim_rt_" + "a" * 64}
        for field, value in (("Internal", False), ("EnableIPv6", True), ("Driver", "overlay")):
            with self.subTest(field=field):
                row = network()
                row[field] = value
                self.assert_refused(ValueError, [row], guard)

    def test_network_without_a_record_keeps_the_removal_checks(self):
        guard = {"naim_rt_" + "a" * 64}
        active = network()
        active["Containers"] = {"synthetic": {}}
        self.assert_refused(ValueError, [active], guard)
        self.assert_refused(ValueError, [network()], guard, network_id="b" * 64)
        self.assert_refused(subprocess.CalledProcessError, [network()], guard,
                            delete_error=subprocess.CalledProcessError(1, "docker"))
        # If hostd stops here, the next removal can finish with this record.
        self.assertEqual(self.record, {"id": "a" * 64, "name": network()["Name"],
                                       "purpose": "voice-model"})
        # Docker permits two networks with one name, so the name does not select one network.
        self.assert_refused((ValueError, subprocess.CalledProcessError),
                            [network(), network("b" * 64)], guard | {"naim_rt_" + "b" * 64})

    def test_invalid_record_does_not_use_the_guard_as_proof(self):
        with mock.patch.object(boundary, "read_record", side_effect=ValueError("not private")):
            self.assert_refused(ValueError, [network()], {"naim_rt_" + "a" * 64})

    def test_surviving_network_prevents_nft_delete(self):
        with mock.patch.object(boundary, "network_exists", return_value=True), \
                mock.patch.object(boundary, "run") as run:
            with self.assertRaises(ValueError):
                boundary.remove_deleted_guard("a" * 64)
            run.assert_not_called()

    def test_control_exception_does_not_enter_model_guard(self):
        _, rules = boundary.network_guard(network(), "127.0.0.1", 18080, "voice-model")
        self.assertNotIn("dport", rules)
        self.assertIn("ct direction reply", rules)


class MountMappingTests(unittest.TestCase):
    def test_bind_alias_maps_to_original_host_tree(self):
        mounts = [{"target": "/", "fsroot": "/", "maj:min": "8:1"},
                  {"target": "/run", "fsroot": "/", "maj:min": "0:41"},
                  {"target": "/data/innocent", "fsroot": "/secrets", "maj:min": "0:41"}]
        self.assertEqual(boundary.physical_path(Path("/data/innocent/key"), mounts),
                         boundary.physical_path(Path("/run/secrets/key"), mounts))

    def test_ambiguous_mount_mapping_fails_closed(self):
        mounts = [{"target": "/safe", "fsroot": "/model", "maj:min": "8:1"},
                  {"target": "/safe", "fsroot": "/run", "maj:min": "8:1"}]
        with self.assertRaises(ValueError):
            boundary.physical_path(Path("/safe/child"), mounts)

    @unittest.skipUnless(getattr(os, "geteuid", lambda: -1)() == 0 and os.name == "posix",
                         "Linux root filesystem fixture required")
    def test_real_sources_and_symlink_alias(self):
        directory = Path(tempfile.mkdtemp(prefix="naim-voice-boundary-", dir="/var/lib"))
        try:
            model = directory / "model"
            model.mkdir()
            alias = directory / "alias"
            alias.symlink_to("/proc", target_is_directory=True)
            mounts = json.loads(boundary.run([boundary.FINDMNT, "--json", "--list", "--output",
                                             "TARGET,FSROOT,MAJ:MIN"]).stdout)["filesystems"]
            boundary.admit_mount(str(model), "model", "synthetic", mounts)
            with self.assertRaises((ValueError, OSError)):
                boundary.admit_mount(str(alias), "model", "synthetic", mounts)
            with self.assertRaises(ValueError):
                boundary.admit_mount("/proc/1/root", "model", "synthetic", mounts)
        finally:
            shutil.rmtree(directory)

    @unittest.skipUnless(getattr(os, "geteuid", lambda: -1)() == 0,
                         "Linux root filesystem fixture required")
    def test_regular_model_file_and_fifo_admission(self):
        with tempfile.TemporaryDirectory(prefix="naim-voice-file-", dir="/var/lib") as directory:
            root = Path(directory)
            model = root / "model.gguf"
            model.write_bytes(b"synthetic-model")
            fifo = root / "fifo"
            os.mkfifo(fifo)
            mounts = json.loads(boundary.run([boundary.FINDMNT, "--json", "--list", "--output",
                                             "TARGET,FSROOT,MAJ:MIN"]).stdout)["filesystems"]
            boundary.admit_mount(str(model), "model", "synthetic", mounts, 10004)
            with self.assertRaises(ValueError):
                boundary.admit_mount(str(fifo), "model", "synthetic", mounts, 10004)

    @unittest.skipUnless(getattr(os, "geteuid", lambda: -1)() == 0,
                         "Linux root filesystem fixture required")
    def test_private_cache_preserves_data_and_rejects_external_hardlink(self):
        with tempfile.TemporaryDirectory(prefix="naim-voice-cache-", dir="/var/lib") as directory:
            root = Path(directory)
            cache = root / "private"
            cache.mkdir()
            secret = root / "synthetic-unrelated-key"
            secret.write_bytes(b"synthetic-private-canary")
            alias = cache / "alias"
            os.link(secret, alias)
            with self.assertRaisesRegex(ValueError, "hardlink"):
                boundary.prepare_private_data_mount(str(cache), 10004)
            self.assertEqual(secret.stat().st_uid, 0)
            alias.unlink()
            (cache / "nested").mkdir()
            payload = cache / "nested/state.json"
            payload.write_bytes(b'{"synthetic":true}')
            (cache / "outside").symlink_to(secret)
            boundary.prepare_private_data_mount(str(cache), 10004)
            self.assertEqual(payload.read_bytes(), b'{"synthetic":true}')
            self.assertEqual(payload.stat().st_uid, 10004)
            self.assertEqual(cache.stat().st_uid, 10004)
            self.assertEqual(secret.stat().st_uid, 0)
            self.assertEqual((cache / "outside").lstat().st_uid, 0)
            boundary.prepare_private_data_mount(str(cache), 10004)
            self.assertEqual(payload.read_bytes(), b'{"synthetic":true}')

    @unittest.skipUnless(getattr(os, "geteuid", lambda: -1)() == 0,
                         "Linux root filesystem fixture required")
    def test_root_group_artifacts_and_foreign_group_admission(self):
        with tempfile.TemporaryDirectory(prefix="naim-artifacts-", dir="/var/lib") as directory:
            path = Path(directory) / "model"
            path.mkdir(mode=0o775)
            path.chmod(0o775)
            artifact = path / "model.gguf"
            artifact.write_bytes(b"synthetic")
            artifact.chmod(0o664)
            mounts = json.loads(boundary.run([boundary.FINDMNT, "--json", "--list", "--output",
                                             "TARGET,FSROOT,MAJ:MIN"]).stdout)["filesystems"]
            for source in (path, artifact):
                boundary.admit_mount(str(source), "model", "synthetic", mounts, 10004)
            os.chown(artifact, 0, 1000)
            with self.assertRaises(ValueError):
                boundary.admit_mount(str(artifact), "model", "synthetic", mounts, 10004)
            os.chown(artifact, 1000, 0)
            with self.assertRaises(ValueError):
                boundary.admit_mount(str(artifact), "model", "synthetic", mounts, 10004)

    @unittest.skipUnless(getattr(os, "geteuid", lambda: -1)() == 0,
                         "Linux root filesystem fixture required")
    def test_trusted_seed_ignores_shared_state_and_planted_registry(self):
        with tempfile.TemporaryDirectory(prefix="naim-control-seed-", dir="/var/lib") as directory:
            root = Path(directory)
            shared = root / "legacy-shared"
            shared.mkdir()
            (shared / "desired-state.v2.json").write_text('{"secret":"synthetic-private-canary"}')
            os.chown(shared, 1000, 1000)
            control = root / "operator-control"
            target = control / "synthetic"
            active = {"version": 1, "plane_name": "synthetic", "model_id": "admitted-model",
                      "source_model_id": "admitted-model", "runtime_model_path": "/models/admitted.gguf",
                      "llama_args": ["--reasoning", "off"]}
            config = {"plane": {"name": "synthetic"}, "control": {"controller_url": "http://127.0.0.1:1"}}
            row = {"target_root": str(target), "active_model_json": json.dumps(active),
                   "runtime_configs": {"infer-a": json.dumps(config)}}
            admitted = [{"component": "model", "path": str(target), "read_only": False}]
            with mock.patch.object(boundary, "CONTROL_ROOT", control):
                boundary.seed_model_control(row, "synthetic", admitted)
                boundary.prepare_private_data_mount(str(target), 10004)
                self.assertEqual(json.loads((target / "active-model.json").read_text()), active)
                self.assertEqual(json.loads((target / "infer/infer-a/infer-runtime.json").read_text()), config)
                self.assertEqual(shared.stat().st_uid, 1000)
                self.assertNotIn("synthetic-private-canary", "".join(p.read_text() for p in target.rglob("*.json")))
                registry = target / "model-cache-registry.json"
                registry.write_text('{"entries":[{"local_model_path":"https://unrelated.invalid/private"}]}')
                before = (target / "active-model.json").stat().st_mtime_ns
                boundary.seed_model_control(row, "synthetic", admitted)
                self.assertEqual((target / "active-model.json").stat().st_mtime_ns, before)
                self.assertEqual(json.loads(registry.read_text())["entries"], [])
                with mock.patch.object(boundary.os, "fwalk", side_effect=AssertionError("repeated tree walk")):
                    boundary.prepare_private_data_mount(str(target), 10004)
                with self.assertRaisesRegex(ValueError, "exact planned private mount"):
                    boundary.seed_model_control(row, "synthetic", [])
                with self.assertRaisesRegex(ValueError, "invalid trusted"):
                    boundary.seed_model_control({**row, "shared_root": str(shared)}, "synthetic", admitted)
                forged = {**active, "controller_token": "synthetic-private-canary"}
                with self.assertRaisesRegex(ValueError, "metadata is invalid"):
                    boundary.seed_model_control({**row, "active_model_json": json.dumps(forged)}, "synthetic", admitted)

    @unittest.skipUnless(getattr(os, "geteuid", lambda: -1)() == 0,
                         "Linux root filesystem fixture required")
    def test_fixed_private_data_root_creation_and_idempotence(self):
        with tempfile.TemporaryDirectory(prefix="naim-role-data-", dir="/var/lib") as directory:
            data_root = Path(directory) / "operator-data"
            path = data_root / "synthetic/infer-a"
            with mock.patch.object(boundary, "DATA_ROOT", data_root):
                boundary.prepare_model_data_root(path, "synthetic")
                boundary.prepare_private_data_mount(str(path), 10004)
                self.assertEqual((path.stat().st_uid, path.stat().st_gid), (10004, 10004))
                state = path / "jit-state"
                state.write_bytes(b"synthetic-state")
                os.chown(state, 10004, 10004)
                boundary.prepare_model_data_root(path, "synthetic")
                with mock.patch.object(boundary.os, "fwalk", side_effect=AssertionError("repeated tree walk")):
                    boundary.prepare_private_data_mount(str(path), 10004)
                self.assertEqual(state.read_bytes(), b"synthetic-state")
                with self.assertRaises(ValueError):
                    boundary.prepare_model_data_root(data_root / "foreign/infer-a", "synthetic")

    @unittest.skipUnless(os.environ.get("NAIM_BOUNDARY_PRIVATE_MOUNT_NS") == "1",
                         "explicit isolated Linux mount namespace fixture required")
    def test_real_bind_alias(self):
        self.assertEqual(os.geteuid(), 0)
        self.assertNotEqual(os.readlink("/proc/self/ns/mnt"), os.readlink("/proc/1/ns/mnt"))
        directory = Path(tempfile.mkdtemp(prefix="naim-voice-bind-", dir="/var/lib"))
        try:
            boundary.run(["/usr/bin/mount", "--bind", "/run", str(directory)])
            try:
                mounts = json.loads(boundary.run([boundary.FINDMNT, "--json", "--list", "--output",
                                                 "TARGET,FSROOT,MAJ:MIN"]).stdout)["filesystems"]
                with self.assertRaises(ValueError):
                    boundary.admit_mount(str(directory), "model", "synthetic", mounts)
            finally:
                boundary.run(["/usr/bin/umount", str(directory)])
        finally:
            shutil.rmtree(directory)

    @unittest.skipUnless(os.environ.get("NAIM_BOUNDARY_PRIVATE_MOUNT_NS") == "1",
                         "explicit isolated Linux mount namespace fixture required")
    def test_real_nested_bind_alias(self):
        self.assertEqual(os.geteuid(), 0)
        self.assertNotEqual(os.readlink("/proc/self/ns/mnt"), os.readlink("/proc/1/ns/mnt"))
        directory = Path(tempfile.mkdtemp(prefix="naim-voice-nested-", dir="/var/lib"))
        model = directory / "model"
        model.mkdir()
        nested = model / "nested"
        nested.mkdir()
        try:
            mounts = json.loads(boundary.run([boundary.FINDMNT, "--json", "--list", "--output",
                                             "TARGET,FSROOT,MAJ:MIN"]).stdout)["filesystems"]
            boundary.admit_mount(str(model), "model", "synthetic", mounts)
            boundary.run(["/usr/bin/mount", "--bind", "/run", str(nested)])
            try:
                mounts = json.loads(boundary.run([boundary.FINDMNT, "--json", "--list", "--output",
                                                 "TARGET,FSROOT,MAJ:MIN"]).stdout)["filesystems"]
                with self.assertRaisesRegex(ValueError, "protected nested mount"):
                    boundary.admit_mount(str(model), "model", "synthetic", mounts)
            finally:
                boundary.run(["/usr/bin/umount", str(nested)])
        finally:
            shutil.rmtree(directory)


if __name__ == "__main__":
    unittest.main()
