# ComputeParticlesRDG

Link **Maho::ComputeParticlesRDG** and include `<ComputeParticlesRDG/Columns.h>` to record a device step. A CPU-only consumer can continue to link **Maho::ComputeParticles** alone.

**FLayout** packs columns into one storage allocation. Each width is a positive number of 32-bit words per row. For capacity 7 and widths [1, 4, 2], the three columns begin at word offsets 0, 7 and 35. Column 1 over rows [3, 5) has offset 19, word count 8 and stride 4. An empty slice at the end is valid. Zero capacity, empty layouts, zero widths and totals beyond the 32-bit word range are invalid.

**FDeviceView::Open** validates the row range, exact allocation size and device storage-binding limit. The caller supplies an RDG storage buffer. RDG validates its actual usage when the pass declares access. The view stores the graph's submission ticket for identity and borrows the buffer only for that declaration. Check **BelongsTo** before using a view received from another node. The range describes a legal slice. Shader indexing and guarding the last partial workgroup remain the algorithm's responsibility.

**AddKernel** adds a transient ComputeGraph node with an **FRecording** input and one caller-defined input. The latter may aggregate immutable data or graph-local views from upstream producers. Declare and compile the plan once. For each logical step, enter **ComputeRDG::FBufferState::RecordRDG**, bind the current graph, device capabilities, buffer step and layout, then require and execute the node within the callback. Keep referenced resources alive throughout declaration. Abort the graph if any stage fails.

The node opens an **FStep** only for consecutive steps with distinct, previously unwritten old and new buffers. Record the algorithm through RDG. **FStep::Dispatch** is a convenience for a one-dimensional dense pass. Check the schema and bind the exact previous and candidate handles in the shader parameters. The kernel may also record multiple RDG passes. The first access to the candidate must be a write, the previous buffer must remain read-only and all candidate rows must be defined, including dead rows. The graph checks access declarations. It cannot prove shader coverage.

The owner supplies both persistent allocations, the initial value and event delivery policy. It polls **FBufferState** for publication, retries cancelled work from the last confirmed state and retires storage through the existing RDG lifetime contract. A successful submission does not imply that CPU readback is ready. Device consumers can use the graph-local result directly.

The [headless integration case](../../../../Tests/Integration/ComputeGPUParticles/README.md) includes a typed upstream event table, a stateful shader, an independent CPU reference and asynchronous verification.

For consumers comparing two adjacent states, call **FTransition::Capture** with the original recording after the producer has recorded all writes, inside the state callback. Check **BelongsTo** again at consumption. An unwritten candidate, a writer added to either buffer after capture, or another graph invalidates the pair. A successful capture establishes declared access only. The owner still has to accept or cancel the step. See the [optional particle drawing adapter](../../Rendering/README.md) for an example.
