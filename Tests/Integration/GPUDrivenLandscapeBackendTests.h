// Copyright (c) 2026 Maho Engine contributors.
void LandscapeBindings(const IBackend& Backend)
{
    FData Data;
    constexpr FAssetGuid MapA{8, 1}, MapB{8, 2};
    const FLandscapeBinding First{{Paint, MapA}, Detail}, Second{{Paint, MapB}, Trim};
    const std::array Bindings{First, Second};
    auto A = Place(FLandscapeProxy{Atlas, Paint, MapA, 5, 3}, 1);
    auto B = Place(FLandscapeProxy{Atlas, Paint, MapB, 5, 3}, 2);
    B.Object = 2;
    auto Input = Data.Input(Packet({A, B}));
    Reject(Backend, Input);
    Input.LandscapeBindings = std::span(Bindings).first(1);
    Reject(Backend, Input);
    auto Edited = Bindings;
    Input.LandscapeBindings = Edited;
    Edited[1].Key = First.Key;
    Reject(Backend, Input);
    Edited = Bindings;
    Edited[1].Surface = First.Surface;
    Reject(Backend, Input);
    Edited[1].Surface = FAssetGuid{91, 22};
    Reject(Backend, Input);
    Edited = Bindings;
    Edited[1].Key.Weightmap = {};
    Reject(Backend, Input);

    Edited = Bindings;
    const auto Initial = Build(Backend, Input);
    CHECK(Initial->Batches.size() == 2 && Initial->Candidates.size() == 4);
    for (unsigned I = 0; I < 4; ++I)
    {
        CHECK(Initial->Candidates[I].Draw.MaterialIndex == I / 2);
        CHECK(Initial->Candidates[I].Draw.IndexOffset == Initial->Candidates[I % 2].Draw.IndexOffset);
    }
    // A change in another tile's painted material must not erase this tile's history.
    std::get<FLandscapeProxy>(A.Payload).Weightmap = MapB;
    Input.Snapshot = PublishNext(Initial->Snapshot, {A, B});
    const auto Changed = Build(Backend, Input);
    std::vector<FVertexObjectData> Objects;
    std::vector<std::uint32_t> Previous;
    CHECK(ResolveObjectHistory(*Changed, Initial.get(), Objects, &Previous));
    CHECK(Objects.size() == 2 && Objects[0].Padding[2] && !Objects[1].Padding[2]);
    CHECK(Previous.empty()); // Only skin and spline need prior deformation buffers.
    CHECK(Initial->Candidates[0].Draw.MaterialIndex == 0 && Changed->Candidates[0].Draw.MaterialIndex == 1);
    std::get<FLandscapeProxy>(A.Payload).Weightmap = {};
    std::get<FLandscapeProxy>(A.Payload).Material = Detail;
    Input.Snapshot = Packet({A});
    Reject(Backend, Input);

    // Compare complete publications. Both worlds have identical geometry
    // and LOD windows. Alternate the order to reduce scheduler bias.
    constexpr std::size_t Tiles = 4096;
    auto Make = [&](bool Painted)
    {
        auto Snapshot = Packet({});
        for (std::size_t I = 0; I < Tiles;)
        {
            auto Page = std::make_shared<FRenderProxyPage>();
            for (; I < Tiles && Page->Proxies.size() < FRenderProxyPage::Capacity; ++I)
            {
                auto& Tile = Page->Proxies.emplace_back(B);
                Tile.Object = I + 1;
                std::get<FLandscapeProxy>(Tile.Payload).Weightmap = Painted
                    ? (I & 1 ? MapB : MapA) : FAssetGuid{};
            }
            Snapshot->Pages.push_back(std::move(Page));
        }
        auto In = Data.Input(Snapshot);
        if (Painted) In.LandscapeBindings = Bindings;
        return In;
    };
    const std::array Plans{Make(false), Make(true)};
    std::array<std::vector<double>, 2> Samples;
    const auto GridIndices = Initial->Indices.size();
    for (unsigned Trial = 0; Trial < 22; ++Trial)
    {
        for (unsigned K = 0; K < 2; ++K)
        {
            const auto Index = K ^ (Trial & 1u);
            std::string Error;
            const auto Begin = std::chrono::steady_clock::now();
            const auto S = Backend.Build(Plans[Index], Error);
            const auto End = std::chrono::steady_clock::now();
            CHECK(S && Error.empty() && S->Batches.size() == Tiles && S->Candidates.size() == Tiles * 2
                && S->Indices.size() == GridIndices);
            for (std::size_t I = 0; I < Tiles; ++I)
                CHECK(S->Candidates[I*2].Draw.MaterialIndex == (Index ? I % 2 : 2));
            if (Trial >= 2) Samples[Index].push_back(std::chrono::duration<double, std::milli>(End - Begin).count());
        }
    }
    for (auto& S : Samples) std::sort(S.begin(), S.end());
    std::printf("Landscape %zu tiles indices=%zu candidates=%zu build plain/painted p50_ms=%.3f/%.3f p95_ms=%.3f/%.3f\n",
        Tiles, GridIndices, Tiles*2, (Samples[0][9]+Samples[0][10])*.5, (Samples[1][9]+Samples[1][10])*.5,
        Samples[0][18], Samples[1][18]);
}
