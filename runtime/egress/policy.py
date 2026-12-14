"""Task-bound release permissions for the NAIM outbound boundary.

Only a separate enrolled client can sign a release. A task id, model-written
reason or possession of a WebGateway credential is not a release permission.
"""

from __future__ import annotations

import base64
import hashlib
import ipaddress
import json
import re
import socket
import time
from dataclasses import dataclass
from urllib.parse import urlsplit, urlunsplit



class Denied(ValueError):
    """An operation did not pass the outbound policy."""


def canonical(value: object) -> bytes:
    return json.dumps(value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False, allow_nan=False).encode("utf-8")


def digest(value: bytes) -> str:
    return hashlib.sha256(value).hexdigest()


def parse_document(data):
    def unique_fields(pairs):
        value = {}
        for key, item in pairs:
            if key in value:
                raise ValueError("duplicate_request_field")
            value[key] = item
        return value
    def invalid_constant(_):
        raise ValueError("invalid_json_constant")
    return json.loads(data, object_pairs_hook=unique_fields, parse_constant=invalid_constant)


def public_address(value: str) -> bool:
    try:
        address = ipaddress.ip_address(value)
    except ValueError:
        return False
    # Reject mapped IPv4, NAT64, 6to4 and Teredo, including addresses which
    # ipaddress calls global but which can reach an embedded private target.
    if isinstance(address, ipaddress.IPv6Address):
        if address.ipv4_mapped or address.sixtofour or address.teredo:
            return False
        if address in ipaddress.ip_network("64:ff9b::/96") or address in ipaddress.ip_network("64:ff9b:1::/48"):
            return False
    return address.is_global and not address.is_multicast


def public_url(value: str) -> tuple[str, str, int]:
    if not isinstance(value, str) or len(value) > 8192 or any(ord(c) <= 32 for c in value):
        raise Denied("invalid_url")
    if "\\" in value:
        raise Denied("invalid_url")
    try:
        parsed = urlsplit(value)
        host = (parsed.hostname or "").encode("idna").decode("ascii").lower()
        port = parsed.port or (443 if parsed.scheme == "https" else 80)
    except (ValueError, UnicodeError) as failure:
        raise Denied("invalid_url") from failure
    if (parsed.scheme not in {"https", "http"} or not host or
            parsed.username is not None or parsed.password is not None or
            port != (443 if parsed.scheme == "https" else 80)):
        raise Denied("invalid_url")
    # Literal addresses and ambiguous numeric host forms are not public names.
    # A DNS answer is checked again and pinned at connect time.
    if not re.fullmatch(r"[a-z0-9](?:[a-z0-9.-]*[a-z0-9])?", host) or "." not in host:
        raise Denied("invalid_host")
    try:
        ipaddress.ip_address(host)
    except ValueError:
        pass
    else:
        raise Denied("literal_address")
    if all(c in "0123456789abcdefx." for c in host) and re.match(r"^(?:0x|[0-9])", host):
        raise Denied("numeric_host")
    if host.endswith((".localhost", ".local", ".internal", ".home", ".test", ".invalid")):
        raise Denied("local_name")
    normalized = urlunsplit((parsed.scheme, host, parsed.path or "/", parsed.query, ""))
    return normalized, host, port


def resolve_public(host: str, port: int, resolver=socket.getaddrinfo) -> list[tuple]:
    try:
        answers = resolver(host, port, type=socket.SOCK_STREAM)
    except OSError as failure:
        raise Denied("dns_failed") from failure
    if not answers or any(not public_address(answer[4][0]) for answer in answers):
        raise Denied("non_public_dns_answer")
    return list(dict.fromkeys(answers))


@dataclass(frozen=True)
class Issuer:
    public_key: bytes
    principal: str
    plane: str
    operations: frozenset[str]
    target: str
    role: str = "owner"
    revoked: bool = False


class ReleasePolicy:
    """Verify exact releases signed outside the untrusted model runtime.

    A client public key is pinned by an administrator. No release private key
    is stored in Head, WebGateway or this broker. The private client key must
    be outside the trust domain of model-controlled executable tools.
    """

    def __init__(self, issuers: dict[str, Issuer], clock=time.time, issuer_loader=None):
        self.issuers = issuers
        self.clock = clock
        self.issuer_loader = issuer_loader

    def active_issuer(self, issuer_id):
        # Reload the operator-controlled enrollment snapshot on every release
        # and reference use. A missing/bad snapshot fails closed immediately.
        try:
            issuers = self.issuer_loader() if self.issuer_loader else self.issuers
        except Exception as failure:
            raise Denied("issuer_registry_unavailable") from failure
        issuer = issuers.get(issuer_id)
        # A pinned principal-release grant is independent of device-management
        # administrator status. Ordinary enrolled surfaces can release their
        # own principal's exact data when the operator grants these operations.
        # The role comes from the root registry, never from a model or proof.
        if issuer is None or issuer.revoked or issuer.role not in {"owner", "admin", "surface", "full-client"}:
            raise Denied("unknown_issuer")
        return issuer

    @staticmethod
    def enrollment_fingerprint(issuer):
        return digest(canonical({"key": issuer.public_key.decode("ascii"), "principal": issuer.principal,
                                 "plane": issuer.plane, "target": issuer.target, "role": issuer.role,
                                 "operations": sorted(issuer.operations)}))

    def validate_authority(self, authority, required_operation="public.fetch"):
        issuer = self.active_issuer(authority.get("issuer"))
        if (authority.get("principal") != issuer.principal or authority.get("plane") != issuer.plane or
                authority.get("target") != issuer.target or
                authority.get("enrollment") != self.enrollment_fingerprint(issuer) or
                required_operation not in issuer.operations):
            raise Denied("invalid_authority")


    def signed_release(self, envelope: dict):
        """Check the device proof of a release; return the issuer, proof and release."""
        from cryptography.exceptions import InvalidSignature
        from cryptography.hazmat.primitives import hashes, serialization
        from cryptography.hazmat.primitives.asymmetric import padding, rsa

        if not isinstance(envelope, dict) or set(envelope) != {"meshApproval"}:
            raise Denied("release_required")
        proof = envelope["meshApproval"]
        if not isinstance(proof, dict) or not isinstance(proof.get("sourceDeviceId"), str):
            raise Denied("invalid_device_proof")
        issuer_id = proof["sourceDeviceId"]
        issuer = self.active_issuer(issuer_id)
        unsigned = {key: value for key, value in proof.items()
                    if key not in {"signature", "signatureAlgorithm", "signedByDeviceId"}}
        if (proof.get("signatureAlgorithm") != "rsa-pss-sha256-envelope-v1" or
                proof.get("signedByDeviceId") != issuer_id or
                proof.get("schema") != "maglev.mesh.capability.v1" or
                proof.get("capability") not in {"action_approval_response", "workspace_operation_request", "conversation_operation_request"} or
                proof.get("targetDeviceId") != issuer.target or issuer.target == issuer_id):
            raise Denied("invalid_device_proof")
        try:
            key = serialization.load_pem_public_key(issuer.public_key)
            if not isinstance(key, rsa.RSAPublicKey) or key.key_size < 2048:
                raise ValueError("invalid release public key")
            key.verify(base64.b64decode(proof["signature"], validate=True), canonical(unsigned),
                       padding.PSS(mgf=padding.MGF1(hashes.SHA256()), salt_length=32), hashes.SHA256())
        except (InvalidSignature, ValueError, TypeError, KeyError) as failure:
            raise Denied("invalid_signature") from failure
        payload = proof.get("payload")
        if not isinstance(payload, dict) or payload.get("approved") is not True:
            raise Denied("explicit_device_approval_required")
        approval = payload.get("approval")
        conversation = proof["capability"] == "conversation_operation_request"
        native = conversation or proof["capability"] == "workspace_operation_request"
        if not isinstance(approval, dict) or approval.get("type") != ("native_tool" if native else "tool_plan"):
            raise Denied("invalid_release")
        release = approval.get("egressRelease")
        required = {"version", "principal", "plane", "task", "nonce", "operations"}
        if not isinstance(release, dict) or set(release) != required:
            raise Denied("invalid_release")
        if native:
            try:
                if conversation and (payload.get("workspaceId", ".") != "." or
                                     payload.get("taskBindingId", "") != "" or
                                     set(payload) - {"operation", "argument", "workspaceId", "taskBindingId", "approved", "approval"}):
                    raise ValueError
                if payload.get("operation") != "model_approval_decide" or not isinstance(payload.get("argument"), str):
                    raise ValueError
                decision = parse_document(payload["argument"])
                if (not isinstance(decision, dict) or
                        set(decision) != {"conversationId", "callRef", "decisionId", "decision", "expectedRevision", "dataRelease"} or
                        decision.get("decision") != "approve" or
                        any(not isinstance(decision.get(name), str) or not decision[name] or len(decision[name]) > 512
                            for name in ("conversationId", "callRef", "decisionId", "expectedRevision")) or
                        not re.fullmatch(r"0|[1-9][0-9]{0,19}", decision["expectedRevision"]) or
                        canonical(decision["dataRelease"]) != canonical(release)):
                    raise ValueError
            except (ValueError, TypeError, KeyError) as failure:
                raise Denied("invalid_native_approval") from failure
        return issuer_id, issuer, proof, release

    def release_fields(self, release: dict, issuer: Issuer) -> None:
        if (type(release["version"]) is not int or release["version"] != 1 or release["principal"] != issuer.principal or
                release["plane"] != issuer.plane or not isinstance(release["task"], str) or
                not release["task"] or len(release["task"]) > 256 or
                not isinstance(release["nonce"], str) or not re.fullmatch(r"[a-f0-9]{32,64}", release["nonce"])):
            raise Denied("invalid_authority")

    def verify(self, envelope: dict, operation: dict, *, max_age=120) -> dict:
        issuer_id, issuer, proof, release = self.signed_release(envelope)
        if not isinstance(release["operations"], list) or not 1 <= len(release["operations"]) <= 16:
            raise Denied("invalid_release")
        if operation not in release["operations"]:
            raise Denied("operation_mismatch")
        for allowed_operation in release["operations"]:
            self.validate_operation(allowed_operation, issuer.operations)
        timestamp = proof.get("createdAtEpochMs")
        if type(timestamp) is not int:
            raise Denied("invalid_device_proof")
        issued = timestamp / 1000
        now = self.clock()
        if not issued - 5 <= now < issued + max_age:
            raise Denied("expired_release")
        self.release_fields(release, issuer)
        # No model source label is accepted as permission. The actual device
        # signature authorizes exactly the operations shown in its consent UI.
        return {"issuer": issuer_id, "principal": issuer.principal, "plane": issuer.plane,
                "task": release["task"], "target": issuer.target, "nonce": digest((release["nonce"] + digest(canonical(operation))).encode()),
                "issuedAt": issued, "expiresAt": issued + 120, "operation": operation,
                "enrollment": self.enrollment_fingerprint(issuer),
                "releaseId": digest(canonical([issuer_id, release["nonce"]]))}

    def verify_skill_grant(self, envelope: dict, skill_id, package_sha256, *,
                           any_binding: bool = False) -> tuple[dict, list]:
        """Verify a skill egress grant and return its authority and templates.

        A grant is one device-signed release with exactly one operation of
        kind skill.egress_grant. It does not expire after 120 s: it stays
        valid until its own signed expiry, at most 366 days, or a revocation.
        """
        from skill_grant import GRANT_KIND, MAX_GRANT_SECONDS, validate_grant_operation

        issuer_id, issuer, proof, release = self.signed_release(envelope)
        operations = release["operations"]
        if (not isinstance(operations, list) or len(operations) != 1 or
                not isinstance(operations[0], dict) or operations[0].get("kind") != GRANT_KIND):
            raise Denied("invalid_skill_grant")
        operation = operations[0]
        templates = validate_grant_operation(operation)
        if "public.fetch" not in issuer.operations:
            raise Denied("operation_not_allowed")
        timestamp = proof.get("createdAtEpochMs")
        if type(timestamp) is not int:
            raise Denied("invalid_device_proof")
        issued = timestamp / 1000
        expires = operation["expiresAtEpochMs"] / 1000
        now = self.clock()
        if not issued - 5 <= now or not issued < expires <= issued + MAX_GRANT_SECONDS:
            raise Denied("invalid_skill_grant")
        if now >= expires:
            raise Denied("skill_grant_expired")
        self.release_fields(release, issuer)
        # A read names its skill and package; only a revocation may cancel a
        # grant without them (any_binding).
        if not any_binding and (not isinstance(skill_id, str) or not isinstance(package_sha256, str) or
                                operation["skillId"] != skill_id or
                                operation["packageSha256"] != package_sha256):
            raise Denied("skill_grant_mismatch")
        authority = {"issuer": issuer_id, "principal": issuer.principal, "plane": issuer.plane,
                     "task": release["task"], "target": issuer.target, "nonce": release["nonce"],
                     "issuedAt": issued, "expiresAt": expires, "operation": {"kind": "public.fetch"},
                     "enrollment": self.enrollment_fingerprint(issuer),
                     "releaseId": digest(canonical([issuer_id, release["nonce"]])),
                     "skillId": operation["skillId"], "packageSha256": operation["packageSha256"],
                     "ratePerHour": operation["ratePerHour"]}
        return authority, templates

    @staticmethod
    def validate_operation(operation: dict, allowed: frozenset[str]) -> None:
        if not isinstance(operation, dict) or operation.get("kind") not in allowed:
            raise Denied("operation_not_allowed")
        kind = operation["kind"]
        if kind == "public.fetch":
            if set(operation) != {"kind", "url"}:
                raise Denied("unexpected_outbound_field")
            public_url(operation["url"])
        elif kind == "public.research":
            if set(operation) != {"kind", "seed", "searchKind"}:
                raise Denied("unexpected_outbound_field")
            if (not isinstance(operation["seed"], str) or
                    not 1 <= len(operation["seed"].encode("utf-8")) <= 1024 or
                    any(ord(c) < 32 for c in operation["seed"]) or
                    operation["searchKind"] not in {"web", "images"} or
                    not {"public.search", "public.fetch"}.issubset(allowed)):
                raise Denied("invalid_research_seed")
        elif kind == "public.search":
            if set(operation) != {"kind", "query", "searchKind", "limit"}:
                raise Denied("unexpected_outbound_field")
            if (not isinstance(operation["query"], str) or not 1 <= len(operation["query"].encode("utf-8")) <= 1024 or
                    any(ord(c) < 32 for c in operation["query"]) or
                    operation["searchKind"] not in {"web", "images"} or
                    type(operation["limit"]) is not int or not 1 <= operation["limit"] <= 20):
                raise Denied("invalid_search")
        else:
            # Integration adapters must add an explicit schema and release
            # policy. There is no generic HTTP, POST or file-upload escape.
            raise Denied("adapter_not_registered")


def load_issuers(path: str) -> dict[str, Issuer]:
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import rsa

    with open(path, encoding="utf-8") as handle:
        raw = handle.read(1024 * 1024 + 1)
        if len(raw) > 1024 * 1024:
            raise ValueError("issuer registry is too large")
        rows = json.loads(raw)
    if not isinstance(rows, dict):
        raise ValueError("issuer registry must be an object")
    result = {}
    for name, row in rows.items():
        if (not isinstance(name, str) or not name or not isinstance(row, dict) or
                set(row) - {"publicKeyPem", "principal", "plane", "operations", "targetDeviceId", "role", "revoked"}):
            raise ValueError("invalid issuer registry entry")
        for field in ("publicKeyPem", "principal", "plane", "targetDeviceId", "role"):
            if not isinstance(row.get(field), str) or not row[field]:
                raise ValueError("invalid issuer registry field")
        if (row["role"] not in {"owner", "admin", "surface", "full-client"} or
                type(row.get("revoked", False)) is not bool or
                not isinstance(row.get("operations"), list) or not row["operations"] or
                any(not isinstance(item, str) or not item for item in row["operations"])):
            raise ValueError("invalid issuer permissions")
        key = row["publicKeyPem"].encode("ascii")
        public_key = serialization.load_pem_public_key(key)
        if not isinstance(public_key, rsa.RSAPublicKey) or public_key.key_size < 2048:
            raise ValueError("issuer requires an RSA public key of at least 2048 bits")
        if any(field in row for field in ("key", "privateKey", "privateKeyPem")):
            raise ValueError("release private keys must not be installed in the broker")
        target = row["targetDeviceId"]
        if not isinstance(target, str) or not target or target == name:
            raise ValueError("a separate Head recipient is required")
        result[name] = Issuer(key, row["principal"], row["plane"], frozenset(row["operations"]),
                              target, row["role"], row.get("revoked", False) is True)
    if not result:
        raise ValueError("at least one trusted issuer is required")
    return result
