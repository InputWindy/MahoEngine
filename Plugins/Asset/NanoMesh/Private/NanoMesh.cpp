// Adapted from Maho2 NanoMesh (73e19235e358), copyright (c) 2026 InputWindy.
// MIT license, see LICENSE.Maho2.txt.
#include <NanoMesh/INanoMesh.h>
#include <NanoMesh/NanoMeshCodec.h>
#include "NanoMeshBuilder.h"

namespace Maho
{
namespace
{
class FDefaultNanoMeshBuilder final : public INanoMeshBuilder
{
public:
    bool BuildClusterHierarchy(const FNanoMeshBuildInput& Input, const FNanoMeshBuildOptions& Options,
                               FNanoMeshAsset& OutAsset) const override
    {
        NanoMeshBuilder::FClusterLodBuilder Builder;
        FNanoMeshAsset Pending;
        if (!Builder.Build(Input, Options, Pending))
        {
            OutAsset.Clear();
            return false;
        }
        OutAsset = std::move(Pending);
        return true;
    }

    void SelectCut(const FNanoMeshAsset& Asset, float ErrorThreshold,
                   std::vector<std::uint32_t>& OutClusterIndices) const override
    {
        NanoMeshBuilder::SelectCut(Asset, ErrorThreshold, OutClusterIndices);
    }
};
} // namespace

std::unique_ptr<INanoMeshBuilder> CreateNanoMeshBuilder()
{
    return std::make_unique<FDefaultNanoMeshBuilder>();
}
} // namespace Maho
