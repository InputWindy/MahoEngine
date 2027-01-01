# Compute.GPUParticles

The target **ComputeGPUParticleCases** runs a headless GPU integration test. Build it in a desktop configuration with RDG, RHI, ShaderCompiler and StreamingGPU. From the configured build directory run `ctest -C Shipping -R "^Compute[.]GPUParticles$" -V`. A missing device, shader failure or validation warning fails the case. It never opens a presentation surface.

## What the test measures

The fixture uses synthetic events, eight 32-bit state columns and 67 slots. Each accepted step uploads a small event table and runs a 64-thread compute shader. The second group has only three valid invocations. The shader reads the prior resident columns, expires four-step-old rows, applies gravity and a damped floor bounce to survivors, creates pairs of new particles and clears all unused slots. A cyclic permutation moves every surviving identity to a different physical address each step.

The CPU reference runs **TSimulation** in stable identity order. Only the comparator maps its rows to the shader's slot order. The input values and arithmetic are exactly representable in binary32 for this sequence. The test compares every word, including identity, height, velocity, cumulative contact count and inactive slots. An arbitrary floating-point solver would need its own tolerance.

For 11 accepted steps the expected totals are 96 births, 96 retirements, 22 executed RDG passes and 5,896 compared words with zero mismatches. Each step records one compute pass and one test-only copy. Both submission slots must be reused. A readback ticket remains outstanding until the next submission, except at the end. The host checks that submitting a step adds no blocking uploads or synchronous RHI readbacks. Timing and slot distribution are device-dependent.

## Rejection and recovery

* Reversed batches and identical duplicate events produce the same births as the canonical sequence. The staging node deduplicates on the CPU and the shader consumes that table.
* A conflicting duplicate at step 2 and an invalid destination at step 5 must reject recording. A cancelled initial step, cancelled full-pool replacement at step 5 and cancelled drain at step 9 must leave the confirmed state unchanged. Each attempt retries at its original step.
* The fixture checks empty and overflowing layouts, partial multicomponent columns, empty tail slices, invalid bounds, mismatched storage sizes, capacity limits, stale views, aliasing, skipped steps and duplicate producers. A synthetic device limit rejects the two-group dispatch before adding a pass.
* On cancelled attempts the fixture declares an additional writer after capturing the particle transition. A write to either the prior or candidate buffer invalidates the pair. Neither attempt may reach the device.

## Scope

The slot pool, permutation, 32-bit event packing, generation 1, collision rule and shader belong to this test. The [device interface](../../../Plugins/ComputeGraph/Particles/Device/README.md) permits other column layouts and algorithms. The fixture checks one controlled CPU/GPU trajectory. It does not implement arbitrary CPU callback translation, a renderer, device loss recovery or a performance benchmark.

[Graphics.ComputeParticleDraw](../ComputeGeometry/README.md#dynamic-particle-drawing) reuses this fixture in a renderer and checks active counts, draw coverage, motion history and shadow clearing on a second sequence.
