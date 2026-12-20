# API route characterization

The suite starts the control node (`naim-control-server-fixture`) on a new database and sends requests
to the routes of `/api/v1`. For each request it compares the status code, the JSON
shape and the error text with `golden/<group>.jsonl`. CTest has one test for each
group: `api-routes-<group>`.

Most paths get each method from each caller, an invalid body, a trailing slash and
`HEAD`. Named steps then follow a real sequence, for example create, start and
delete a plane.

| Group | Routes |
| --- | --- |
| `auth` | accounts, sessions, invites, login links, service accounts, SSH keys |
| `keys` | access keys, MCP transport, e-mail notifications |
| `nodes` | operator routes and agent routes of `/hostd` |
| `planes` | plane registry, lifecycle, skills, WebGateway, voice, plane apps |
| `interaction` | chat, sessions, subjects, skill calls |
| `library` | model library, Skills Factory |
| `mesh` | delegation |
| `office` | office and reflection of a plane |
| `training` | training routes through the router |
| `knowledge` | Knowledge Vault routes of the controller and of a plane |
| `system` | health, read model, events, telemetry, scheduler, bundles, campus |

The training service and the runtime proxies also have golden files of their own.
These check the content of the answers; this suite checks the way through the router.

## Write the golden files again

Do this only for an intended change of the API, and name each changed step in the
pull request:

```bash
python3 tests/api_routes/api_routes_characterization.py \
  --controller <build>/tests/naim-control-server-fixture --group planes --update
```

## What the suite does not check

These answers need a live runtime, so the suite has only their error paths:

- chat completions, streams and skill authoring of a ready plane
- WebGateway, voice and plane apps of a running plane
- managed agents and their forwarded routes
- runs of program skills
- data routes of a running Knowledge Vault and of a running office
- peer calls between two controllers (`task-delegation-http` checks these)
- the events of `/live/stream` and `/events/stream` after their first frames

The suite also does not check:

- the content of an encrypted answer to a node agent, only its envelope
- the signature check of `/hostd/session/open` and the WebAuthn ceremonies
- validate, import and apply of a bundle that the scheduling policy accepts: a
  bundle has no GPU inventory, so the policy refuses each GPU worker
