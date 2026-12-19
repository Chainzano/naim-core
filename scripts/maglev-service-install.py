#!/usr/bin/env python3
"""Install, verify, repair, upgrade, or roll back the Maglev service plane."""

from __future__ import annotations

import argparse
import contextlib
import fcntl
import json
import os
import pathlib
import shutil
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any


ROOT = pathlib.Path(__file__).resolve().parents[1]
DEFAULT_STATE_ROOT = pathlib.Path("/var/lib/naim-maglev-installer")
DEFAULT_STORAGE_ROOT = pathlib.Path("/var/lib/naim/storage")
DEFAULT_CONTROLLER_URL = "http://127.0.0.1:18080"
DEFAULT_MODEL_REVISION = ""
DEFAULT_WHISPER_REVISION = "5359861c739e955e79d9a303bcbc70fb988958b1"
DEFAULT_VOICE_MAKER_REVISION = "fd4b254389122332181a7c3db7f27e918eec64e3"
PLANE = "maglev-service"


class InstallError(RuntimeError):
    pass


def atomic_json(path: pathlib.Path, value: Any, mode: int = 0o600) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f".{path.name}.tmp-{os.getpid()}")
    temporary.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")
    os.chmod(temporary, mode)
    temporary.replace(path)


def load_json(path: pathlib.Path, fallback: Any = None) -> Any:
    if not path.exists():
        return fallback
    return json.loads(path.read_text(encoding="utf-8"))


def loopback_url(url: str) -> bool:
    host = urllib.parse.urlparse(url).hostname
    return host in {"127.0.0.1", "localhost", "::1"}


class Controller:
    def __init__(self, base_url: str, token: str = "") -> None:
        self.base_url = base_url.rstrip("/")
        self.token = token.strip()
        parsed = urllib.parse.urlparse(self.base_url)
        if parsed.scheme not in {"http", "https"} or not parsed.hostname:
            raise InstallError("controller URL must use HTTP or HTTPS and contain a host")
        if parsed.username or parsed.password:
            raise InstallError("controller URL must not contain user information")
        if not loopback_url(self.base_url) and parsed.scheme != "https":
            raise InstallError("a remote controller must use HTTPS")

    def request(self, method: str, path: str, body: Any = None, timeout: int = 90) -> Any:
        data = None if body is None else json.dumps(body).encode("utf-8")
        headers = {"Accept": "application/json"}
        if data is not None:
            headers["Content-Type"] = "application/json"
        if self.token:
            headers["Authorization"] = f"Bearer {self.token}"
            headers["X-Naim-Session-Token"] = self.token
        request = urllib.request.Request(
            self.base_url + path,
            data=data,
            headers=headers,
            method=method,
        )
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                payload = response.read()
                return json.loads(payload) if payload else {}
        except urllib.error.HTTPError as error:
            detail = error.read().decode("utf-8", errors="replace")
            raise InstallError(f"controller {method} {path} failed: HTTP {error.code}: {detail}") from error
        except OSError as error:
            raise InstallError(f"controller {method} {path} failed: {error}") from error

    def healthy(self) -> bool:
        try:
            self.request("GET", "/health", timeout=5)
            return True
        except InstallError:
            return False


def load_profile_module():
    import importlib.util

    path = ROOT / "scripts" / "maglev-service-profile.py"
    spec = importlib.util.spec_from_file_location("maglev_service_profile", path)
    if not spec or not spec.loader:
        raise InstallError("cannot load Maglev service profile generator")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def token_from_file(path: pathlib.Path | None) -> str:
    if path is None:
        return ""
    if not path.is_file():
        raise InstallError(f"controller token file does not exist: {path}")
    text = path.read_text(encoding="utf-8").strip()
    try:
        value = json.loads(text)
        if isinstance(value, dict):
            return str(value.get("token") or "").strip()
    except json.JSONDecodeError:
        pass
    return text


def controller_token_path(args: argparse.Namespace) -> pathlib.Path | None:
    if args.controller_token_file is not None:
        return args.controller_token_file
    local_account = args.state_root / "controller-account.json"
    if loopback_url(args.controller_url) and local_account.is_file():
        return local_account
    return None


def command(args: list[str], *, check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(args, check=check, text=True, capture_output=False)


def require_tools(source_install: bool, local_inventory: bool) -> None:
    required = ["python3"]
    if local_inventory:
        required.append("nvidia-smi")
    if source_install:
        required.extend(["cmake", "curl", "git", "jq"])
    missing = [name for name in required if shutil.which(name) is None]
    if missing:
        raise InstallError("required tools are missing: " + ", ".join(missing))


def render_profile(
    args: argparse.Namespace,
    output: pathlib.Path | None = None,
) -> dict[str, Any]:
    module = load_profile_module()
    template = load_json(ROOT / "config" / "v2-maglev-service-gpu01" / "desired-state.v2.json")
    inventory = (
        load_json(args.inventory_json)
        if args.inventory_json
        else module.collect_local_inventory(args.node, args.storage_root)
    )
    if args.inventory_json and not args.dry_run:
        inventory_node = str(inventory.get("node_name") or "").strip()
        inventory_storage = pathlib.Path(
            str(inventory.get("storage_root") or "")
        ).resolve()
        if inventory_node != args.node:
            raise InstallError(
                f"inventory node_name must match --node during installation: {inventory_node} != {args.node}"
            )
        if inventory_storage != args.storage_root:
            raise InstallError(
                "inventory storage_root must match --storage-root during installation"
            )
    state = module.render_profile(
        template,
        inventory,
        voice_enabled=not args.without_voice,
        model_library_node=args.model_library_node,
        model_library_root=args.model_library_root,
        preferred_gpu_devices=tuple(args.gpu_device),
    )
    if output is not None:
        atomic_json(output, state, 0o640)
        atomic_json(
            output.with_suffix(output.suffix + ".install.json"),
            {
                "schema": "naim.maglev-service.install.v1",
                "model_repo": module.MODEL_REPO,
                "model_revision": args.model_revision,
                "whisper_revision": args.whisper_revision,
                "voice_maker_revision": args.voice_maker_revision,
                "voice_enabled": not args.without_voice,
                "node": args.node,
                "model_library_node": args.model_library_node or args.node,
                "model_library_root": str(args.model_library_root or args.storage_root),
                "gpu_devices": args.gpu_device,
            },
            0o640,
        )
    return state


def issue_local_deployer_token(state_root: pathlib.Path) -> pathlib.Path:
    build_dir = pathlib.Path(
        subprocess.check_output(
            [str(ROOT / "scripts" / "print-build-dir.sh")], text=True
        ).strip()
    )
    candidates = [
        build_dir / "naim-controller",
        pathlib.Path("/usr/local/bin/naim-controller"),
        pathlib.Path("/usr/bin/naim-controller"),
    ]
    controller_bin = next((candidate for candidate in candidates if candidate.is_file()), None)
    if controller_bin is None:
        raise InstallError("controller CLI is missing; install the local NAIM controller package")
    db = pathlib.Path("/var/lib/naim-node/controller.sqlite")
    def issue(
        name: str,
        scopes: str,
        destination: pathlib.Path,
        plane: str = "",
    ) -> pathlib.Path:
        # The CLI writes the key secret only to an owner-only file.
        secret_file = destination.with_name(destination.name + ".secret")
        secret_file.unlink(missing_ok=True)
        issue_args = [
            str(controller_bin),
            "access-key",
            "issue",
            "--name",
            name,
            "--scopes",
            scopes,
            "--secret-file",
            str(secret_file),
            "--ensure",
            "--db",
            str(db),
        ]
        if plane:
            issue_args.extend(["--plane", plane])
        try:
            result = subprocess.run(
                issue_args,
                check=True,
                capture_output=True,
                text=True,
            )
            account = json.loads(result.stdout)
            account.pop("secret_file", None)
            account["token"] = secret_file.read_text(encoding="utf-8").strip()
        finally:
            secret_file.unlink(missing_ok=True)
        atomic_json(destination, account)
        return destination

    deployer = issue(
        "maglev-local-deployer",
        "controller:read,model-library:write,planes:write,skills:write",
        state_root / "controller-account.json",
    )
    issue(
        "maglev-owner-runtime",
        "knowledge:write,plane:access",
        state_root / "runtime-account.json",
        PLANE,
    )
    return deployer


def install_local_stack(args: argparse.Namespace) -> pathlib.Path:
    install_args = [
        str(ROOT / "scripts" / "install-single-node.sh"),
        "--build-type",
        "Release",
        "--node",
        args.node,
        "--listen-port",
        str(urllib.parse.urlparse(args.controller_url).port or 18080),
        "--with-web-ui",
    ]
    command(install_args)
    return issue_local_deployer_token(args.state_root)


def should_refresh_local_stack(args: argparse.Namespace, controller_healthy: bool) -> bool:
    return (
        args.distribution == "source"
        and loopback_url(args.controller_url)
        and (not controller_healthy or args.operation in {"upgrade", "repair"})
    )


def wait_for_model_job(
    controller: Controller,
    job_id: str,
    timeout: int,
    label: str,
) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        jobs = controller.request("GET", "/api/v1/model-library/jobs")
        job = next((item for item in jobs.get("jobs", []) if item.get("id") == job_id), None)
        if job and job.get("status") == "completed":
            return
        if job and job.get("status") in {"failed", "cancelled", "stopped"}:
            raise InstallError(
                f"{label} download ended with status={job.get('status')}: {job.get('message', '')}"
            )
        time.sleep(5)
    raise InstallError(f"{label} download did not complete in {timeout} seconds")


def enqueue_model(
    controller: Controller,
    request: dict[str, Any],
    timeout: int,
    label: str,
) -> None:
    accepted = controller.request(
        "POST",
        "/api/v1/model-library/download",
        request,
        timeout=180,
    )
    job_id = str(accepted.get("job", {}).get("id") or "")
    if not job_id:
        raise InstallError(f"{label} download did not return a job id")
    wait_for_model_job(controller, job_id, timeout, label)


def model_library_node_is_writable(payload: dict[str, Any], node_name: str) -> bool:
    for node in payload.get("nodes", []):
        if str(node.get("node_name") or "").strip() != node_name:
            continue
        return bool(node.get("storage_role_enabled")) or str(
            node.get("derived_role") or ""
        ).strip() in {"storage", "compute"}
    return False


def wait_for_model_library_node(
    controller: Controller,
    node_name: str,
    timeout: int,
) -> dict[str, Any]:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        payload = controller.request("GET", "/api/v1/model-library")
        if model_library_node_is_writable(payload, node_name):
            return payload
        time.sleep(2)
    raise InstallError(
        f"model library node did not become storage-capable within {timeout} seconds: {node_name}"
    )


def resolve_model_library(
    controller: Controller,
    args: argparse.Namespace,
    payload: dict[str, Any] | None = None,
) -> dict[str, Any]:
    payload = payload if payload is not None else controller.request("GET", "/api/v1/model-library")
    node_name = (args.model_library_node or args.node).strip()
    if not node_name:
        raise InstallError("model library node must not be empty")
    root = args.model_library_root
    if root is None:
        node = next(
            (
                item
                for item in payload.get("nodes", [])
                if str(item.get("node_name") or "").strip() == node_name
            ),
            None,
        )
        if node is None:
            if node_name != args.node:
                raise InstallError(f"model library node is not registered: {node_name}")
            root = args.storage_root
        else:
            value = str(node.get("storage_root") or "").strip()
            if not value:
                raise InstallError(f"model library node does not advertise storage_root: {node_name}")
            root = pathlib.Path(value)
    if not root.is_absolute() or root == pathlib.Path("/"):
        raise InstallError("model library root must be an absolute path other than /")
    args.model_library_node = node_name
    args.model_library_root = root
    return payload


def model_library_contains(
    payload: dict[str, Any],
    node_name: str,
    path: pathlib.Path,
) -> bool:
    expected = str(path)
    for item in payload.get("items", []):
        if str(item.get("node_name") or "").strip() != node_name:
            continue
        paths = [str(item.get("path") or "").strip()]
        paths.extend(str(value).strip() for value in item.get("paths", []))
        if expected in paths:
            return True
    return False


def ensure_models(
    controller: Controller,
    args: argparse.Namespace,
    library: dict[str, Any] | None = None,
) -> None:
    module = load_profile_module()
    library = library if library is not None else resolve_model_library(controller, args)
    node_name = args.model_library_node or args.node
    root = args.model_library_root or args.storage_root
    model_root = root / "model-directory" / pathlib.Path(module.MODEL_REPO)
    template = load_json(ROOT / "config" / "v2-maglev-service-gpu01" / "desired-state.v2.json")
    model_source = template["model"]["source"]
    if model_source["type"] == "local":
        local_path = pathlib.Path(model_source["path"])
        if not local_path.is_dir() or not any(local_path.glob("*.gguf")):
            raise InstallError(f"local Flash Next GGUF model is missing: {local_path}")
    elif not model_library_contains(library, node_name, model_root):
        if not args.model_revision:
            raise InstallError("a model revision is required for a Hugging Face download")
        enqueue_model(
            controller,
            {
                "model_id": module.MODEL_REPO,
                "source_type": "huggingface_repo",
                "source_repo": module.MODEL_REPO,
                "source_revision": args.model_revision,
                "target_node_name": node_name,
                "target_subdir": f"model-directory/{module.MODEL_REPO}",
                "format": "model-directory",
            },
            args.model_timeout,
            module.MODEL_DIRECTORY,
        )
    if args.without_voice:
        return

    whisper_root = root / "whisper.cpp" / "ggerganov" / "large-v3-turbo-q5_0"
    whisper_file = whisper_root / "ggml-large-v3-turbo-q5_0.bin"
    if not model_library_contains(library, node_name, whisper_file):
        enqueue_model(
            controller,
            {
                "model_id": "ggerganov/whisper.cpp-large-v3-turbo-q5_0",
                "source_url": (
                    "https://huggingface.co/ggerganov/whisper.cpp/resolve/"
                    f"{args.whisper_revision}/ggml-large-v3-turbo-q5_0.bin"
                ),
                "target_node_name": node_name,
                "target_subdir": "whisper.cpp/ggerganov/large-v3-turbo-q5_0",
                "target_filename": "ggml-large-v3-turbo-q5_0.bin",
                "format": "whisper.cpp",
            },
            args.model_timeout,
            "Whisper",
        )

    voice_root = root / "tts" / "Qwen" / "Qwen3-TTS-12Hz-1.7B-Base"
    if not model_library_contains(library, node_name, voice_root / "config.json"):
        enqueue_model(
            controller,
            {
                "model_id": "Qwen/Qwen3-TTS-12Hz-1.7B-Base",
                "source_type": "huggingface_repo",
                "source_repo": "Qwen/Qwen3-TTS-12Hz-1.7B-Base",
                "source_revision": args.voice_maker_revision,
                "target_node_name": node_name,
                "target_subdir": "tts/Qwen/Qwen3-TTS-12Hz-1.7B-Base",
                "format": "tts/qwen3-tts",
            },
            args.model_timeout,
            "Qwen3-TTS",
        )


def plane_is_converged(payload: dict[str, Any]) -> bool:
    for plane in payload.get("planes", []):
        if plane.get("name") != PLANE:
            continue
        return (
            plane.get("state") == "running"
            and plane.get("staged_update") is False
            and plane.get("generation") == plane.get("applied_generation")
        )
    return False


def interaction_is_ready_for_state(
    payload: dict[str, Any], state: dict[str, Any]
) -> bool:
    model = state.get("model", {})
    expected_model = model.get("served_model_name")
    expected_path = model.get("materialization", {}).get("local_path")
    runtime = payload.get("runtime_status", {})
    if not isinstance(expected_model, str) or not expected_model:
        return False
    if not isinstance(runtime, dict):
        return False
    return (
        payload.get("ready") is True
        and payload.get("active_model_id") == expected_model
        and runtime.get("active_model_id") == expected_model
        and runtime.get("inference_ready") is True
        and runtime.get("gateway_ready") is True
        and (
            expected_path is None
            or runtime.get("cached_local_model_path") == expected_path
        )
    )


def apply_and_wait(
    controller: Controller,
    state: dict[str, Any],
    timeout: int,
    runtime_controller: Controller | None = None,
) -> None:
    controller.request(
        "POST",
        "/api/v1/planes",
        {"desired_state_v2": state, "artifacts_root": "/var/lib/naim-node/artifacts"},
    )
    controller.request("POST", f"/api/v1/planes/{PLANE}/start")
    deadline = time.monotonic() + timeout
    last: Any = None
    while time.monotonic() < deadline:
        try:
            plane_status = controller.request("GET", f"/api/v1/planes/{PLANE}")
            converged = plane_is_converged(plane_status)
            if runtime_controller is not None:
                runtime_status = runtime_controller.request(
                    "GET", f"/api/v1/planes/{PLANE}/interaction/status"
                )
                ready = converged and interaction_is_ready_for_state(runtime_status, state)
                last = {"plane": plane_status, "runtime": runtime_status}
            else:
                last = plane_status
                ready = converged
            if ready:
                return
        except InstallError as error:
            last = str(error)
        time.sleep(3)
    raise InstallError(f"{PLANE} did not become ready in {timeout} seconds; last={last}")


@contextlib.contextmanager
def installer_lock(state_root: pathlib.Path):
    state_root.mkdir(parents=True, exist_ok=True)
    os.chmod(state_root, 0o700)
    with (state_root / "installer.lock").open("w", encoding="utf-8") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise InstallError("another Maglev service installer is running") from error
        yield


def install(args: argparse.Namespace) -> None:
    if args.distribution == "auto" and not args.dry_run:
        probe = Controller(args.controller_url, token_from_file(controller_token_path(args)))
        args.distribution = "release" if probe.healthy() else (
            "source" if loopback_url(args.controller_url) else "release"
        )
    if args.distribution == "source" and args.storage_root != DEFAULT_STORAGE_ROOT:
        raise InstallError(
            "the source single-node installer requires --storage-root /var/lib/naim/storage"
        )
    require_tools(
        source_install=args.distribution == "source" and not args.dry_run,
        local_inventory=args.inventory_json is None,
    )
    if args.dry_run:
        state = render_profile(args)
        print(
            json.dumps(
                {
                    "phase": "plan",
                    "operation": args.operation,
                    "distribution": args.distribution,
                    "controller": args.controller_url,
                    "runtime": state["runtime"],
                    "placement": state["placement"],
                    "worker": state["worker"],
                    "voice_enabled": not args.without_voice,
                },
                indent=2,
            )
        )
        return
    if os.geteuid() != 0:
        raise InstallError("run installation through sudo")
    args.storage_root.mkdir(parents=True, exist_ok=True)
    desired_path = args.state_root / "desired-state.json"
    next_path = args.state_root / "desired-state.next.json"
    with installer_lock(args.state_root):
        previous = args.state_root / "desired-state.previous.json"
        if desired_path.exists():
            shutil.copy2(desired_path, previous)
        journal = {
            "schema": "naim.maglev-service.transaction.v1",
            "operation": args.operation,
            "started_at_epoch": int(time.time()),
            "phase": "preflight",
            "status": "running",
        }
        atomic_json(args.state_root / "transaction.json", journal)
        token_path = controller_token_path(args)
        controller = Controller(args.controller_url, token_from_file(token_path))
        try:
            controller_healthy = controller.healthy()
            if not controller_healthy:
                if not loopback_url(args.controller_url):
                    raise InstallError("remote controller is not reachable")
                if args.distribution != "source":
                    raise InstallError("release package is required for a clean node; use --distribution source for a development build")
            if should_refresh_local_stack(args, controller_healthy):
                journal["phase"] = "local-stack"
                atomic_json(args.state_root / "transaction.json", journal)
                token_path = install_local_stack(args)
                controller = Controller(args.controller_url, token_from_file(token_path))
                if not controller.healthy():
                    raise InstallError("local controller did not become healthy")

            if loopback_url(args.controller_url) and token_path is None:
                token_path = issue_local_deployer_token(args.state_root)
                controller = Controller(args.controller_url, token_from_file(token_path))

            library_node = (args.model_library_node or args.node).strip()
            library = wait_for_model_library_node(
                controller,
                library_node,
                min(args.ready_timeout, 180),
            )
            library = resolve_model_library(controller, args, library)
            state = render_profile(args, next_path)
            journal["phase"] = "model"
            atomic_json(args.state_root / "transaction.json", journal)
            ensure_models(controller, args, library)
            if loopback_url(args.controller_url):
                security_args = ["/usr/bin/python3", "-I", str(ROOT / "scripts/install-runtime-security.py")]
                if not args.without_voice:
                    security_args.extend(["--voice-plane", PLANE])
                command(security_args)
            journal["phase"] = "apply"
            atomic_json(args.state_root / "transaction.json", journal)
            runtime_controller = None
            runtime_token_path = args.runtime_token_file
            if runtime_token_path is None:
                candidate = args.state_root / "runtime-account.json"
                if candidate.is_file():
                    runtime_token_path = candidate
            if runtime_token_path is not None:
                runtime_controller = Controller(
                    args.controller_url, token_from_file(runtime_token_path)
                )
            apply_and_wait(
                controller,
                state,
                args.ready_timeout,
                runtime_controller=runtime_controller,
            )
            shutil.copy2(next_path, desired_path)
            journal.update({"phase": "complete", "status": "complete", "completed_at_epoch": int(time.time())})
            atomic_json(args.state_root / "transaction.json", journal)
            print(f"plane={PLANE}\nready=yes\ncontroller={args.controller_url}")
        except Exception:
            journal.update({"phase": "rollback", "status": "failed"})
            atomic_json(args.state_root / "transaction.json", journal)
            if previous.exists() and controller.healthy():
                apply_and_wait(controller, load_json(previous), args.ready_timeout)
            raise


def status(args: argparse.Namespace) -> None:
    controller = Controller(args.controller_url, token_from_file(controller_token_path(args)))
    healthy = controller.healthy()
    payload = {
        "controller": "ready" if healthy else "unreachable",
        "transaction": load_json(args.state_root / "transaction.json", {}),
    }
    if healthy:
        try:
            runtime_token_path = args.runtime_token_file
            if runtime_token_path is None:
                candidate = args.state_root / "runtime-account.json"
                if candidate.is_file():
                    runtime_token_path = candidate
            status_controller = (
                Controller(args.controller_url, token_from_file(runtime_token_path))
                if runtime_token_path is not None
                else controller
            )
            payload["plane"] = status_controller.request(
                "GET", f"/api/v1/planes/{PLANE}/interaction/status"
            )
        except InstallError as error:
            payload["plane_error"] = str(error)
    print(json.dumps(payload, indent=2))


def rollback(args: argparse.Namespace) -> None:
    previous = args.state_root / "desired-state.previous.json"
    if not previous.exists():
        raise InstallError("no previous installer state is available")
    controller = Controller(args.controller_url, token_from_file(controller_token_path(args)))
    with installer_lock(args.state_root):
        apply_and_wait(controller, load_json(previous), args.ready_timeout)
    print(f"plane={PLANE}\nrollback=complete")


def parser() -> argparse.ArgumentParser:
    result = argparse.ArgumentParser(
        epilog="A source installation builds the image of the Web UI. Set NAIM_WEB_UI_IMAGE to use a "
        "published image with the base path /, for example registry.example.org/naim/web-ui:latest-root.")
    result.add_argument("operation", choices=["plan", "install", "upgrade", "repair", "status", "rollback"])
    result.add_argument("--controller-url", default=DEFAULT_CONTROLLER_URL)
    result.add_argument("--controller-token-file", type=pathlib.Path)
    result.add_argument("--runtime-token-file", type=pathlib.Path)
    result.add_argument("--node", default=socket.gethostname().lower())
    result.add_argument("--storage-root", type=pathlib.Path, default=DEFAULT_STORAGE_ROOT)
    result.add_argument("--model-library-node")
    result.add_argument("--model-library-root", type=pathlib.Path)
    result.add_argument("--gpu-device", action="append", default=[])
    result.add_argument("--state-root", type=pathlib.Path, default=DEFAULT_STATE_ROOT)
    result.add_argument("--inventory-json", type=pathlib.Path)
    result.add_argument("--model-revision", default=DEFAULT_MODEL_REVISION)
    result.add_argument("--whisper-revision", default=DEFAULT_WHISPER_REVISION)
    result.add_argument("--voice-maker-revision", default=DEFAULT_VOICE_MAKER_REVISION)
    result.add_argument("--without-voice", action="store_true")
    result.add_argument("--distribution", choices=["auto", "release", "source"], default="auto")
    result.add_argument("--model-timeout", type=int, default=21600)
    result.add_argument("--ready-timeout", type=int, default=1800)
    result.add_argument("--dry-run", action="store_true")
    return result


def main() -> int:
    args = parser().parse_args()
    if not args.storage_root.is_absolute() or not args.state_root.is_absolute():
        print("maglev-service installer error: storage and state roots must be absolute paths", file=sys.stderr)
        return 1
    args.storage_root = args.storage_root.resolve()
    args.state_root = args.state_root.resolve()
    if args.model_library_root is not None:
        if not args.model_library_root.is_absolute():
            print("maglev-service installer error: model library root must be absolute", file=sys.stderr)
            return 1
        args.model_library_root = args.model_library_root.resolve()
    if args.storage_root == pathlib.Path("/") or args.state_root == pathlib.Path("/"):
        print("maglev-service installer error: storage and state roots must not be /", file=sys.stderr)
        return 1
    if args.model_timeout < 1 or args.ready_timeout < 1:
        print("maglev-service installer error: timeouts must be positive", file=sys.stderr)
        return 1
    try:
        if args.operation == "status":
            status(args)
        elif args.operation == "rollback":
            rollback(args)
        else:
            if args.operation == "plan":
                args.dry_run = True
            install(args)
        return 0
    except (InstallError, OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"maglev-service installer error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
