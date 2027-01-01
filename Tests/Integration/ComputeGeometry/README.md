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
