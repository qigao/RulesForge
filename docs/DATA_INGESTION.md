# Data Ingestion

RulesForge uses Salts DataBind at the C API boundary. DataBind validates
external values against `.schema` declarations and RulesForge converts the
bound values into session-owned facts. The rule engine itself remains fact-only.
Imported DataBind codecs are retained by the immutable Knowledge Base and reused
by every session created from it; inserting a fact does not reload its schema.

Input processing has two distinct filtering stages:

```text
complete document or chunked stream
  -> JSONPath / YPath / CSVPath / XMLPath structural selection
  -> schema binding and candidate fact insertion
  -> RFL constraints, rules, and queries
```

Path selection reduces which records enter the session. RFL then performs
business filtering over those candidate facts. A fact that does not match a
rule is still present in working memory until the host or a rule retracts it.

## Type Contract

An external fact type must be imported by the loaded RFL:

```rfl
import schema "orders.schema"

rule "Large order"
when
    $order: Order(total > 1000)
then
    // mutate or insert session facts
end
```

Use RFL `declare` for facts created inside the session. A `declare` or `enum`
cannot duplicate the short name of an imported schema type.

## Complete Documents

Use the single unified `ruleforge_session_insert_encoded` entry point when the
complete payload is already in memory (or `ruleforge_session_insert_cmeta` /
`ruleforge_session_insert_cmeta_batch` for zero-serialization native C/C++ structs
registered via `ruleforge_kb_register_cmeta_type`):

| `format` (`ruleforge_data_format_t`) | `path` | `select_all` | Result |
|---|---|---|---|
| `RULES_FORGE_FORMAT_JSON` | `NULL` / JSONPath | `0` / `1` | one fact or zero or more matches |
| `RULES_FORGE_FORMAT_YAML` | `NULL` / YPath | `0` / `1` | one fact or zero or more matches |
| `RULES_FORGE_FORMAT_BINARY` | `NULL` | `0` | one fact |
| `RULES_FORGE_FORMAT_CSV` | `NULL` / CSVPath | `1` | zero or more rows |
| `RULES_FORGE_FORMAT_XML` | `NULL` / XPath | `1` | zero or more elements |

`ruleforge_session_insert_encoded` returns an array only when `out_facts` is non-NULL.
Release that array with `ruleforge_fact_array_free`; the inserted facts remain
session-owned.

For example, use `ruleforge_session_insert_encoded(session, "Order",
RULES_FORGE_FORMAT_JSON, json, strlen(json), NULL, 0, &facts, &count)`. The type
must have been imported by the RFL rule pack or registered via CMeta. The KB is the
unique type catalog for session ingestion; callers do not pass a schema path.

If the host already owns a parsed `DataBindValue`, use
`ruleforge_session_add_data_bind_value`. RulesForge copies the value into the
session's `NativeFactStore`; the caller retains ownership of the source value.

At startup, `ruleforge_kb_has_schema_type` or `ruleforge_kb_find_type_id` can validate
that a type is available. Inspect live facts and individual fields without legacy
per-type getters via `ruleforge_fact_get_cmeta` and `ruleforge_fact_get_field_cmeta`
(which expose canonical `cmeta_data_desc` descriptors and read-only payload bytes).

For example, a JSONPath such as `$.customers[*]` can select customer records
from an envelope. RFL may then match only `Customer(age >= 18)`. Both selected
customers are inserted; only adults satisfy that rule constraint.

## Incremental Streams

Use the single unified `ruleforge_data_bind_stream_create` constructor when
bytes arrive in chunks or the caller does not want to buffer the complete
document itself:

| `format` (`ruleforge_data_format_t`) | `path` | `select_all` | Input shape |
|---|---|---|---|
| `RULES_FORGE_FORMAT_JSON` | `NULL` / JSONPath | `0` / `1` | one or all JSON values |
| `RULES_FORGE_FORMAT_YAML` | `NULL` / YPath | `0` / `1` | one or all YAML values |
| `RULES_FORGE_FORMAT_CSV` | `NULL` / CSVPath | `1` | all or path-filtered CSV rows |
| `RULES_FORGE_FORMAT_XML` | `NULL` / XPath | `0` / `1` | one XML root or all XPath elements |

All streams use the same lifecycle:

```text
create -> feed memory and/or files -> finish -> destroy
```

`finish` validates the completed value and inserts the resulting facts as one
operation. No fact is inserted merely because a chunk was accepted.

Complete and incremental APIs call the corresponding DataBind path operation.
Given the same KB-imported schema, payload, fact type, and path, they produce the same
candidate facts; only payload delivery and commit timing differ.

```c
ruleforge_data_bind_stream_t stream = NULL;
ruleforge_fact_t *facts = NULL;
int fact_count = 0;

ruleforge_status_t status = ruleforge_data_bind_stream_create(
    session, "Order", RULES_FORGE_FORMAT_JSON, NULL, 0, &stream);
if (status == RULES_FORGE_OK) {
  status = ruleforge_data_bind_stream_feed(stream, first_chunk, first_len);
}
if (status == RULES_FORGE_OK) {
  status = ruleforge_data_bind_stream_feed(stream, second_chunk, second_len);
}
if (status == RULES_FORGE_OK) {
  status = ruleforge_data_bind_stream_finish(stream, &facts, &fact_count);
}

ruleforge_fact_array_free(facts);
ruleforge_data_bind_stream_destroy(stream);
```

## Async I/O Integration

DataBind streams are synchronous incremental parsers. An async socket, file,
or broker callback may call `feed` for each received chunk and call `finish`
after end-of-message. RulesForge does not schedule callbacks, retain the
caller's chunk buffer, or create worker threads.

Keep the stream and its session on the same thread. If an async framework may
resume callbacks on different workers, pin the operation to a dedicated owner
thread. Serialization alone does not guarantee thread affinity. Program
sessions retain their creating thread through destruction.

## Continuous Events

Continuous sessions accept one JSON or YAML object with explicit event metadata,
or a path-selected JSON, YAML, CSV, or XML batch whose records contain metadata
fields.

The single-event JSON/YAML lifecycle uses `ruleforge_continuous_stream_create`:

```text
create(session, type, format, event_id, entry_point, event_time)
  -> feed
  -> finish and commit exactly one event step
  -> inspect/acknowledge result
  -> destroy stream
```

The event is not accepted until `ruleforge_continuous_data_bind_stream_finish`
succeeds.

Path-selected batches use `ruleforge_continuous_push_encoded_batch` (passing
`RULES_FORGE_FORMAT_JSON`, `RULES_FORGE_FORMAT_YAML`, `RULES_FORGE_FORMAT_CSV`,
or `RULES_FORGE_FORMAT_XML`) for complete documents, and
`ruleforge_continuous_batch_stream_create` for incremental streams. The caller
names the bound string field containing each event ID and the bound integer
field containing each event timestamp. All selected records share one entry
point and commit atomically through the continuous batch operation.

The selected DataBind runtime invokes a synchronous callback whenever a streamable JSON/YAML
array item, CSV row, or XML path element has passed path selection and schema
binding.
RulesForge immediately copies that borrowed value into an owned pending event.
No event enters working memory during `feed`: `finish` atomically submits the
pending records through the continuous batch operation. This preserves message
transactionality while avoiding a second parse or finish-time list traversal.

File, socket, HTTP, and broker adapters remain byte sources. They call `feed`
only when the callback consumer is ready, which provides source-side
backpressure without a hidden DataBind thread or event loop.

## Failure and Ownership

- A failed `feed` or `finish` makes the stream unusable except for `destroy`.
- A finished stream cannot be fed or finished again.
- Destroying a session with an active stream is rejected.
- Input memory only needs to remain valid for the duration of the call.
- Native inserts and updates copy the bytes referenced by synthesized string
  and byte slots. The fact store charges these bytes to the session quota.
  A continuous push also retains its own copy for replay.
- Update and retract only live facts from the target session. A foreign handle
  or incorrect update size returns `RULES_FORGE_ERROR_INVALID_ARGUMENT` before
  mutation. Discard the handle and all views after retraction or session reset.
- Continuous results own their output snapshots, including field presence and
  variable-length data. You can read them after closing the session. Destroy
  the result to release the snapshots and their retained type catalog. Keep
  external CMeta descriptors alive until all dependent results are destroyed.
- Use `ruleforge_get_last_error_message()` immediately after a failed call.
