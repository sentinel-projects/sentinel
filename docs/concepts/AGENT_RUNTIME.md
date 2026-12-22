# Agent Runtime

**Status: Implemented; real-model reliability acceptance incomplete.** Agent execution is multi-step and cancellable, but completion and capability availability remain policy- and provider-dependent. Fixture success is not proof of reliable live task completion.

Agent Mode enters through `AgentRuntime`. `LlmAgentRuntime` uses `AgentLoop` for multi-step execution; a tool completion is an observation, not completion of a run. Controlled tasks use the same runtime through `ControlledTaskService`, which owns records, session mapping, and `AgentEvent` projection.

```mermaid
flowchart TD
  I[Production Desktop or Rust CLI/TUI] --> IPC[Typed local IPC]
  IPC --> C[Daemon ApplicationController]
  L[Legacy C++ CLI] --> LC[Separate in-process ApplicationController]
  LC --> CHAT[Legacy Chat path]
  C --> R[AgentRuntime / AgentLoop]
  R --> M[IModelRouter and provider binding]
  R -->|tool request| G[ToolExecutionGateway]
  G --> P[approval, permission, sandbox policy]
  P --> T[tool handler]
  T --> O[observation]
  O --> R
  R --> F[accepted final answer]
```

An active run holds one `ModelBinding` resolved through `IModelRouter`. The loop can stream steps and final messages, accepts cancellation, enforces iteration limits, and uses doom-loop detection. Tool arguments are validated against the authoritative `ToolDescriptor` schema before a handler runs. Results are truncated where necessary before returning to the model context.

Natural-language input is never converted into a shell command by heuristic planning. Provider failures, rejected approvals, validation failures, cancellation, and tool failures remain run events or errors; only an accepted final answer completes the run.

## Run budget and observations

`AgentLoop` separates productive tool steps from blocked proposals. The default productive budget is 24 steps; validation failures, unknown tools, and denied calls are counted separately and terminate the run after 6 total or 4 consecutive blocked steps. A productive tool execution resets the consecutive counter, so an early malformed proposal does not decide the rest of the run. A malformed proposal therefore cannot consume the budget reserved for real work, while repeated invalid actions still stop the loop.

Tool output is truncated to a bounded preview (default 16 KiB / 120 lines). The preview reports the full-output path and tells the model to request a narrower range instead of repeating the same call. The context assembler keeps the newest observations intact and compacts older ones head-and-tail, preserving the beginning and the failure tail without unbounded request growth. A deterministic run checkpoint (step counts, recent blockers, and changed resources) is retained separately so compacted observations do not erase the run's progress.

A repeated identical action is never executed again. Read-only repeats and already successful verification commands get one planning repair. A repeated mutation or other non-observation action also gets one bounded repair, but a final answer is not accepted while that repair is unresolved. A repeat of a call whose previous attempt executed and returned a definitive or transient result (NotFound or Timeout) also gets one bounded repair stating that result, so the planner can choose a different action or answer from existing evidence; invalid, unknown, denied or capability-unavailable repeats keep the immediate fail-closed stop. If the planner still cannot choose a different action, the run stops as stuck rather than reporting success.

## Finishing what was asked (model-led runs)

Small local models describe work instead of doing it, stop after the first of several files, or stay silent about a failed command. Before a model-led run accepts an answer, it compares the task with the tools that actually ran:

- An asked-for change or command that no tool did, a named file that does not exist yet, a command not run again after the last change, and a "fix and verify" task whose last command still fails are each sent back. That one request must be a tool call (`tool_choice: required`) and offers only the tools that do the missing step; in a small folder, paths to read or edit are limited to existing files. At most six such requests are made per run.
- A question is never pushed into changing or running anything; an answer that only promises to look is sent back once with read-only tools.
- "I changed / ran / tested it" without a successful tool of that kind, and a test claim without a test result in a command's output, are sent back or marked as not verified.
- A repeat of what the previous round already did asks for the answer, without tools.

When a long run no longer fits the context window, outdated file contents go first, older output keeps its start and end, and the oldest steps become one line each. The task and the latest two rounds stay.

These checks steer the model. They grant nothing: every call still passes validation, approval and the sandbox.

## Undoing a run

`FileChangeJournal` records each file before an agent run first changes it through `IFileSystemService` (write, edit, patch, move, delete). A run that stops early names the files it changed. "geri al" in the same conversation, IPC `agent.undo` or `sentinel undo <session>` puts them back without a model.

- Only the latest run can be undone, and only until the daemon restarts: contents are kept in memory, up to 8 MiB per file and 64 MiB in total.
- A file changed again after the run is reported and left alone.
- Changes made by shell commands are not covered. `.sentinel/` is not rolled back.

## Final answers and verification recovery

A verified final answer is published as the model's natural-language response. The evidence-derived projection is a fallback when the answer is empty and a mandatory representation only when the observation scope cannot support an absence conclusion (for example, a directory listing with hidden entries excluded or truncated). Claim, permission, approval, and sandbox checks remain authoritative.

When a final is rejected solely because a read-only verification requirement is missing, `AgentLoop` may recover by running one permitted `read-file`, `git-diff`, or `git-status` step, up to three times. The final is accepted only after the resulting evidence is observed; a receipt-only claim never completes a run on its own.

## Model generation waits

Agent classification and planning add no wall-clock deadline for providers registered as
Local (LM Studio, Ollama, llama.cpp and the local compatible endpoint). The generation
request carries the run's cancellation token and remains interruptible through Stop.
An explicitly configured provider timeout still applies; the default is zero (disabled).
Cloud and unknown providers retain the classification/planning deadlines of 60/120 seconds.
Each bounded classification or planner decision owns one monotonic operation budget;
child attempts, transient backoff, provider serialization and repairs share its remaining
time rather than restarting it. Expired/cancelled operations cannot dispatch a new
request, and late replies cannot become accepted decisions. This is not a whole-run
wall-clock cap or a new limit for registered local providers.
Local planning uses the cancellable non-streaming request contract, rather than claiming
that an unlimited request satisfies the bounded-streaming contract. A classification reply with typed output truncation may be retried once with a larger
output budget, subject to fresh context admission and the same cancellation token. Other
provider/contract failures are not blindly retried; an unresolved classification is indeterminate.
Output/context admission,
iteration limits, final grounding and tool/approval timeouts remain independent.

## Approval lifetime

A run paused for approval is not an unbounded wait. `AgentRuntime` applies a five-minute approval timeout by default (`setApprovalTimeoutMs`, zero disables it). On expiry the pending plan is explicitly denied, its session grants are cleared, no tool is dispatched, and the run terminates as `Failed` / `ApprovalDenied` with a retryable message. Approving or cancelling invalidates the timer, and a late timer cannot overwrite a newer run generation. The desktop approval dialog still offers immediate Deny, Allow once, and Cancel run; the timeout only prevents a forgotten prompt from leaving the session permanently paused.

## Completion assessment

Execution phase is distinct from completion assessment. Only the accepted final gate
completes a task. A successful tool receipt cannot replace an independent observation
of the resulting state. Empty verified final proposals can use the evidence-derived
presentation, then must pass all ordinary claim/evidence and security checks. The
productive tool budget limits dispatch, while allowing a final decision at its boundary.

Verification Pending remains a running state. Verification Failed, Completion
Indeterminate and Blocked are projected from authoritative terminal reasons without
changing the execution phase contract. Applied tool effects are not rolled back merely
because the model cannot finalize. See [completion audit](../audits/AGENT_COMPLETION_FALSE_NEGATIVES_2026_10_23.md).
