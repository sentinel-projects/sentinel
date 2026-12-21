# Desktop integration (D-Bus)

Other Ro-ASD applications (Ro-Store, System Settings, ro-Control) reach Sentinel through the
desktop's own IPC, D-Bus, instead of a private protocol. The daemon's JSON-lines socket stays
the channel for Sentinel's own clients (desktop, CLI); D-Bus is the narrow, public face.

## Names

| What | Value |
|---|---|
| Bus | session bus |
| Service | `org.roasd.Sentinel` |
| Object | `/org/roasd/Sentinel` |
| Interface | `org.roasd.Sentinel1` (the trailing number is the interface version) |

The interface version changes only for incompatible changes; methods are only added within a
version.

## Methods

### Implemented (version 1)

| Method | Returns | Notes |
|---|---|---|
| `Status() → s` | JSON object | Fields: `version`, `provider_id`, `model_id`, `live_voice`, `busy`, `project` (folder name only, never a path), `project_memory` (the project has `.sentinel/`). Read-only. |
| `AddNote(s text, s caller) → s` | `""` or an error | Appends to the open project's `.sentinel/Notlar.md`, credited to `caller`. |

`AddNote` error codes:

| Code | Meaning |
|---|---|
| `no-project` | No project is open, or it has no `.sentinel/`. A note never creates project memory the user has not started. |
| `empty` | The note has no text. |
| `too-long` | The note is over 2000 characters. |
| `write-failed` | The notes file could not be written. |

Notes are append-only, like every other writer of `Notlar.md`.

### Planned (not implemented)

- **`Ask(s question) → s`**: a written chat answer with no tools. It needs a per-caller rate limit and a visible indication in the Sentinel window, so the user knows another application asked.
- **`StartLive()` / `EndLive()`**: start or end a spoken conversation. It is allowed only when the desktop is in the foreground session; it never starts the microphone silently.
- **Signals:** `StatusChanged(s json)` for the panel and System Settings.

## Boundaries

- Nothing in version 1 runs a model, a tool, a command or a file change outside `Notlar.md`.
- Anything that would must go through `AgentRuntime` and the normal approval flow, with the
  calling application named in the approval.
- Status carries no paths, conversation content or memory.
- The session bus is per user. Other users and system services cannot call it. D-Bus
  peer credentials are not checked further in version 1, so any application of the same user
  can call `Status` and `AddNote`. Keep both harmless.
- Linux only: the adaptor builds where Qt DBus exists and the system is Linux. macOS and
  Windows have no such service; `IntegrationApi` (core) is transport-free and testable on every
  platform.

## Code

| What | Where |
|---|---|
| Core API | `core/integration/IntegrationApi`, tested without a bus (`test_integration_api`) |
| Adaptor | `apps/sentinel-daemon/service/DbusIntegration`, registered by `DaemonService` at start |
| Bus problems | A missing bus or a taken name is logged and the daemon runs without it |

## Trying it

```bash
qdbus org.roasd.Sentinel /org/roasd/Sentinel org.roasd.Sentinel1.Status
qdbus org.roasd.Sentinel /org/roasd/Sentinel org.roasd.Sentinel1.AddNote "Paket adı ro-store" "Ro-Store"
```
