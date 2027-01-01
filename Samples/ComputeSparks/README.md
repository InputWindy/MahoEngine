# ComputeSparks

This headless sample uses the ComputeParticles column set, bounded history and burst algorithm, the serial ComputeGraph implementation and the C++ standard library. It requires no scene, assets, window, GPU, runtime service or worker pool. Build the target **ComputeSparkCases** in a Maho build that includes the compute samples. Its console test returns a nonzero exit code on validation failure.

## Workload

An independent synthetic fixture supplies 24 sources per step for 18 steps, with eight rays per source. The capacity is 3,456 rows. One camera-facing disc and one velocity-aligned ribbon consume each row. A full view contains 6,912 quads. Two perpendicular views therefore expand 13,824 quads from the same rows.

The recipe specifies a 90 Hz clock, speeds of 4 to 10 metres per second, a 40 degree cone and constant acceleration. Each source carries a stable sequence, seed and nonnegative radiance. The sequence is unique within a step. Input order is immaterial. Sorting by step and sequence fixes output order. The ray number completes the identity. Counter-based direction generation samples azimuth and the cosine of the polar angle uniformly.

Lifetime excludes its end. Age in seconds is the unsigned step difference divided by frequency. Position uses the initial velocity and half the acceleration times squared age. Velocity uses the full acceleration times age. The linear light ramp interpolates at fractional lifetime. Source radiance scales RGB while opacity follows its own ramp channel. Both quads are centered at the evaluated position. The longer ribbon axis follows projected velocity, falling back to camera up for a near-zero projection.

## Ownership and validation

The input window is bounded to the recipe's capacity divided by rays per source. Providers retire expired events before appending a full incoming batch. An expired row within that bounded window is ignored. Duplicate live keys with equal payloads collapse to a single source. Future inputs, conflicting duplicates, invalid ranges, non-finite values and non-orthonormal camera bases are rejected. The column set exposes no independent resize operation. Output construction is transactional. Failure leaves the caller's destination untouched. Allocation errors propagate to the invoking boundary.

The driver changes revisions for every changed bound value. Shared rows depend only on the recipe and the source window. A view pose affects only that view. A size change affects only its consumer. With two views, the expected first-run count is one evaluation plus four expansions. Identical inputs reuse all five. Moving one view runs two expansions. A fresh instance requesting a single consumer executes three kernels. A world-only request executes one. An empty demand executes none.

The sample compares each column, each output identity, every corner and all light components under direct invocation and graph execution. Separate analytical tests cover endpoints, stable ordering, launch cone, speed range, trajectory, alignment and invalid inputs. Failed and cancelled candidates must not advance the confirmed snapshot. A retry must reproduce the same rows and expansions. Equality across the two paths applies to a single executable and math library. Cross-platform bitwise agreement is outside the test.

## Offline replacement

The optional [ComputeSparkSnapshot](Snapshot/Public/ComputeSparks/Snapshot.h) target provides the runtime codec. Both evaluation and key generation validate the recipe and collect the same deduplicated live events. The key includes the algorithm revision, clock, seed and event payload. Camera and quad size remain downstream. [Compute.SparkBake](../../Tests/Integration/ComputeSparkBake/Cases.cpp) uses the desktop data compiler to package a sample, reloads it through Asset and binds the world rows directly. Two views each request discs and velocity strips. The snapshot cannot resume an emitter.

## Timing

Twelve warm-up frames precede 121 measured frames, with direct and graph ordering alternated. Each measured pair uses the same freshly constructed immutable input window. Fixture construction and cross-path comparisons are outside the timed sections. The graph interval includes input binding, demand construction, execution, obtaining results, commit and release of the previous graph snapshot. Direct invocation also replaces its previous output. Reuse and empty-demand measurements are reported separately. Timings use the steady clock, the sample median and nearest-rank 95th percentile in microseconds.

Reported bytes are the column payload, both views' quad payload and the current history payload. They exclude container overhead, graph metadata, allocator bookkeeping and retained previous snapshots. The graph declares a conservative scratch reservation for sorting up to MaxRows source records. The reservation is a budget bound. Actual temporary storage scales with the active input window.
