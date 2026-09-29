#!/usr/bin/env python3
"""Build a node-specific A1 desired state from the canonical Maglev profile."""

from __future__ import annotations

import argparse
import itertools
import json
import math
import os
import pathlib
import shutil
import subprocess
import sys
from dataclasses import dataclass
from typing import Any


MIB = 1024 * 1024
GIB_MIB = 1024
MIN_DISK_GIB = 160
VOICE_LISTENER_MIB = 8 * GIB_MIB
VOICE_MAKER_MIB = 24 * GIB_MIB
MIN_RANK_MEMORY_MIB = {
    1: 48 * GIB_MIB,
    2: 40 * GIB_MIB,
    4: 24 * GIB_MIB,
    8: 16 * GIB_MIB,
}
SUPPORTED_TP = (1, 2, 4, 8)
MODEL_REPO = "orcarouter/Qwen3.8-Flash-Next-Uncensored-GGUF"
MODEL_DIRECTORY = MODEL_REPO.rsplit("/", 1)[-1]
MODEL_FAMILY = "qwen3.8-uncensored"
MODEL_TOOL_CALL_PARSER = "qwen3_coder"


class ProfileError(RuntimeError):
    pass


@dataclass(frozen=True)
class Gpu:
    index: str
    name: str
    total_mib: int
    free_mib: int
    compute_capability: str
    memory_source: str

    @property
    def system_reserve_mib(self) -> int:
        return max(4 * GIB_MIB, math.ceil(self.total_mib * 0.10))

    @property
    def usable_mib(self) -> int:
        return max(0, self.free_mib - self.system_reserve_mib)


@dataclass(frozen=True)
class Placement:
    inference: tuple[Gpu, ...]
    voice_listener_gpu: str | None
    voice_maker_gpu: str | None
    rank_memory_mib: int

    @property
    def tensor_parallel_size(self) -> int:
        return len(self.inference)


def parse_inventory(payload: dict[str, Any]) -> tuple[str, pathlib.Path, int, int, list[Gpu]]:
    node_name = str(payload.get("node_name") or "").strip()
    if not node_name:
        raise ProfileError("node inventory does not contain node_name")
    storage_root = pathlib.Path(str(payload.get("storage_root") or "").strip())
    if not storage_root.is_absolute():
        raise ProfileError("node inventory storage_root must be an absolute path")
    free_disk_bytes = int(payload.get("free_disk_bytes") or 0)
    total_disk_bytes = int(payload.get("total_disk_bytes") or free_disk_bytes)
    gpus = []
    for item in payload.get("gpus") or []:
        gpu = Gpu(
            index=str(item.get("index") or "").strip(),
            name=str(item.get("name") or "").strip(),
            total_mib=int(item.get("total_mib") or 0),
            free_mib=int(item.get("free_mib") or 0),
            compute_capability=str(item.get("compute_capability") or "").strip(),
            memory_source=str(item.get("memory_source") or "gpu").strip(),
        )
        if not gpu.index or gpu.total_mib <= 0 or gpu.free_mib <= 0:
            continue
        gpus.append(gpu)
    if not gpus:
        raise ProfileError("no usable NVIDIA GPU was found")
    return node_name, storage_root, free_disk_bytes, total_disk_bytes, gpus


def host_memory_mib() -> tuple[int, int]:
    try:
        values = {}
        for line in pathlib.Path("/proc/meminfo").read_text(encoding="utf-8").splitlines():
            name, _, value = line.partition(":")
            if name in {"MemTotal", "MemAvailable"}:
                values[name] = int(value.strip().split()[0]) // 1024
        if values.get("MemTotal", 0) > 0 and values.get("MemAvailable", 0) > 0:
            return values["MemTotal"], values["MemAvailable"]
    except (OSError, ValueError):
        pass
    try:
        page_size = int(os.sysconf("SC_PAGE_SIZE"))
        total = int(os.sysconf("SC_PHYS_PAGES")) * page_size // MIB
        available = int(os.sysconf("SC_AVPHYS_PAGES")) * page_size // MIB
        return total, available
    except (OSError, ValueError):
        return 0, 0


def collect_local_inventory(node_name: str, storage_root: pathlib.Path) -> dict[str, Any]:
    if not shutil.which("nvidia-smi"):
        raise ProfileError("nvidia-smi is required")
    query = (
        "index,name,memory.total,memory.free,compute_cap"
    )
    result = subprocess.run(
        [
            "nvidia-smi",
            f"--query-gpu={query}",
            "--format=csv,noheader,nounits",
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    gpus = []
    host_total_mib, host_available_mib = host_memory_mib()
    for line in result.stdout.splitlines():
        fields = [field.strip() for field in line.split(",")]
        if len(fields) != 5:
            raise ProfileError(f"unexpected nvidia-smi row: {line}")
        memory_source = "gpu"
        try:
            total_mib = int(fields[2])
            free_mib = int(fields[3])
        except ValueError:
            # Unified-memory NVIDIA systems can report [N/A] for both GPU
            # memory fields. The plane owns the accelerator during an
            # install or upgrade, so use physical capacity for placement.
            if fields[2].lower() not in {"n/a", "[n/a]"} or fields[3].lower() not in {
                "n/a",
                "[n/a]",
            }:
                raise ProfileError(f"invalid nvidia-smi memory values: {line}")
            if host_total_mib <= 0:
                raise ProfileError("host physical memory capacity is unavailable")
            total_mib = host_total_mib
            free_mib = host_total_mib
            memory_source = "host_physical"
        gpus.append(
            {
                "index": fields[0],
                "name": fields[1],
                "total_mib": total_mib,
                "free_mib": free_mib,
                "compute_capability": fields[4],
                "memory_source": memory_source,
            }
        )
    disk_probe = storage_root
    while not disk_probe.exists() and disk_probe != disk_probe.parent:
        disk_probe = disk_probe.parent
    disk = shutil.disk_usage(disk_probe)
    return {
        "node_name": node_name,
        "storage_root": str(storage_root),
        "free_disk_bytes": disk.free,
        "total_disk_bytes": disk.total,
        "host_available_memory_mib": host_available_mib,
        "gpus": gpus,
    }


def compatible_group(gpus: tuple[Gpu, ...]) -> bool:
    names = {gpu.name for gpu in gpus}
    capabilities = {gpu.compute_capability for gpu in gpus}
    totals = [gpu.total_mib for gpu in gpus]
    return (
        len(names) == 1
        and len(capabilities) == 1
        and min(totals) >= math.floor(max(totals) * 0.90)
    )


def allocate_voice(
    gpus: list[Gpu],
    remaining: dict[str, int],
    enabled: bool,
) -> tuple[str | None, str | None]:
    if not enabled:
        return None, None

    allocations: list[str] = []
    for required in (VOICE_MAKER_MIB, VOICE_LISTENER_MIB):
        candidates = sorted(
            (gpu for gpu in gpus if remaining[gpu.index] >= required),
            key=lambda gpu: (remaining[gpu.index], gpu.total_mib),
            reverse=True,
        )
        if not candidates:
            raise ProfileError("Voice Listener and Voice Maker do not fit in available GPU memory")
        selected = candidates[0]
        remaining[selected.index] -= required
        allocations.append(selected.index)
    return allocations[1], allocations[0]


def choose_placement(gpus: list[Gpu], voice_enabled: bool) -> Placement:
    candidates: list[Placement] = []
    for tp in SUPPORTED_TP:
        if tp > len(gpus):
            continue
        for inference in itertools.combinations(gpus, tp):
            if not compatible_group(inference):
                continue
            remaining = {gpu.index: gpu.usable_mib for gpu in gpus}
            try:
                listener_gpu, maker_gpu = allocate_voice(gpus, remaining, voice_enabled)
            except ProfileError:
                continue
            rank_memory = min(remaining[gpu.index] for gpu in inference)
            if rank_memory < MIN_RANK_MEMORY_MIB[tp]:
                continue
            candidates.append(
                Placement(
                    inference=inference,
                    voice_listener_gpu=listener_gpu,
                    voice_maker_gpu=maker_gpu,
                    rank_memory_mib=rank_memory,
                )
            )
    if not candidates:
        mode = "A1 and Voice" if voice_enabled else "A1"
        raise ProfileError(f"{mode} do not fit the available compatible GPU memory")
    return sorted(
        candidates,
        key=lambda item: (
            item.tensor_parallel_size,
            -item.rank_memory_mib,
            tuple(gpu.index for gpu in item.inference),
        ),
    )[0]


def render_profile(
    template: dict[str, Any],
    inventory: dict[str, Any],
    voice_enabled: bool,
    model_library_node: str | None = None,
    model_library_root: pathlib.Path | None = None,
    preferred_gpu_devices: tuple[str, ...] = (),
) -> dict[str, Any]:
    node_name, storage_root, _free_disk_bytes, total_disk_bytes, gpus = parse_inventory(inventory)
    if total_disk_bytes < MIN_DISK_GIB * 1024 * MIB:
        available_gib = total_disk_bytes / (1024 * MIB)
        raise ProfileError(
            f"at least {MIN_DISK_GIB} GiB disk capacity is required; available={available_gib:.1f} GiB"
        )

    if template.get("runtime", {}).get("engine") == "llama.cpp":
        state = json.loads(json.dumps(template))
        configured_nodes = state.get("topology", {}).get("nodes", [])
        if len(configured_nodes) != 1 or configured_nodes[0].get("name") != node_name:
            raise ProfileError("the Flash Next profile requires its configured GPU01 node")
        if state["model"]["source"].get("type") != "local" or \
                state["model"].get("served_model_name") != MODEL_REPO:
            raise ProfileError("the Flash Next profile requires its local GGUF model")
        model_path = pathlib.Path(state["model"]["source"]["path"]).resolve()
        if not model_path.is_relative_to(storage_root.resolve()):
            raise ProfileError("the Flash Next model path must be inside the configured storage root")
        configured_gpu = state["worker"]["gpu_device"]
        if configured_gpu not in {gpu.index for gpu in gpus} or \
                (preferred_gpu_devices and set(preferred_gpu_devices) != {configured_gpu}):
            raise ProfileError("the Flash Next profile requires its configured GPU device")
        if model_library_node and model_library_node != node_name:
            raise ProfileError("the Flash Next profile requires a local model")
        if model_library_root and model_library_root != storage_root:
            raise ProfileError("the Flash Next profile requires its configured storage root")
        if not voice_enabled:
            state["features"]["voice_listener"]["enabled"] = False
            state["features"]["voice_maker"]["enabled"] = False
            state["resources"]["voice_module"]["gpu_enabled"] = False
            state["resources"]["voice_maker"]["gpu_enabled"] = False
        return state

    if preferred_gpu_devices:
        requested = set(preferred_gpu_devices)
        available = {gpu.index for gpu in gpus}
        missing = sorted(requested - available)
        if missing:
            raise ProfileError("requested GPU devices are unavailable: " + ", ".join(missing))
        gpus = [gpu for gpu in gpus if gpu.index in requested]

    source_node = (model_library_node or node_name).strip()
    if not source_node:
        raise ProfileError("model library node must not be empty")
    source_root = model_library_root or storage_root
    if not source_root.is_absolute():
        raise ProfileError("model library root must be an absolute path")

    placement = choose_placement(gpus, voice_enabled)
    state = json.loads(json.dumps(template))
    model_path = source_root / "model-directory" / pathlib.Path(MODEL_REPO)
    state["plane_name"] = "maglev-service"
    state["model"]["source"] = {
        "type": "library",
        "ref": MODEL_REPO,
        "path": str(model_path),
    }
    state["model"]["materialization"] = {
        "mode": "reference" if source_node == node_name else "prepare_on_worker",
        "local_path": str(model_path),
        "source_node_name": source_node,
        "source_paths": [str(model_path)],
        "source_format": "model-directory",
        "desired_output_format": "model-directory",
        "keep_source": True,
    }
    state["model"]["target_filename"] = MODEL_DIRECTORY
    state["model"]["served_model_name"] = MODEL_REPO

    whisper_path = (
        source_root
        / "whisper.cpp"
        / "ggerganov"
        / "large-v3-turbo-q5_0"
        / "ggml-large-v3-turbo-q5_0.bin"
    )
    voice_maker_path = source_root / "tts" / "Qwen" / "Qwen3-TTS-12Hz-1.7B-Base"
    state["features"]["voice_listener"]["model"]["source"]["path"] = str(whisper_path)
    state["features"]["voice_listener"]["model"]["source"]["paths"] = [str(whisper_path)]
    state["features"]["voice_listener"]["model"]["source"]["node"] = source_node
    state["features"]["voice_maker"]["model"]["source"]["path"] = str(voice_maker_path)
    state["features"]["voice_maker"]["model"]["source"]["paths"] = [str(voice_maker_path)]
    state["features"]["voice_maker"]["model"]["source"]["node"] = source_node

    inference_assignments = [
        {"node": node_name, "gpu_device": gpu.index}
        for gpu in placement.inference
    ]
    state["worker"]["assignments"] = inference_assignments
    state["topology"]["nodes"] = [
        {
            "name": node_name,
            "execution_mode": "mixed",
            "platform": "linux",
            "gpu_memory_mb": {gpu.index: gpu.total_mib for gpu in gpus},
        }
    ]
    state["resources"]["shared_disk_gb"] = MIN_DISK_GIB
    state["resources"]["worker"]["placement_mode"] = "manual"
    smallest_total = min(gpu.total_mib for gpu in placement.inference)
    worker_budget_mib = placement.rank_memory_mib
    if any(gpu.memory_source == "host_physical" for gpu in placement.inference):
        host_available_mib = int(inventory.get("host_available_memory_mib") or 0)
        if host_available_mib > 0:
            voice_reserve_mib = VOICE_LISTENER_MIB + VOICE_MAKER_MIB if voice_enabled else 0
            current_budget_mib = max(
                MIN_RANK_MEMORY_MIB[placement.tensor_parallel_size],
                host_available_mib - voice_reserve_mib,
            )
            worker_budget_mib = min(worker_budget_mib, current_budget_mib)
    worker_fraction = round(min(0.90, worker_budget_mib / smallest_total), 3)
    state["resources"]["worker"]["memory_cap_mb"] = worker_budget_mib
    state["resources"]["worker"]["gpu_fraction"] = worker_fraction

    state["runtime"]["workers"] = len(inference_assignments)
    state["runtime"]["tensor_parallel_size"] = placement.tensor_parallel_size
    state["runtime"]["pipeline_parallel_size"] = 1
    state["runtime"]["gpu_memory_utilization"] = max(0.35, worker_fraction)
    large_context = placement.rank_memory_mib >= MIN_RANK_MEMORY_MIB[placement.tensor_parallel_size] + 5 * GIB_MIB
    state["runtime"]["max_model_len"] = 32768 if large_context else 16384
    state["runtime"]["max_num_seqs"] = 4
    state["runtime"]["kv_cache_memory_bytes"] = (5 if large_context else 3) * 1024 * MIB
    # The checkpoint contains the block-FP8 quantization contract. Let vLLM
    # read it from config.json instead of forcing a second CLI quantization.
    state["runtime"]["quantization"] = "auto"
    state["runtime"]["tool_call_parser"] = MODEL_TOOL_CALL_PARSER
    state["runtime"]["enable_auto_tool_choice"] = True

    for feature_name in ("voice_listener", "voice_maker"):
        state["features"][feature_name]["enabled"] = voice_enabled
    state["resources"]["voice_module"]["gpu_enabled"] = voice_enabled
    state["resources"]["voice_maker"]["gpu_enabled"] = voice_enabled
    if voice_enabled:
        gpu_by_index = {gpu.index: gpu for gpu in gpus}
        listener_total_mib = gpu_by_index[placement.voice_listener_gpu].total_mib
        maker_total_mib = gpu_by_index[placement.voice_maker_gpu].total_mib
        state["resources"]["voice_module"]["gpu_fraction"] = round(
            VOICE_LISTENER_MIB / listener_total_mib, 3
        )
        state["resources"]["voice_maker"]["gpu_fraction"] = round(
            VOICE_MAKER_MIB / maker_total_mib, 3
        )
    state["features"]["maglev_service"]["active_modalities"] = "text"
    state["features"]["maglev_service"]["model_family"] = MODEL_FAMILY
    state["features"]["maglev_service"]["modalities"] = "text"
    state["features"]["maglev_service"]["vision_available"] = False
    state["features"]["maglev_service"]["vision_enabled"] = False
    state["features"]["maglev_service"]["image_payload_limit_bytes"] = 0
    state["features"]["maglev_service"]["video_payload_limit_bytes"] = 0
    state["features"]["maglev_service"]["visual_context_window"] = 0

    return state


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--template", required=True, type=pathlib.Path)
    parser.add_argument("--output", required=True, type=pathlib.Path)
    parser.add_argument("--inventory-json", type=pathlib.Path)
    parser.add_argument("--node", default="local-hostd")
    parser.add_argument("--storage-root", type=pathlib.Path, default=pathlib.Path("/var/lib/naim/storage"))
    parser.add_argument("--model-library-node")
    parser.add_argument("--model-library-root", type=pathlib.Path)
    parser.add_argument("--gpu-device", action="append", default=[])
    parser.add_argument("--model-revision", required=True)
    parser.add_argument("--without-voice", action="store_true")
    args = parser.parse_args()

    try:
        template = json.loads(args.template.read_text(encoding="utf-8"))
        inventory = (
            json.loads(args.inventory_json.read_text(encoding="utf-8"))
            if args.inventory_json
            else collect_local_inventory(args.node, args.storage_root)
        )
        state = render_profile(
            template,
            inventory,
            voice_enabled=not args.without_voice,
            model_library_node=args.model_library_node,
            model_library_root=args.model_library_root,
            preferred_gpu_devices=tuple(args.gpu_device),
        )
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(state, indent=2) + "\n", encoding="utf-8")
        metadata_output = args.output.with_suffix(args.output.suffix + ".install.json")
        metadata_output.write_text(
            json.dumps(
                {
                    "schema": "naim.maglev-service.install.v1",
                    "model_repo": MODEL_REPO,
                    "model_revision": args.model_revision,
                    "voice_enabled": not args.without_voice,
                    "desired_state": str(args.output),
                },
                indent=2,
            )
            + "\n",
            encoding="utf-8",
        )
    except (OSError, ValueError, subprocess.CalledProcessError, ProfileError) as error:
        print(f"maglev-service profile error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
