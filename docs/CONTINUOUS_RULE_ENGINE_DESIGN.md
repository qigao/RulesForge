# Continuous Rule Engine

The caller drives every event, watermark, drain, acknowledgement, and input chunk
of a continuous session.

## When to Use It

Use a continuous session when a rule result depends on one or more of:

- stable event IDs and duplicate rejection;
- named entry points;
- event-time ordering and watermarks;
- allowed lateness and future-time limits;
- time-window expiration without a new event;
- bounded retained events and pending outputs;
- deterministic recovery after a failed step.

For a finite request or batch, use `StatefulSession` instead.

## State and Ownership

One `ContinuousSession` owns one underlying `StatefulSession` plus coordination
state: current watermark, active-event metadata, deduplication entries,
committed replay operations, pending result batches, and metrics. The caller
must not mutate the underlying session independently.

The session is single-threaded. The host owns scheduling, the broker client and
any transport queues.

Call `ruleforge_continuous_session_create` for an RFL Knowledge Base or
`ruleforge_program_create_continuous_session` to combine RFL windows with Toad
`call` actions. The Program path pins the selected rules, schema and scripts
for the session lifetime, including during recovery. It shares the Program
generation's session limit with stateful sessions. The creating thread owns
the session and its DataBind streams. An output fact borrows its result handle
until result destruction. [Program bundle and lifecycle](SCRIPT_PROGRAM.md)

### Grouped window aggregates

An outer event join produces one match per anchor. For a single result per
string tuple use a root window aggregate with `group_by(limit, device, point)`.
Each continuous session owns a separate map per aggregate node. Its serialized
operation thread copies ordered string keys and member IDs and scalar values.
It borrows the session root token and uses normal session-owned result facts.
No input pointers escape through a group. A length window replaces the oldest
member of that tuple only. Time windows use ordinary watermark expiry before
admission. Retraction of the last member withdraws the result and frees the
slot, with no synthetic empty group. Session disposal releases all groups.

The limit bounds live tuples independently of the session event budget.
Exhaustion fails the operation with a resource error and uses normal committed
operation replay. No live group is silently displaced. Ordered map lookup costs
O(log groups), arbitrary member removal scans at most one group's window.
No new durable snapshot or replay protocol is required. Existing ungrouped
rules retain their semantics. Replace grouped rules before downgrading.

### Keyed script results

A continuous Program session can retain the last validated result of a script
binding per ordered tuple of string arguments. See [binding configuration](SCRIPT_PROGRAM.md#keyed-results).
The creating thread owns the store. A session pins one generation, and two
bindings or sessions never share a key space. An invocation borrows its
arguments and previous result only during the call. The store owns copies of
the key and typed result. No provider value, event view or Toad global is kept.

Updates follow actual CALL order, including within one step. They are provisional
until the continuous operation succeeds. An exception, including output
backpressure, resets the store before replay of the committed operations.
Replaying into an empty store restores the same state without duplicating output.
A failed rebuild makes the session inconsistent. Output acknowledgement only
releases a batch. It does not advance or reverse the filter.

Each binding limits its key count. All bindings together have a separate logical
state budget equal to the Program's `retained_bytes` per session, in addition to
the existing provider budget. Count key strings, key storage and typed result
bytes, excluding allocator overhead. Replacement frees the previous charge.
No eviction, expiry or waiting occurs. Capacity failures report a resource
limit through the existing step API. Session destruction releases the store.
Watermarks expire events independently of filter state.

The alternative of keeping mutable Toad instances would couple unrelated
devices and leave script globals outside engine recovery. This design retains
the isolated CALL contract. Existing bindings need no migration. New sessions
start empty after reload or restart. Restore an authoritative event log when
continuity is required. To roll back, restore the previous bundle and matching
function arity before switching to a runtime without keyed binding support.

## Configuration

For C, initialize `ruleforge_continuous_config_t` before overriding fields:

```c
ruleforge_continuous_config_t config;
if (ruleforge_continuous_config_init(&config) != RULES_FORGE_OK) {
  return 1;
}

const char *outputs[] = {"Alert"};
config.output_fact_types = outputs;
config.output_fact_type_count = 1;
config.allowed_lateness_ms = 5000;
config.event_retention_ms = 3600000;
config.dedup_retention_ms = 7200000;
```

Set limits from expected traffic, lateness and output volume. The C
initializer copies the defaults from the engine configuration. A broker can
redeliver events for longer than their rule windows, so size deduplication
retention separately from event retention. [C configuration](../rulesforge/include/rules_forge.h)

## Event Commit

Each event has a non-empty ID, an imported fact type, an entry point, and an
event timestamp. `ruleforge_continuous_push` binds one complete JSON or YAML
object (selected via `ruleforge_data_format_t`) using the KB's imported schema
and commits one event step.

JSONPath, YPath, CSVPath, and XMLPath adapters bind multiple records. Event ID
and event time are read from caller-selected fields in each bound record; the
entry point is fixed for the batch. Complete documents and incremental streams
both commit the selected records through the same atomic batch operation.
Streams commit only when `finish` succeeds. See [Data ingestion](./DATA_INGESTION.md).

Before mutation, the runtime validates the event ID, route, timestamp, duplicate
state, lateness, future skew, and resource limits. A rejected event does not
advance accepted-event state.

## Event Time and Watermarks

The watermark is caller supplied and monotonic. Advancing it can expire active
events and trigger window changes even when no new event arrives.

An event is late when its timestamp is older than the configured watermark
boundary after `allowed_lateness_ms` is applied. An event too far ahead of the
watermark is rejected by `max_event_time_lead_ms`.

`event_retention_ms` controls active event facts. `dedup_retention_ms` controls
how long their IDs remain unavailable for reuse. These are separate because an
expired event may still need duplicate protection.

## Results, Drain, and Acknowledgement

A successful step returns an immutable result handle containing:

- `COMMITTED` or `DRAIN_REQUIRED`;
- a monotonically assigned batch ID;
- rules fired and events expired;
- the current watermark, when present;
- snapshots of configured output fact types.

If the per-step rule budget is exhausted while activations remain, the result is
`DRAIN_REQUIRED`. Call `ruleforge_continuous_drain` until a committed result is
returned before pushing more work.

Result handles and acknowledgement are different operations. Destroying a
result releases the caller's snapshot handle; acknowledging its batch ID
releases the session's pending-output accounting. Acknowledge batches in order.

```c
ruleforge_continuous_result_t result = NULL;
ruleforge_status_t status = ruleforge_continuous_push(
    session, "Event", RULES_FORGE_FORMAT_JSON, json, strlen(json),
    "event-42", "events", 1710000000000, &result);

while (status == RULES_FORGE_OK
       && ruleforge_continuous_result_get_status(result)
              == RULES_FORGE_CONTINUOUS_DRAIN_REQUIRED) {
  uint64_t batch = ruleforge_continuous_result_get_batch_id(result);
  ruleforge_continuous_acknowledge(session, batch);
  ruleforge_continuous_result_destroy(result);
  result = NULL;
  status = ruleforge_continuous_drain(session, &result);
}

if (status == RULES_FORGE_OK) {
  ruleforge_continuous_acknowledge(
      session, ruleforge_continuous_result_get_batch_id(result));
  ruleforge_continuous_result_destroy(result);
}
```

Production code must check every status, including acknowledgement and destroy.

## Failure and Recovery

Continuous rule execution is fail-fast. If a step fails after mutation begins,
the runtime rebuilds the last committed state by deterministic replay. A
successful recovery increments `replay_recoveries`; the failed event is not
committed. If recovery cannot restore a valid state, the session becomes
inconsistent and rejects further work.

The Program path re-invokes the pinned Toad bindings while replaying committed
operations. It admits script-only bundles and rejects registered native modules
at session creation. Replay rebuilds engine state without publishing the prior
output batches again.

Replay is in-memory recovery, not durable checkpointing. After process failure,
the host must recreate the session and replay its authoritative event log.

## Metrics

`ruleforge_continuous_get_metrics` exposes accepted and expired events,
duplicate/late/resource-limit rejections, replay recoveries, and current sizes
for active events, dedup entries, pending batches, and pending results.

Metrics are observations, not a substitute for checking operation status.

## Isolated stream worker

`rulesforge_stream_worker <trusted-program-bundle.json>` runs one Continuous
Program Session in its own process. Use it when the host and RulesForge need
different native SDKs. Start the executable directly with the worker's library
environment. The host prepares the trusted bundle directory and supplies the
native provider from its deployment. The worker reads requests from stdin,
writes replies to stdout and sends diagnostics to stderr.

Send one request and read its reply before sending the next. Each frame has a
4-byte big-endian length followed by that many bytes, including its opcode.
The payload limit is 1 MiB. All integers are big-endian. A name is a 2-byte
length and 1 to 128 bytes without NUL. The caller correlates a batch with the
worker instance and its own release generation.

| Direction | Opcode | Fields after opcode |
| --- | --- | --- |
| Worker | `R` | Ready after Program and session creation. |
| Host | `V` | Entry-point name and schema-imported fact type name. Returns `K` for an accepted route or `E` for a rejected route. |
| Host | `P` | Signed 64-bit event time in milliseconds, event ID name, entry-point name, fact type name, and the input JSON in the remaining bytes. |
| Host | `W` | Signed 64-bit watermark in milliseconds. |
| Host | `D` | Drain pending rule work. |
| Host | `A` | Unsigned 64-bit batch ID to acknowledge in order. |
| Worker | `B` | Unsigned 64-bit batch ID, 1-byte step status, unsigned 64-bit expired-event count, 2-byte output count, and that many output records. |
| Worker | `K` | Successful acknowledgement or route validation. |
| Worker | `E` | 4-byte RulesForge status code. A startup error exits after sending the frame. |

After `R`, the host can validate its configured routes with `V` before admitting
input. The check uses the same entry-point lookup as event admission and leaves
events, the watermark and outstanding batches untouched.

The worker selects `Delivery` output facts. Each record contains a sink name and
a 2-byte body length followed by up to 16 KiB of body bytes. RFL supplies
`Delivery.sink` and `Delivery.body` as strings. The host authorizes the sink name
before delivery and settles the batch only after it has handled every output.
The worker uses the standard continuous limits with at most 32 unacknowledged
output facts. Every batch, including an empty batch, needs acknowledgement.
The host drains a step that reports `DRAIN_REQUIRED` and closes stdin after the
last acknowledgement. Malformed protocol frames, invalid output facts and
shutdown with outstanding batches fail the worker. After loss of the worker or
its reply, the host owns recovery and downstream deduplication.

## Current Limits

- Continuous input supports one explicit JSON/YAML event or a path-selected
  JSON/YAML/CSV/XML event batch.
- DataBind emits streamable JSON/YAML/CSV/XML records through synchronous bound-value
  callbacks during `feed`; RulesForge retains them and commits the batch at
  `finish` to preserve atomic message semantics.
- Checkpoint/restore and rule-pack hot migration are not implemented.
- Broker consumption, retries, persistence, and outbox delivery belong to the
  host application.
- Rules cannot perform external I/O. Publish result snapshots after commit and
  make downstream delivery idempotent using the result batch ID.
