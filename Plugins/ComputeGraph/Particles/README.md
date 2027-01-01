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

## Composing an emitter

Include [Emitter.h](Public/ComputeParticles/Emitter.h). The application chooses its event fields, columns and functions. The [working example](../../../Tests/Integration/ComputeEmitter/Example.h) combines a continuous source with independent bursts, falling rows, contact retirement, delayed splashes and camera-dependent outputs.

1. Use `FBirthRate{Births,Steps}.At(Elapsed)` to distribute a rational rate over zero-based emitter ticks. A zero period returns an empty optional. The calculation uses the phase within the period and has no mutable carry. Store the resolved count or its full inputs in each event.
2. Pass `State.Advance(Rules, Ticket, Events, Count, Spawn, Update, Candidate)`. The application supplies a pure `Count(const Event&)` returning an integer from zero through `Rules.MaxBirths`. Invalid external counts fail before update or birth. New children are sorted, deduplicated and counted after update, before spawn and publication. A successful `Send` admits the event to this candidate only. Invalid child counts reject the entire parent step. Accepted child counts are frozen until delivery, including zero. Capture all inputs to Count in the event when sending it. The original overload without Count emits the maximum for each source. Restart before switching modes. Splitting one step into late batches preserves previously accepted counts, including zero. A zero burst consumes a source slot. Schedule validation always checks the worst case.
3. Run `ProjectRows(State.Rows(), Draws, Project)` on a frozen state. Initialize Draws with its own row capacity. Project receives an identity, an immutable input row and a writable result row. Keep appends with the same identity, Retire skips this output and Reject fails the entire projection. Overflow preserves the last output. The consumer chooses projection, sorting, geometry, material and submission. Creating another view never advances simulation.
4. Use `ReplaySteps(Base, Inputs, MaxSteps, Advance, Result)` for a bounded contiguous input recording. Pass a nonempty span of immutable records with a Step member, including empty ticks. The callback receives the prior simulation, its step ticket, one input and an output candidate. It must use the same advance function as runtime. The owner validates initial time, content identity, solver revision, parameter limits and decoding before replay. Only external inputs are replayed. Internal events regenerate during integration. A failed step leaves Result unchanged.

The CPU library owns no device allocations. For a project-defined device kernel see [device columns](Device/README.md). A CPU projection may also feed a renderer directly as in [the offscreen case](../../../Tests/Integration/ComputeEmitter/Canvas.cpp).

Same-tick input correction requires a domain policy. In the example, each drive supplies a drop record even when its count is zero. That record also contains the wind used by integration. Changing wind at an already confirmed tick conflicts with the recorded payload. Recompute from the prior state to apply a correction. A duplicate birth cannot silently revise survivor integration.

## Populations

[Population.h](Public/ComputeParticles/Population.h) provides `TPopulation<Event, Columns>` for compatible emitters under one world clock. Supply a nonzero world token and a budget for simultaneous emitters, reserved rows, sources per tick and admission requests per call. A new owner of an old world must use a fresh token. Each successful admission gets a new incarnation. Pair local row keys with `FEmitterId` when exchanging data across emitters.

* Submit competing requests together. Higher priority wins, then lower owner number. Every admitted schedule reserves its full capacity and source limit. Existing schedules keep their reservations. Oversized valid requests are skipped, while malformed or duplicate requests reject the batch.
* Capture `Ticket(Id)` when queuing input for the next tick. Pass at most one batch per emitting owner. Each pure Count, Spawn and Update callback receives the owning ID as its first argument. Missing input still advances survivors and feedback. The group rejects stale tickets, skipped time and failures in any owner without publishing a partial result.
* Keep a separate candidate until external confirmation when cancellation is possible. Serialize admission, removal and confirmation on the owning driver. Discard a pending candidate before changing that owner's lifecycle. `Find` returns a borrowed pointer.
* `Drain` closes external admission for that emitter. Rows and already queued contacts continue until empty. `Remove` stops immediately, including a self-sustaining feedback chain. A new admission under the same owner number receives a distinct ID.

The limits cover logical counts. The host must still budget temporary vectors, previous and candidate storage, projection, draw buffers and callback allocations. Scheduling is deterministic and serial. [PopulationCases](../../../Tests/Integration/ComputeParticles/Cases.cpp) checks admission order, a saturated world, retries, stale incarnations and retirement.

## Stateful asset replay

The [emitter integration](../../../Tests/Integration/ComputeEmitter/Recording.h) stores up to 64 consecutive external drive records from an empty state. Content identity includes the schema, algorithm revision, tick frequency, schedule, emission rate and every consumed drive. Each confirmed graph step extends the actual prior input version with its actual drive. The domain increments the algorithm revision for changes to spawn, integration or contact semantics.

Build the desktop targets `ComputeEmitterBake` and `ComputeEmitterReplay` with the offline compiler enabled. The runtime only needs the packaged asset and expected prefix. It selects Asset and VFS without a graphics provider or compiler.

```text
ComputeEmitterBake Derived 1
ComputeEmitterReplay Derived/Content/Emitter.masset 1 2
ComputeEmitterReplay Derived/Content/Emitter.masset 1 4
```

The first number is the wind on tick two. The reader's second number is the replacement wind on tick three. `Compute.EmitterProcess` bakes through tick two using CookEvolution, replays the recorded inputs in a new process to regenerate pending contacts, then compares every subsequent simulation state with direct evaluation. It also verifies a changed prefix, wrong producer, failed suffix, damaged package and source repair. The bounded recording requires replay from its initial state. The separate ComputeSparks world-row asset remains a projection sample.

## Cost and checks

Only an unsorted incoming batch needs sorting. The candidate merges the retained live window, incoming events and sorted deferred children in one pass. Ordered child delivery appends directly. Out-of-order sequences use a bounded ordered map to avoid quadratic shifts. Row storage is reserved for surviving input rows and current births. An empty same-step advance in place performs no payload copies. Other transitions retain the confirmed snapshot until success, so allow memory for both snapshots and temporary event storage.

The application owns contact detection, integration, trail geometry, time units, random seeds, output demands and projection. **ComputeParticleCases** covers delivery, rollback, generation changes, graph cancellation and reuse, compaction, rolling trails, contact retirement, overflow and reverse-order child pressure. **ComputeSparkCases** checks analytical sampling, two-view expansion and timing.
