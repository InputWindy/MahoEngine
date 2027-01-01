# ComputeParticles

A C++20 header-only CPU library. Consumers link **Maho::ComputeParticles**. The public headers require only the standard library. A standalone use can supply its own loop. A ComputeGraph use passes snapshots as regular typed input and output values. Neither path requires a rendering device. For device storage and kernel bindings, see [ComputeParticlesRDG](Device/README.md).

## Contract

* **FSchedule** bounds the live interval, number of distinct sources per step, births per source and total live rows. The schedule must cover the worst case even when nothing retires early. Validation uses division to avoid overflowing a product.
* **TEventHistory<Event>** takes events with unsigned 64-bit Step and Sequence members and equality over the full payload. Its immutable view is sorted by step and sequence. Merge accepts a bounded delta, expires records outside the half-open live interval and deduplicates equal redeliveries. A conflicting duplicate inside that interval or budget overrun rejects the entire update. Each submitted span is bounded by Capacity / MaxBirths. The caller owns the schedule and must restart to change it.
* **TDataSet<Columns...>** groups a stable identity and application-defined columns. Consumers can read a single column or copy one row. Append checks identity order, nonzero generation and capacity. Column lengths cannot be changed independently. Choose copyable values with nonthrowing destructors for simulation. Allocation and user-defined exceptions propagate. Column references and event spans are borrowed until the owning object is updated or destroyed.
* **EmitBurst** assigns ordinals for a supplied event and invokes the caller's initializer. A rejected or throwing initializer rolls back every row of that burst. The initializer must only write the supplied row. A consumer that needs no persistent state can rebuild rows from the current event window. The ComputeSparks sample does this and exposes two independent camera projections.
* **TSimulation<Event,Data>** evaluates a candidate from a confirmed snapshot. Advance expects the same or the immediately following step, and a batch for that step. Update receives a row copy and a bounded child-event sink. It may keep, retire or reject. A child must target the next step. External input and child events share the sequence namespace and capacity. Allocate disjoint sequence ranges unless intentional redelivery is desired. Child creation during the birth initializer is outside this contract.
* **Same-step deltas** insert new births in key order and leave old rows untouched. Survivors advance only when stepping forward. A callback must be deterministic over its declared inputs, with no external side effects. Rejection leaves the previous state intact. A driver may retry a cancelled candidate with the same inputs and generation. Publish a successful snapshot once the surrounding commit succeeds. Restart advances the generation, clears live rows and drops pending deliveries.

## Delivery and identity

Capture `State.Ticket(Step)` when queuing a batch. Pass that same `FStepTicket` to `Advance` on delivery and every retry. The integer-step overload addresses generation 1 only. **After Restart it returns false even for an empty batch.** A fresh ticket belongs to new input. Retagging queued work with the current generation defeats stale delivery detection.

Both tickets and particle identities are local to the owning simulation. Route work by world and emitter first. A freshly created simulation starts at generation 1. When replacing an owner, retire outstanding work or change the outer owner identity. Restart refuses generation wrap. At the last representable step, next-step feedback is rejected.

Keep `FIdentity` across snapshots and resolve it with `Rows().Find(Key)` before using a column index. Compaction and late insertion can move a surviving row. An expired, retired or previous-generation key has no row. ComputeGraph bindings must change revision when the state, input payload or ticket changes, including a restart at the same step number. Validate the owner and generation before publishing a delayed result.

## Cost and checks

Only an unsorted incoming batch needs sorting. The candidate merges the retained live window, incoming events and sorted deferred children in one pass. Ordered child delivery appends directly. Out-of-order sequences use a bounded ordered map to avoid quadratic shifts. Row storage is reserved for surviving input rows and current births. An empty same-step advance in place performs no payload copies. Other transitions retain the confirmed snapshot until success, so allow memory for both snapshots and temporary event storage.

The application owns contact detection, integration, trail geometry, time units, random seeds, output demands and projection. **ComputeParticleCases** covers delivery, rollback, generation changes, graph cancellation and reuse, compaction, rolling trails, contact retirement, overflow and reverse-order child pressure. **ComputeSparkCases** checks analytical sampling, two-view expansion and timing.
