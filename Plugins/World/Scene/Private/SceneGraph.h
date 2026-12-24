// Copyright (c) 2026 Maho Engine contributors.
#pragma once

#include <Scene/IScene.h>

#include <cstdint>
#include <unordered_map>
#include <vector>

namespace Maho::SceneDetail
{

class CSceneGraph final : public ISceneGraph
{
public:
    CSceneGraph(IECSRegistry& InRegistry, const FSceneGraphDesc& InDesc);
    ~CSceneGraph() override = default;

    [[nodiscard]] std::string_view GetName() const noexcept override { return Desc.Name; }
    [[nodiscard]] ESpaceDimType    GetDimension() const noexcept override { return Desc.Dimension; }
    [[nodiscard]] IECSRegistry&    GetRegistry() noexcept override { return *Registry; }
    [[nodiscard]] const IECSRegistry& GetRegistry() const noexcept override { return *Registry; }

    [[nodiscard]] FEntity SpawnNode2D(const FEntityGuid& Guid, const FTransform2D& Local,
        const FVec2& HalfExtents, FChunkGroupId ChunkGroup) override;

    [[nodiscard]] FEntity SpawnNode2_5D(const FEntityGuid& Guid, const FTransform2_5D& Local,
        const FVec3& HalfExtents, FChunkGroupId ChunkGroup) override;

    [[nodiscard]] FEntity SpawnNode3D(const FEntityGuid& Guid, const FTransform3D& Local,
        const FVec3& HalfExtents, FChunkGroupId ChunkGroup) override;

    bool TrackExistingEntity(FEntity Entity, const FEntityGuid& Guid) override;
    bool DestroyNode(FEntity Entity) override;
    std::size_t ReconcileDeletedEntities() override;
    [[nodiscard]] FEntity FindEntityByGuid(const FEntityGuid& Guid) const noexcept override;

    bool SetParent(FEntity Child, FEntity Parent) override;
    [[nodiscard]] FEntity GetParent(FEntity Entity) const noexcept override;
    void GetChildren(FEntity Parent, std::vector<FEntity>& OutChildren) const override;

    void PropagateTransforms(const FWorldOriginState& Origin, FTaskSystem* Tasks) override;
    void PropagateTransforms(FTaskSystem* Tasks) override;

    void ExtractSnapshotInBox(const FAabb3& RelativeQueryBox,
        std::vector<FSceneSnapshotItem>& OutItems) const override;

    void ExtractSnapshotForEntities(std::span<const FEntity> Candidates,
        std::vector<FSceneSnapshotItem>& OutItems) const override;

    [[nodiscard]] FSceneGraphStats GetStats() const noexcept override;

private:
    static constexpr std::uint32_t KMaxHierarchyDepth = 128;

    void RemoveFromParentChildren(FEntity Child, FEntity OldParent);
    void UpdateSubtreeDepths(FEntity Root, std::uint32_t NewRootDepth);
    void CollectSubtreePostOrder(FEntity Root, std::vector<FEntity>& OutOrder) const;
    void PruneEntityFromIndexes(FEntity Entity);
    void RebuildDepthBuckets();
    void FillSnapshotItem(FEntity Entity, FSceneSnapshotItem& OutItem) const noexcept;

    template <ESpaceDimType Dim>
    void PropagateDimension(const FWorldOriginState& Origin, FTaskSystem* Tasks);

    IECSRegistry*   Registry = nullptr;
    FSceneGraphDesc Desc;

    std::unordered_map<FEntityGuid, FEntity, FEntityGuidHasher> GuidToEntity;
    std::unordered_map<FEntity, FEntityGuid, FEntityHasher>     EntityToGuid;
    std::unordered_map<FEntity, std::vector<FEntity>, FEntityHasher> ChildrenByParent;

    std::uint64_t LifecycleCursor      = 0;
    std::uint64_t PropagationCount     = 0;
    std::uint64_t LastUpdatedNodeCount = 0;
    std::uint32_t CachedMaxDepth       = 0;
};

} // namespace Maho::SceneDetail
