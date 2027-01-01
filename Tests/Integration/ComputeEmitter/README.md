# Composable emitter

[Example.h](Example.h) supplies a project-owned recipe and columns. The shared CPU module provides identity, step validation, ordered events, emission counts, row evolution, projection and replay. There are three ticks of life, eight source slots per tick and up to three rows per source. The resulting bound is 72 rows.

The jet emits at a rate of three rows every two ticks. Two drops hit the floor on tick 2 and retire. Each contact queues a splash for tick 3. Wind affects survivors. The two children retain distinct identities as older rows leave. The final tick has no live rows.

| Tick | Jet births | Drop births | Splash births | Live | Pending |
|---|---:|---:|---:|---:|---:|
| 1 | 1 | 2 | 0 | 3 | 0 |
| 2 | 2 | 0 | 0 | 3 | 2 |
| 3 | 0 | 0 | 2 | 5 | 0 |
| 4 | 0 | 0 | 0 | 4 | 0 |
| 5 | 0 | 0 | 0 | 2 | 0 |
| 6 | 0 | 0 | 0 | 0 | 0 |

## Checks

* **Compute.Emitter** builds `ComputeEmitterCases`. It uses `FGraph::Evolve` and `TTimeline` without a renderer. One candidate is cancelled after contact and retried. Two cameras request the same evolution on tick 3. Other ticks have no view request. The test also covers zero-sized bursts, late insertion, input bounds, output overflow and rejected projections.
* [Cases.cpp](Cases.cpp) also rejects a child that would exceed the next tick's birth limit. The corrected parent can retry, including repeated and out-of-order feedback. Repeating tick 2 with a changed wind is rejected. Applying the correction to tick 1's confirmed state moves the jet and pending contacts by three cells.
* **Compute.EmitterProcess** uses [Bake.cpp](Bake.cpp) to cook a bounded, little-endian input recording through tick 2 with `CookEvolution`. [Recording.h](Recording.h) includes the algorithm revision, clock, schedule and rate in the initial version. Each actual drive extends that version. The bytes contain no runtime handles, tickets or precomputed rows.
* [Replay.cpp](Replay.cpp) runs in a separate process. Asset and VFS load the packaged file. Replaying the recorded drives restores both pending contacts. An intentionally invalid second transition leaves the original snapshot intact. Four valid transitions then compare the live simulation with `ReplayTo` at every tick, including all columns, keys, history, deferred counts and events. [RoundTrip.cmake](RoundTrip.cmake) verifies a future wind change, content invalidation, producer mismatch, source and package repair. [ComputeSparkBake](../ComputeSparkBake/Cases.cpp) separately checks sampling of baked world rows.
* **Graphics.ComputeEmitter** builds `ComputeEmitterDeviceCases` when external graphics providers are selected. The same CPU state produces two camera views on ticks 3, 4 and 6. [Canvas.cpp](Canvas.cpp) submits real sprite batches and compares every channel of 4,608 offscreen pixels against independent positions, including the cleared frame. Readback is for verification. Device-side integration kernels are covered separately by [Compute.GPUParticles](../ComputeGPUParticles/README.md).
