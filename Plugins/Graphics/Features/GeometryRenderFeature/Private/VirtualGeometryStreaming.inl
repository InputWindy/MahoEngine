// Adapted from Maho2 GPUDrivenStreamingBatch and FMegaPoolAllocator
// (73e19235e358), copyright (c) 2026 InputWindy. MIT license, see LICENSE.Maho2.txt.
// Private implementation included within Maho::GPUDriven by VirtualGeometryBackend.cpp.
namespace
{
constexpr std::uint64_t KCoreVertexBytes = sizeof(FQuantizedPosition) + sizeof(FQuantizedNormal) + sizeof(FQuantizedUV);
static_assert(KCoreVertexBytes == 16);
// Each address space is in elements, after the ordinary geometry prefix.
// First fit, coalescing both neighbours on release. No payload is copied by
// allocation, growth, eviction or compaction. Only the owning cut's offsets
// change. Retired GPU slots are reconciled separately by the render feature.
struct FMegaPoolAllocator
{
    struct FHole { std::uint32_t First, Count; };
    std::vector<FHole> Free;
    std::uint32_t Capacity = 0;

    bool Allocate(std::uint32_t Count, std::uint32_t& Offset)
    {
        for (auto It = Free.begin(); It != Free.end(); ++It)
        {
            if (It->Count < Count) continue;
            Offset = It->First;
            It->First += Count;
            It->Count -= Count;
            if (!It->Count) Free.erase(It);
            return true;
        }
        if (!Free.empty() && Free.back().First + Free.back().Count == Capacity)
        {
            Capacity = Free.back().First;
            Free.pop_back();
        }
        if (Count > UINT32_MAX - Capacity) return false;
        Offset = Capacity;
        Capacity += Count;
        return true;
    }

    void Release(std::uint32_t First, std::uint32_t Count)
    {
        auto It = std::ranges::lower_bound(Free, First, {}, &FHole::First);
        if (It != Free.end() && First + Count == It->First)
        {
            Count += It->Count;
            It = Free.erase(It);
        }
        if (It != Free.begin() && (It - 1)->First + (It - 1)->Count == First)
            (It - 1)->Count += Count;
        else
            Free.insert(It, {First, Count});
    }

    void Reserve(std::uint32_t Limit)
    {
        // Leave headroom on growth without reserving more than the entire
        // asset or consuming the next batch's geometry budget.
        if (Capacity >= Limit) return;
        Release(Capacity, Limit - Capacity);
        Capacity = Limit;
    }
};

struct FStreamFile
{
    struct FInstance { std::uint32_t FirstCluster, Object; bool OneSided; };
    std::string Path;
    std::uint64_t Offset = 0;
    FNanoMeshAsset Metadata;
    std::shared_ptr<const FVertexChannelStore> Extra;
    std::uint32_t ChannelStride = 0; // words per vertex for this file only

    std::uint64_t Cost(const FNanoMeshPageDesc& Page) const noexcept
    {
        return (KCoreVertexBytes + std::uint64_t{ChannelStride} * sizeof(std::uint32_t)) * Page.VertexCount
             + std::uint64_t{Page.IndexCount} * sizeof(std::uint32_t);
    }
    std::vector<FInstance> Instances;
};

using FPageKey = std::pair<std::size_t, std::uint32_t>; // File and physical page.
struct FStreamLayout
{
    FScene Expanded; // Candidate templates only. The ordinary geometry stays in Source.
    FVirtualTree Tree;
    // Binding pointers stay valid while opening new files. Thousands of
    // instances of one asset still allocate only one metadata object.
    std::deque<FStreamFile> Files;
    std::vector<FPageKey> Optional;
    std::vector<std::uint64_t> Costs;
    std::uint64_t PinnedBytes = 0, TotalVertices = 0, TotalIndices = 0;
    std::uint64_t TotalChannelWords = 0;

    const FNanoMeshPageDesc& Desc(FPageKey Key) const
    {
        return Files[Key.first].Metadata.Pages[Key.second];
    }
};

struct FInstalledPage
{
    FVirtualWindow Window;
    // Per-instance world bounds and cones. Kept out of the GPU payload.
    std::shared_ptr<const std::vector<FVirtualCluster>> Shapes;
};
struct FStreamResidency
{
    FMegaPoolAllocator Vertices, Indices, Channels;
    std::map<FPageKey, FInstalledPage> Blocks;

    std::uint64_t Bytes() const noexcept
    {
        return std::uint64_t{Vertices.Capacity} * KCoreVertexBytes
            + (std::uint64_t{Indices.Capacity} + Channels.Capacity) * sizeof(std::uint32_t);
    }
};

struct FStreamCut
{
    std::shared_ptr<const FScene> Source;
    std::shared_ptr<const FStreamLayout> Layout;
    std::shared_ptr<const FStreamResidency> Residency;
    FVirtualGeometry Published;
};

struct FStreamBatch
{
    std::shared_ptr<const FStreamCut> Previous;
    FStreamCut Next;
    std::vector<FVirtualFile> Sections;
    std::vector<std::uint32_t> Feedback;
    FVirtualStreamStats Stats{};
    FVirtualStreamBudget Budget{};
    std::uint64_t Revision{};
    std::string Error;
    std::atomic<bool> Cancelled{}, Done{};
    bool Succeeded = false;

    bool Read(IVirtualFileSystem& VFS, const FStreamFile& File, std::uint64_t Offset,
              std::uint64_t Size, std::vector<std::byte>& Bytes)
    {
        if (Cancelled.load(std::memory_order_relaxed) || !Size || Size > SIZE_MAX
            || Size > Budget.MaxReadBytes - Stats.ReadBytes || Offset > UINT64_MAX - File.Offset
            || Size > UINT64_MAX - File.Offset - Offset) return false;
        ++Stats.Reads;
        if (!VFS.ReadFileRange(File.Path, File.Offset + Offset, static_cast<std::size_t>(Size), Bytes)) return false;
        Stats.ReadBytes += Bytes.size();
        return Bytes.size() == Size && !Cancelled.load(std::memory_order_relaxed);
    }

    bool Install(IVirtualFileSystem& VFS, FPageKey Key, FStreamResidency& Active)
    {
        const auto& File = Next.Layout->Files[Key.first];
        const auto& D = Next.Layout->Desc(Key);
        std::vector<std::byte> Block;
        FNanoMeshPageData Page;
        if (!Read(VFS, File, D.FileOffset, D.DiskBytes, Block)
            || !FNanoMeshCodec::DecodePage(D, Block, Page) || !Page.IsValid()
            || Page.PageIndex != Key.second || Page.Clusters.size() != D.ClusterCount
            || Page.Indices.size() != D.IndexCount || Page.Positions.size() != D.VertexCount
            || Page.Attributes.size() != File.Metadata.Attributes.size()) return false;
        for (std::size_t I = 0; I < Page.Clusters.size(); ++I)
        {
            const auto& Expected = File.Metadata.Clusters[D.FirstCluster + I];
            const auto& Actual = Page.Clusters[I];
            if (Expected.IndexCount != Actual.IndexCount || Expected.FirstIndex != D.FirstIndex + Actual.FirstIndex
                || !Fits(Actual.FirstIndex, Actual.IndexCount, Page.Indices.size())) return false;
        }
        for (std::size_t I = 0; I < Page.Attributes.size(); ++I)
        {
            const auto& Expected = File.Metadata.Attributes[I];
            const auto& Actual = Page.Attributes[I];
            if (Expected.AttributeType != Actual.AttributeType || Expected.InterpolationType != Actual.InterpolationType
                || Expected.ComponentCount != Actual.ComponentCount) return false;
        }

        auto Geometry = std::make_shared<FVirtualGeometryChunk>();
        // Files and cooked pools are both emitted in first candidate order.
        // IDs are assigned at Open, never from the current residency set.
        const auto Domain = Next.Source->QuantizationBounds.size() + Key.first;
        const auto& Bounds = Next.Layout->Expanded.QuantizationBounds.at(Domain);
        Geometry->Domain = static_cast<std::uint16_t>(Domain);
        std::vector<FStaticMeshVertex> Vertices;
        auto& Packed = Geometry->Packed;
        if (!AppendVertices(Page, Vertices, Packed.Channels, File.Extra.get(), D.FirstVertex)
            || Packed.Channels.Words().size() != std::uint64_t{File.ChannelStride} * D.VertexCount
            || !Packed.Encode(Vertices, Bounds, Geometry->Domain, true)) return false;
        Geometry->Indices = std::move(Page.Indices);
        auto Shapes = std::make_shared<std::vector<FVirtualCluster>>();
        Shapes->reserve(File.Instances.size() * D.ClusterCount);
        for (const auto& Instance : File.Instances)
        {
            if (Cancelled.load(std::memory_order_relaxed)) return false;
            const auto& World = Next.Source->Objects[Instance.Object].World;
            const auto First = Instance.FirstCluster + D.FirstCluster;
            for (std::size_t I = 0; I < Page.Clusters.size(); ++I)
            {
                const auto& C = Page.Clusters[I];
                auto& Shape = Shapes->emplace_back();
                Shape.Candidate = Next.Layout->Tree.Clusters[First + I].Candidate;
                if (!ClusterShape(World, Vertices, std::span(Geometry->Indices).subspan(C.FirstIndex,
                                  C.IndexCount), Instance.OneSided, Shape,
                                  &File.Metadata.Clusters[D.FirstCluster + I].Bounds, Bounds)) return false;
            }
        }

        auto& Entry = Active.Blocks[Key];
        if (!Packed.Channels.empty() && !Active.Channels.Allocate(
                static_cast<std::uint32_t>(Packed.Channels.Words().size()), Entry.Window.ChannelBase)) return false;
        Entry.Window.Geometry = std::move(Geometry);
        Entry.Shapes = std::move(Shapes);
        if (!Active.Vertices.Allocate(D.VertexCount, Entry.Window.VertexBase)
            || !Active.Indices.Allocate(D.IndexCount, Entry.Window.IndexBase)) return false;
        Stats.ConvertedBytes += File.Cost(D);
        ++Stats.Installs;
        return true;
    }

    bool Open(IVirtualFileSystem& VFS, FStreamResidency& Active)
    {
        if (Next.Source->Vertices.size() > INT32_MAX || Next.Source->Indices.size() > UINT32_MAX) return false;
        auto Layout = std::make_shared<FStreamLayout>();
        // ExpandNanoMesh visits bindings in candidate order. Record that
        // order once so every install can patch just the page's instances.
        std::ranges::sort(Sections, {}, &FVirtualFile::Candidate);
        using FRange = std::tuple<std::string, std::uint64_t, std::uint64_t, const FVertexChannelStore*>;
        std::map<FRange, std::size_t> Ranges;
        std::map<std::uint32_t, std::size_t> ByCandidate;
        std::vector<FNanoSection> Bindings;
        std::uint32_t ClusterBase = 0;
        Bindings.reserve(Sections.size());
        for (const auto& S : Sections)
        {
            if (S.Candidate >= Next.Source->Candidates.size() || S.Bytes < FNanoMeshCodec::PrefixBytes
                || S.Path.empty() || S.Bytes > UINT64_MAX - S.Offset) return false;
            auto [It, Inserted] = Ranges.try_emplace({S.Path, S.Offset, S.Bytes, S.ExtraChannels.get()}, Layout->Files.size());
            if (!ByCandidate.emplace(S.Candidate, It->second).second) return false;
            if (Inserted)
            {
                auto& File = Layout->Files.emplace_back();
                File.Path = S.Path;
                File.Offset = S.Offset;
                std::vector<std::byte> Header, Tables;
                if (!Read(VFS, File, 0, FNanoMeshCodec::PrefixBytes, Header)) return false;
                const auto Bytes = FNanoMeshCodec::MetadataBytes(Header);
                if (Bytes <= Header.size() || Bytes >= S.Bytes
                    || !Read(VFS, File, Header.size(), Bytes - Header.size(), Tables)) return false;
                Header.insert(Header.end(), Tables.begin(), Tables.end());
                if (!FNanoMeshCodec::DecodeMetadata(Header, S.Bytes, File.Metadata)) return false;
                File.Extra = S.ExtraChannels;
                if (!NanoChannelStride(File.Metadata, File.Extra.get(), File.ChannelStride)
                    || File.Metadata.Pages.empty()) return false;
                const auto& Last = File.Metadata.Pages.back();
                if (File.Extra && File.Extra->EndVertex() != std::uint64_t{Last.FirstVertex}+Last.VertexCount)
                    return false;
            }
            auto& File = Layout->Files[It->second];
            if (File.Metadata.Clusters.size() > UINT32_MAX - ClusterBase) return false;
            File.Instances.push_back({ClusterBase, Next.Source->Candidates[S.Candidate].Draw.ObjectIndex, S.OneSided});
            ClusterBase += static_cast<std::uint32_t>(File.Metadata.Clusters.size());
            Bindings.push_back({S.Candidate, &File.Metadata, S.NormalizedError, S.OneSided, File.Extra});
        }
        if (!ExpandNanoMesh(*Next.Source, Bindings, true, Layout->Expanded, Layout->Tree, Error)
            || Layout->Tree.Clusters.size() != ClusterBase) return false;

        for (const auto& File : Layout->Files)
            for (const auto& D : File.Metadata.Pages)
            {
                if (D.VertexCount && File.ChannelStride > UINT32_MAX/D.VertexCount) return false;
                Layout->TotalChannelWords += std::uint64_t{D.VertexCount} * File.ChannelStride;
                if (D.PageIndex < File.Metadata.RootPageCount)
                {
                    if (File.Cost(D) > UINT64_MAX - Layout->PinnedBytes) return false;
                    Layout->PinnedBytes += File.Cost(D);
                }
                Layout->TotalVertices += D.VertexCount;
                Layout->TotalIndices += D.IndexCount;
            }
        for (const auto& P : Layout->Tree.SourcePages)
        {
            const auto& Key = Layout->Optional.emplace_back(ByCandidate.at(P.Candidate), P.AssetPage);
            Layout->Costs.push_back(Layout->Files[Key.first].Cost(Layout->Desc(Key)));
        }
        Next.Layout = std::move(Layout);
        Stats.GeometryBytes = Stats.PinnedBytes = Next.Layout->PinnedBytes;
        for (std::size_t I = 0; I < Next.Layout->Files.size(); ++I)
            for (std::uint32_t P = 0; P < Next.Layout->Files[I].Metadata.RootPageCount; ++P)
                if (!Install(VFS, {I, P}, Active)) return false;
        return true;
    }

    bool Update(IVirtualFileSystem& VFS, std::vector<std::uint32_t>& Pages, FStreamResidency& Active)
    {
        Next = *Previous;
        const auto& Layout = *Next.Layout;
        Stats.PinnedBytes = Layout.PinnedBytes;
        const auto Available = Budget.GeometryBytes - std::min(Budget.GeometryBytes, Stats.PinnedBytes);
        if (!SelectPages(Next.Published, Feedback, Budget.ResidentPages, Budget.InstallPages,
                         Pages, Error, Layout.Costs, Available)) return false;
        Stats.GeometryBytes = Stats.PinnedBytes;
        for (const auto Id : Pages) Stats.GeometryBytes += Layout.Costs[Id];
        const auto& Old = Next.Published.Packet->Records->Pages;
        const auto Limit = std::max(Budget.GeometryBytes, Stats.PinnedBytes);
        if (Old.size() == Pages.size() && Next.Residency->Bytes() <= Limit
            && std::ranges::all_of(Pages, [&](auto P) { return Next.Residency->Blocks.contains(Layout.Optional[P]); }))
        {
            Stats.PoolBytes = Next.Residency->Bytes();
            Next.Published.Packet = std::make_shared<FVirtualPacket>(
                FVirtualPacket{Previous->Published.Packet->Records, Revision});
            return true;
        }

        // Copy only the live references and hole lists. The old publication
        // keeps its own immutable payloads until its final GPU slot retires.
        Active = *Next.Residency;
        std::vector<bool> Keep(Layout.Optional.size());
        for (const auto P : Pages) Keep[P] = true;
        for (const auto P : Old)
        {
            if (Keep[P]) continue;
            const auto Key = Layout.Optional[P];
            const auto& D = Layout.Desc(Key);
            const auto Found = Active.Blocks.find(Key);
            if (Found == Active.Blocks.end()) return false;
            const auto& Window = Found->second.Window;
            Active.Vertices.Release(Window.VertexBase, D.VertexCount);
            const auto Words = Window.Geometry->Packed.Channels.Words().size();
            if (Words) Active.Channels.Release(Window.ChannelBase, static_cast<std::uint32_t>(Words));
            Active.Indices.Release(Window.IndexBase, D.IndexCount);
            Active.Blocks.erase(Found);
            ++Stats.Uninstalls;
        }
        for (const auto P : Pages)
        {
            const auto Key = Layout.Optional[P];
            if (!Active.Blocks.contains(Key) && !Install(VFS, Key, Active)) return false;
        }
        return true;
    }

    bool FinalizeWindows(FStreamResidency& Active)
    {
        const auto Limit = std::max(Budget.GeometryBytes, Stats.PinnedBytes);
        const auto MaxVertices = static_cast<std::uint32_t>(INT32_MAX - Next.Source->Vertices.size());
        const auto MaxIndices = static_cast<std::uint32_t>(UINT32_MAX - Next.Source->Indices.size());
        if (Active.Bytes() > Limit || Active.Vertices.Capacity > MaxVertices || Active.Indices.Capacity > MaxIndices)
        {
            // Budget contraction or fragmentation. Rebase without decoding
            // or moving a single payload. Preserve address order where possible.
            const auto Compact = [&](auto Base, auto Count, FMegaPoolAllocator& Pool)
            {
                std::vector<std::pair<std::uint32_t*, std::uint32_t>> Sorted;
                Sorted.reserve(Active.Blocks.size());
                for (auto& [Key, Entry] : Active.Blocks)
                {
                    std::uint32_t Size = 0;
                    if constexpr (std::is_same_v<decltype(Count), std::nullptr_t>)
                        Size = static_cast<std::uint32_t>(Entry.Window.Geometry->Packed.Channels.Words().size());
                    else Size = Next.Layout->Desc(Key).*Count;
                    if (Size) Sorted.emplace_back(&(Entry.Window.*Base), Size);
                }
                std::ranges::sort(Sorted, {}, [](const auto& E) { return *E.first; });
                Pool = {};
                for (auto [Offset, Size] : Sorted)
                    if (!Pool.Allocate(Size, *Offset)) return false;
                return true;
            };
            if (!Compact(&FVirtualWindow::VertexBase, &FNanoMeshPageDesc::VertexCount, Active.Vertices)
                || !Compact(&FVirtualWindow::IndexBase, &FNanoMeshPageDesc::IndexCount, Active.Indices)
                || !Compact(&FVirtualWindow::ChannelBase, nullptr, Active.Channels)
                || Active.Vertices.Capacity > MaxVertices || Active.Indices.Capacity > MaxIndices
                || Active.Bytes() > Limit) return false;
            if (Previous)
                for (const auto& [Key, Entry] : Active.Blocks)
                {
                    const auto It = Previous->Residency->Blocks.find(Key);
                    if (It != Previous->Residency->Blocks.end()
                        && (It->second.Window.VertexBase != Entry.Window.VertexBase
                            || It->second.Window.IndexBase != Entry.Window.IndexBase
                            || It->second.Window.ChannelBase != Entry.Window.ChannelBase)) ++Stats.RelocatedPages;
                }
        }
        else
        {
            // Match the upstream doubling policy, capped by both the source
            // and the publication budget. Roots alone never force extra space.
            const auto Grow = [](std::uint32_t Current, std::uint32_t Old, std::uint64_t Total, std::uint32_t Max)
            {
                if (Current <= Old) return Current;
                return static_cast<std::uint32_t>(std::min<std::uint64_t>({2ull * Current, Total, Max}));
            };
            const auto V = Grow(Active.Vertices.Capacity, Previous ? Previous->Residency->Vertices.Capacity : 0,
                                Next.Layout->TotalVertices, MaxVertices);
            const auto I = Grow(Active.Indices.Capacity, Previous ? Previous->Residency->Indices.Capacity : 0,
                                Next.Layout->TotalIndices, MaxIndices);
            const auto C = Grow(Active.Channels.Capacity, Previous ? Previous->Residency->Channels.Capacity : 0,
                                Next.Layout->TotalChannelWords, UINT32_MAX);
            if (std::uint64_t{V} * KCoreVertexBytes + (std::uint64_t{I} + C) * sizeof(std::uint32_t) <= Limit)
            {
                Active.Vertices.Reserve(V);
                Active.Indices.Reserve(I);
                Active.Channels.Reserve(C);
            }
        }
        Stats.PoolBytes = Active.Bytes();
        return true;
    }

    bool Execute(IVirtualFileSystem& VFS)
    {
        std::vector<std::uint32_t> Pages;
        auto Active = std::make_shared<FStreamResidency>();
        if (Previous ? !Update(VFS, Pages, *Active) : !Open(VFS, *Active)) return false;
        Stats.ResidentPages = static_cast<std::uint32_t>(Pages.size());
        if (Previous && Next.Published.Packet != Previous->Published.Packet) return true;
        if (!FinalizeWindows(*Active)) return false;

        const auto& Layout = *Next.Layout;
        auto Data = std::make_shared<FVirtualRecords>();
        Data->BaseScene = Next.Source;
        const auto VertexPrefix = static_cast<std::uint32_t>(Next.Source->Vertices.size());
        const auto IndexPrefix = static_cast<std::uint32_t>(Next.Source->Indices.size());
        Data->VertexCapacity = VertexPrefix + Active->Vertices.Capacity;
        Data->IndexCapacity = IndexPrefix + Active->Indices.Capacity;
        Data->ChannelCapacity = Active->Channels.Capacity;
        Data->Windows.reserve(Active->Blocks.size());
        std::vector<FStreamedCluster> Locations(Layout.Tree.Clusters.size());
        for (const auto& [Key, Entry] : Active->Blocks)
        {
            if (Cancelled.load(std::memory_order_relaxed)) return false;
            auto& Window = Data->Windows.emplace_back(Entry.Window);
            Window.VertexBase += VertexPrefix;
            Window.IndexBase += IndexPrefix;
            const auto& File = Layout.Files[Key.first];
            const auto& D = Layout.Desc(Key);
            std::size_t Cursor = 0;
            for (const auto& Instance : File.Instances)
            {
                const auto First = Instance.FirstCluster + D.FirstCluster;
                for (std::uint32_t I = 0; I < D.ClusterCount; ++I)
                {
                    const auto Local = File.Metadata.Clusters[D.FirstCluster + I].FirstIndex - D.FirstIndex;
                    Locations[First + I] = {&(*Entry.Shapes)[Cursor++], Window.VertexBase, Window.IndexBase + Local};
                }
            }
        }
        std::ranges::sort(Data->Windows, {}, &FVirtualWindow::VertexBase);
        Next.Residency = std::move(Active);
        return PublishGeometry(Layout.Expanded, Layout.Tree, Pages, Revision, Next.Published, Error, Data, Locations);
    }
};

// Release the provider before signalling completion, including when a
// pending task is destroyed without invocation during task graph shutdown.
struct FReadTicket
{
    std::shared_ptr<FStreamBatch> Batch;
    TServiceLease<IVirtualFileSystem> Files;
    FReadTicket(const std::shared_ptr<FStreamBatch>& Job, TServiceLease<IVirtualFileSystem> VFS)
        : Batch(Job), Files(std::move(VFS)) {}

    ~FReadTicket()
    {
        Files.Reset();
        Batch->Done.store(true, std::memory_order_release);
    }

    void Run() noexcept
    {
        try { Batch->Succeeded = Batch->Execute(*Files); }
        catch (...) { Batch->Succeeded = false; }
    }
};
} // namespace

struct FVirtualStreaming::FImpl
{
    std::shared_ptr<const FStreamCut> Current;
    std::shared_ptr<FStreamBatch> Pending;
    std::uint64_t LastRevision = 0;

    FTaskHandle Submit(FTaskSystem& Tasks, TServiceLease<IVirtualFileSystem> Files,
                       const std::shared_ptr<FStreamBatch>& Job, std::uint64_t Revision, FVirtualStreamBudget Budget)
    {
        if (!Files || Pending || Revision <= LastRevision) return {};
        Job->Revision = Revision;
        Job->Budget = Budget;
        const auto Task = Tasks.AddTask("NanoMesh.StreamPages", [&](FTaskBuilder&)
        {
            return [Ticket = std::make_unique<FReadTicket>(Job, std::move(Files))] { Ticket->Run(); };
        });
        if (Task.IsValid())
        {
            Pending = Job;
            LastRevision = Revision;
        }
        return Task;
    }
};

FVirtualStreaming::FVirtualStreaming() : Impl(std::make_unique<FImpl>()) {}
FVirtualStreaming::~FVirtualStreaming() { Cancel(); }

FTaskHandle FVirtualStreaming::Open(FTaskSystem& Tasks, TServiceLease<IVirtualFileSystem> Files,
    std::shared_ptr<const FScene> Source, std::span<const FVirtualFile> Sections, std::uint64_t Revision,
    FVirtualStreamBudget Budget)
{
    if (!Source || Sections.empty()) return {};
    auto Job = std::make_shared<FStreamBatch>();
    Job->Next.Source = std::move(Source);
    Job->Sections.assign(Sections.begin(), Sections.end());
    return Impl->Submit(Tasks, std::move(Files), Job, Revision, Budget);
}

FTaskHandle FVirtualStreaming::Update(FTaskSystem& Tasks, TServiceLease<IVirtualFileSystem> Files,
    std::span<const std::uint32_t> CompletedFeedback, std::uint64_t Revision, FVirtualStreamBudget Budget)
{
    if (!Impl->Current || CompletedFeedback.size_bytes() != Impl->Current->Published.FeedbackBytes) return {};
    auto Job = std::make_shared<FStreamBatch>();
    Job->Previous = Impl->Current;
    Job->Feedback.assign(CompletedFeedback.begin(), CompletedFeedback.end());
    return Impl->Submit(Tasks, std::move(Files), Job, Revision, Budget);
}

EVirtualStreamStatus FVirtualStreaming::Poll(FVirtualGeometry& Result, FVirtualStreamStats& Stats,
                                            std::string& Error)
{
    Error.clear();
    if (!Impl->Pending) return EVirtualStreamStatus::Idle;
    if (!Impl->Pending->Done.load(std::memory_order_acquire)) return EVirtualStreamStatus::Pending;
    auto Job = std::move(Impl->Pending);
    Stats = Job->Stats;
    if (Job->Cancelled.load(std::memory_order_relaxed)) return EVirtualStreamStatus::Cancelled;
    if (!Job->Succeeded)
    {
        Error = Job->Error.empty() ? "NanoMesh range read, budget or payload validation failed" : Job->Error;
        return EVirtualStreamStatus::Failed;
    }
    Impl->Current = std::make_shared<FStreamCut>(std::move(Job->Next));
    Result = Impl->Current->Published;
    return EVirtualStreamStatus::Published;
}

void FVirtualStreaming::Cancel() noexcept
{
    if (Impl->Pending) Impl->Pending->Cancelled.store(true, std::memory_order_relaxed);
}
