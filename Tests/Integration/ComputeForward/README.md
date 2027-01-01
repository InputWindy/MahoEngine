# ComputeForwardCases

This test connects two committed CPU snow snapshots to both public forward profiles. It uses the same object adapter, mesh bank, input snapshots and pixel expectations for both. The Mobile traits choose CPU visibility and a simple light list. Forward+ chooses indirect visibility and clustered lights. The integration test requests a headless device with no presentation surface and no material service.

The base feature supplies an opaque receiver. The optional adapter appends a small horizontal quad per snow node, using the computed XYZ position directly. Its diagnostic emissive RGB carries coverage, compaction and roughness. This makes the three material inputs observable without uncertainty from light transport. An oblique projection displaces the quads horizontally as snow depth changes.

| Surface | Depth in metres | Reverse Z | Horizontal offset in pixels | Expected RGB8 |
| --- | ---: | ---: | ---: | --- |
| Receiver | 0.03125 | 0.0625 | full frame | 32, 64, 96 |
| Loose snow | 0.25 | 0.5 | 8 | 255, 0, 242 |
| Footprint | 0.125 | 0.25 | 4 | 128, 255, 115 |
| Particle impact | 0.15625 | 0.3125 | 5 | 159, 153, 166 |

A diagnostic compute pass reads the actual RGBA16F and D32 attachments, then copies packed colours and float depth to host memory. Only the test waits for device completion. Its pixel oracle uses integer rectangles and the analytical values above, with one byte of colour tolerance and a depth tolerance of 0.00001. It checks the newly occupied and vacated pixels.

Each profile renders six 160 × 96 frames. They cover the receiver before adapter attachment, both snow states, zero snow input, restoration, and the receiver after detaching the adapter while supplying the same pressed snapshot. The CPU checks ensure surface and material requests produce four kernels per step, a probe over a supplied snapshot runs only the sampling kernel, and no demands produce no work.

The CTest name is Graphics.ComputeForward. This verifies two renderer profiles on a desktop headless device. It does not benchmark a mobile device or validate a continuous tessellated terrain surface.
