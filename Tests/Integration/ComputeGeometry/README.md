# ComputeGeometryCases

The headless CTest `Graphics.ComputeGeometry` projects two synthetic markers from perpendicular cameras. The CPU graph executes one world update and two projections on a cold request. Reversing the same request reuses all three results. Both projections retain the same immutable world snapshot. The test rejects a stale generation and matches each live marker by identity after a physical slot swap.

Each blend mode uses one mesh, one material row and one rigid batch. The geometry operation derives transforms from quad corners and packs RGB and a coverage threshold into the instance word. The material reads RGB for every mode and uses the threshold for masked and translucent coverage.

| Per blend mode | Graphs | Colour views | Physical object rows per graph | Expected visible draws |
| --- | ---: | ---: | ---: | --- |
| Single camera controls | 8 | 8 | 2 | 2 or 1 after a camera shift |
| Two cameras in one RDG | 2 | 4 | 4 | 2 front, 1 side |

The two cameras share one instance stream through two proxies on distinct visibility layers. Each logical marker therefore has a row for each orientation. A single live `GeometryCases.Orient` pass writes four rows, totalling 576 bytes. Every camera selects its layer for colour and for an independent depth capture. A horizontal shift of 54 pixels removes one marker from the side view. The second graph swaps camera roles and instance slots. Applying one orientation to both cameras would turn one pair of quads edge-on.

The test reads draw counts, colour, velocity and both depth images. The CPU predicts integer pixel rectangles independently of the generated geometry. Colour allows one byte of error, depth allows 0.0001, and moving opaque velocity allows one half-float step. Masked coverage using the current instance word rejects motion history. Translucent pixels blend over black and leave depth clear. Across opaque, masked and translucent modes the CPU controls check 36 images of 96 × 48 pixels each.

This setup spends one layer bit per camera and duplicates object and candidate rows. It does not test per-view transforms on a single physical row. Motion across consecutive frames is exercised by the single-camera controls. Readback and device waits belong to the test.

## Device producer

[Device.h](Device.h) adds eight accepted graphs. A 24-byte initial snapshot contains two positions, two velocities and two uninitialized surface words set to zero. A device kernel updates the positions, reverses velocity and computes packed RGB and coverage. The [device object adapter](../../../Plugins/ComputeGraph/Rendering/README.md) consumes the candidate in the same RDG. The host supplies no per-frame positions or paint. The two resident buffers allow storage access only.

The test inspects the compiled graph for one live integration pass, one live object pass, a direct dependency and a read of the candidate by the object pass. The RHI readback counter must stay unchanged through submission. Each blend mode checks two consecutive device steps against the same screen-space oracle. A further opaque pair checks compact writes to rows 2 and 3 of a four-row table. Including the CPU controls, the test checks 202,752 pixels from 44 views in 38 accepted graphs.

A compile-time counterexample checks that a writable source binding fails the adapter contract. Four rejected operations use a stale view from another graph, a previous buffer with no current producer, a layout of the same byte size with incorrect strides and a short slice. Two late cancellations occur after pixel inspection has been declared. Each failure leaves the committed step unchanged and the retry uses the original state. The depth capture inherits operations and the history key by leaving both empty on the capture.

## Dynamic particle drawing

Build **ComputeParticleDrawCases** and run `ctest -C Shipping -R "^Graphics[.]ComputeParticleDraw$" -V` from the build directory. [ParticleScene.h](ParticleScene.h) uses the [same event staging, solver and CPU reference](../ComputeGPUParticles/Fixture.cpp) as the standalone GPU particle test. The GPU moves a particle to a new physical row on every tick. Of 67 storage rows, 64 may be occupied at once. Each draw slot covers a fixed 16 × 16 cell and uses one mesh section. The [adapter](../../../Plugins/ComputeGraph/Rendering/Public/ComputeRendering/DeviceParticles.h) decodes the current and previous occupants by logical lane, writes a rigid matrix and instance word, and clears the candidate visibility mask on retirement.

The expected active counts are `16 32 48 64 64 58 48 32 16 6 0 4 20 36 52 64`. Each mode cancels and retries replacement at tick 5, drain at tick 11, and restart at tick 12. Tick 6 deliberately withholds the prior graph even for surviving particles. Motion requires a matching birth step, event, ordinal and generation in the previous slot. A changed occupant must invalidate it. Masked coverage uses the current instance word and rejects sample history in W, while a surviving occupant keeps geometric motion in XYZ. Translucent coverage blends over black and must never write depth.

[ParticleDraw.cpp](ParticleDraw.cpp) submits each 16-frame sequence before reading any results. The two simulation buffers have storage usage only. Host event input and GPU dispatch capacity are independent of the active draw count. Under the same RDG, one live simulation pass feeds one live geometry pass. The GPU compacts candidates and the terminal inspection pass copies the draw count, colour, motion, primary depth, overhead depth and an oblique forward-Z shadow projection. The CPU replays the event sequence only after submission and compares all 128 × 128 pixels. The projection uses a separate `Shadow=true` capture. The standalone host-built CSM and VSM caster packets are outside this test.

Opaque alternates direct and VisBuffer rendering with full table writes. Masked and translucent modes write compact intervals, leaving a row on either side outside their range. Invalid offsets and mismatched lengths must be rejected. In this 64-slot control, particle depths stay fixed. Translucent odd frames keep the default CPU ordering. Even frames request GPU ordering and must use one live local pass with zero merge passes. Depth captures never sort.

Windows x64 Shipping with Vulkan synchronization validation passed 48 accepted frames and nine cancellations. The comparator checked 786,432 screen locations across the three modes. The generated object and candidate streams totalled 13,312 bytes per accepted graph, including the empty frame. No simulation readbacks or validation errors were recorded. Per-mode submission waits and the final test readbacks remain part of the fixture. The input uses generation 1 and 32-bit step and event values. The test demonstrates replacement within that generation, without testing a generation rollover.

### Transparent crossings on the GPU

The same CTest also runs [Crossing.h](Crossing.h). Each of 512 tiles has overlapping red and green particles at 50% alpha. An extra blue particle on the first tile brings the count to 1,025. All immutable candidate centres have the same depth. Under the old ordering the first view gave red 64 and green 128 at pixel 8 of frame 1. Its actual particle depths require red 128 and green 64.

The [device order provider](../../../Plugins/ComputeGraph/Rendering/Public/ComputeRendering/DepthOrder.h) sorts the current rigid pivots separately for opposite cameras. A second geometry operation tightens each planar Z bound on the device. The second step reverses depth. Equal-depth pairs exercise the candidate-ID tie break. The third step drains all slots, and the fourth restarts every fifth slot. The first four expected draw counts for each view are 1,025, 1,025, 0 and 205. In a fifth graph the main view is full again while a faulty capture provider writes out-of-range IDs. These include UINT_MAX and values that would wrap back into the candidate table after multiplication by 16. The capture must stay black with zero draws.

There are four rejections before successful retries. A capture requesting CPU ordering cannot use the dynamically rewritten centres. A provider reporting success without declaring an output write must reject both views. The test also cancels after the terminal readback is declared and separately withholds one byte of sort budget on the empty frame. Each failure must preserve the prior published step.

Each accepted graph checks one simulation and one projection shared by two views. The device order provider uses one local sort and five merge passes per view, even on the empty frame. Each view uploads 4,100 bytes of candidate IDs and requests 4,100 bytes for the output and 16,400 bytes for temporary keys. The test verifies the exact 49,200-byte logical budget across two views before allocation alignment. The deliberately faulty capture needs no keys. After five successful submissions the test reads draw counts and RGB and compares all 163,840 pixel locations within one byte per component. It covers one rigid batch and one material program at fixed capacity. It does not measure frame rate or handle geometry intersecting inside a primitive.

Windows x64 Shipping passed the five graphs and four rejection checks with Vulkan synchronization validation enabled. Across this case and the 64-slot control, the run checked 950,272 pixel locations with no simulation readbacks or validation errors.

### Device permutation at scale

[OrderScale.h](OrderScale.h) runs five standalone graphs in the same headless test before the pixel checks. It passes sparse, increasing candidate IDs to the production provider. Each candidate references an object row in reverse order. The projection has constant clip Z and variable W equal to the negative world Z. Sorting by clip Z alone would leave every candidate tied. A stable CPU sort uses integer distance from far to near, placing zero and negative W together at the end. The test reads and compares all 65,890 output IDs only after submission. The production ordering path has no readback.

One Windows x64 Development run on a GeForce RTX 5070 with Vulkan 1.3 synchronization validation gave the following results.

| IDs | Candidate rows | Live sort passes | Key buffers | Key bytes | GPU sample (µs) |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 65,537 | 74,901 | 12 | 2 | 1,048,592 | 381.66 |
| 65 | 76 | 2 | 1 | 520 | 10.91 |
| 128 | 148 | 2 | 1 | 1,024 | 11.33 |
| 129 | 149 | 3 | 2 | 2,064 | — |
| 31 | 37 | 1 | 0 | 0 | — |

The test checks the exact scratch budget and number of live local and merge passes. Scratch excludes input and output IDs. The largest fixture uploads 14,493,140 bytes of synthetic objects, candidate rows and IDs. Each timing sums a single graph's GPU intervals for those sort passes only. It excludes fixture construction, readback and drawing. Queries retire when slots are reused, so the last two graphs had no complete sample. These are diagnostic readings without a warmup or frame-rate claim.
