# Snow field sample

The independent ComputeSnowCases target uses the serial ComputeGraph path. It has no camera, game, graphics, device or asset service requirements at startup. It accepts camera directions as ordinary input values when a projection is requested. The mesh and material outputs are CPU data, with no drawing or GPU timing in this test.

## Numerical reference

A rectangular grid stores depth D in metres and compaction C in [0,1]. Each update adds loose snowfall S, then combines footprints and particle contact pressure. The sample models relative density as 1 + C. Per-node mass after snowfall must equal D × (1 + C) + S to within 2 × 10⁻⁶ for the reference inputs. The pressure changes density while preserving that mass.

An elliptical stamp contributes its pressure multiplied by max(0, 1 − u² − v²) in radius-relative coordinates. A falling vertical particle produces a circular stamp if its segment starts above the previous surface and ends at or below it. The grid test uses the nearest node and half-open cell boundaries. Upward motion, a segment starting exactly on the surface, and misses contribute zero. Every evaluated particle ID advances the candidate cursor, including misses. Snowfall dilutes the old compaction by D / (D + S), then total pressure clamped to [0,1] interpolates this diluted fraction toward one. Zero available depth stays bare.

Private/Reference.h specifies a fixed 9 × 7 case independently of the kernels. Half-strength foot and particle contacts meet at (4,3). Expected depths are 1/8 metre there, 2/11 metre at the two horizontal neighbours, and 1/4 metre on untouched nodes. The case also exercises a clipped footprint and an exact endpoint contact. Surface normals satisfy the sampled tangent-plane equations. Projection tests invert the two camera transforms to recover the same displaced heights. Coverage, compaction and roughness use the same confirmed field as the gameplay probe.

## Dependencies and ownership

FSnowGraph declares the ports. Compile its Plan once, then instantiate one FInstance per world. Preserve the previous immutable FField until the requested candidate succeeds and Commit returns true. A failed or cancelled run leaves the prior field and both event cursors available for a retry. Start the next step from the confirmed FField, including its cursors. Rebinding a previous revision promises identical input content. Use a new revision for changed inputs, even within a step.

| Requested results | Expected cold serial kernels |
| --- | ---: |
| No results | 0 |
| Next field only | 2 |
| Field and gameplay probe, no views | 3 |
| Field, probe, shared surface and material, two views | 7 |
| Material alone with a supplied field snapshot | 1 |

A repeated projection demand coalesces. Changing just one camera on a confirmed instance executes only the projection for that view. An invalid camera and explicit cancellation exercise rollback followed by a clean retry.

The public kernels accept up to 65,536 cells and 256 events per batch. They reject out-of-order IDs, stale steps, invalid sizes and non-finite inputs. The graph declares a conservative 262,144-byte temporary upper bound for the pressure array. Output vectors have separate snapshot lifetimes.

## Running the test

Configure the engine with BUILD_TESTING or MAHO_BUILD_SAMPLES enabled. Build ComputeSnowCases and run it directly. With BUILD_TESTING enabled it is also registered under the same CTest name.

The executable records mean CPU time over 256 repeated direct calls, empty graph runs and uncached two-kernel runs. The loaded measurement includes graph binding and result comparison. It excludes compilation, device work and presentation. Timing is diagnostic only.
