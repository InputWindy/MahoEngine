// Copyright (c) 2026 Maho Engine contributors.
#include <RenderFeature/AnimationSkin.h>

#include <algorithm>
#include <utility>
#include <vector>

namespace Maho::Gameplay
{
namespace
{
class FAnimationSkin final : public ISkeletalPoseSource
{
public:
    explicit FAnimationSkin(const FAnimationFeature& InAnimation) : Animation(InAnimation) {}

    const void* ProducerKey() const noexcept override { return TypeToken<FAnimationFeature>(); }
    const void* InputType() const noexcept override { return TypeToken<FAnimationComponent>(); }

    bool Resolve(const IECSRegistry& Registry, FEntity Entity, FAssetGuid Skeleton,
        const std::shared_ptr<const FSkinPalette>& Previous, FSkeletalMeshProxy& Mesh) override
    {
        if (!Registry.HasComponent<FAnimationComponent>(Entity)) { return true; }
        const auto Sample = Animation.GetSkinSample(Registry, Entity, Skeleton);
        if (!Sample.Instance.IsValid()) { return false; }
        // Runtime ID only. Preserve both handle fields across slot reuse.
        Mesh.Pose = {0x534b494e00000000ULL | Sample.Instance.Index, Sample.Instance.Generation};
        Mesh.PoseRevision = Sample.Revision;
        if (Previous && Previous->Pose == Mesh.Pose && Previous->Revision == Sample.Revision
            && Previous->Skeleton == Skeleton)
        {
            Mesh.Palette = Previous;
            return true;
        }

        Model.resize(Sample.InverseBind.size());
        if (!Animation.CopyPose(Entity, {}, Model)) { return false; }
        auto Palette = std::make_shared<FSkinPalette>();
        Palette->Pose = Mesh.Pose;
        Palette->Revision = Mesh.PoseRevision;
        Palette->Skeleton = Skeleton;
        Palette->Bones.reserve(Model.size());
        for (std::size_t I = 0; I < Model.size(); ++I)
        {
            const auto Skin = Model[I] * Sample.InverseBind[I];
            // Reject singular normal transforms and overflow before publication.
            if (!FAnimSkinSample::IsValidMatrix(Skin)) { return false; }
            std::ranges::copy(Skin.M, Palette->Bones.emplace_back().begin());
        }
        Mesh.Palette = std::move(Palette);
        return true;
    }

private:
    const FAnimationFeature& Animation;
    std::vector<FMat4> Model;
};
} // namespace

std::unique_ptr<ISkeletalPoseSource> MakeAnimationSkin(const FAnimationFeature& Animation)
{
    return std::make_unique<FAnimationSkin>(Animation);
}
} // namespace Maho::Gameplay
