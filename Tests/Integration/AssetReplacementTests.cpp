// Copyright (c) 2026 Maho Engine contributors.
/// @file
/// @brief Build-time replacement test verifying `OVERRIDES Asset=AlternativeAssetProvider` (R1-4).
#include <Asset/IAsset.h>
#include <EntryPoint.h>
#include <Runtime/EngineBase.h>

#include <cstdio>

namespace
{

#define REQUIRE(cond)                                                                              \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            std::fprintf(stderr, "AssetReplacementTests FAILED at %s:%d: %s\n",                    \
                __FILE__, __LINE__, #cond);                                                        \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

class FAssetReplacementApp final : public Maho::FEngineBase
{
protected:
    int OnRun() override
    {
        auto Asset = Maho::GetAssetService();
        REQUIRE(static_cast<bool>(Asset));

        Maho::FAssetRecord Rec{};
        Rec.Guid        = Maho::FAssetGuid::FromPath("/Content/AltTest.masset");
        Rec.AssetType   = Maho::EAssetType::DataAsset;
        Rec.VirtualPath = "/Content/AltTest.masset";
        REQUIRE(Asset->RegisterAssetRecord(Rec));
        auto Conflict = Rec;
        Conflict.Guid = Maho::FAssetGuid::FromPath("/Content/Other.masset");
        Conflict.VirtualPath = "/Content//AltTest.masset";
        REQUIRE(!Asset->RegisterAssetRecord(Conflict));
        REQUIRE(Asset->FindRecordByPath(Conflict.VirtualPath, Conflict) && Conflict.Guid == Rec.Guid);

        bool bCallbackFired = false;
        const Maho::FAssetHandle Handle = Asset->LoadAsync(Rec.Guid, {},
            [&](const Maho::FAssetLoadCompletion& Comp)
            {
                bCallbackFired = (Comp.State == Maho::EAssetLoadState::Ready
                    && Comp.Asset
                    && Comp.Asset->GetHeader().TypeTag == "AlternativeAssetProvider");
            });
        REQUIRE(Handle.IsValid());
        REQUIRE(Asset->PumpCompleted() == 1u);
        REQUIRE(bCallbackFired);
        REQUIRE(Asset->GetAsset(Handle)->GetHeader().TypeTag == "AlternativeAssetProvider");
        REQUIRE(!Asset->TryEvictUnreferenced(Rec.Guid));
        return 0;
    }
};

} // namespace

MAHO_IMPLEMENT_ENGINE(FAssetReplacementApp)
