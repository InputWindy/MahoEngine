// Copyright (c) 2026 Maho Engine contributors.
#pragma once

void TestMaterialInputContract()
{
    using E = EMaterialInput;
    using Stage = FMaterialVertexUsage::EStage;
    FMaterialSource Source{.Name="Contract.SharedInputs"};
    Source.Inputs = {{"Pressure",E::Data,0}, {"Tint",E::Color,0}, {"Coords",E::UV,0}, {"Dead",E::Data,31}};
    Source.WorldPositionOffset = "offset.z=GetData(Pressure).x;";
    Source.MaxDisplacement = 1.f;
    Source.Coverage = "alpha*=GetData(Pressure).y;";
    Source.Varyings = {{"Heat",E::Float,"GetData(Pressure).z"}};
    Source.Surface = R"glsl(
        surf.Emissive=GetColor(Tint).rgb*GetVarying(Heat);
        surf.BaseColor=vec3(GetUV(Coords),GetData(Pressure).w);
    )glsl";
    FMaterialSourceError Error;
    // Same program across two mesh layouts. A shared numeric index in distinct
    // semantic families must never cause transport across an unrelated stage.
    for (const auto Slot : {0u, 37u})
    {
        for (auto& Field : Source.Inputs)
            if (Field.Name != "Dead") Field.Channel = Slot;
        const auto Program = CompileMaterialSurface(Source,Error);
        EXPECT(Program && Program->IsValid() && !Program->Find("Dead"));
        const auto* Pressure = Program->Find("Pressure");
        EXPECT(Pressure && Pressure->Type == E::Data && Pressure->Index == Slot
            && Pressure->Position && Pressure->Coverage && Pressure->Vertex && Pressure->Surface);
        FMaterialVertexUsage Usage;
        Usage.Include(*Program);
        EXPECT(Usage.IsValid());
        const std::vector<std::uint32_t> Channels{Slot};
        for (const auto Pass : {Stage::Position,Stage::Coverage,Stage::Vertex,Stage::Surface})
        {
            const auto Inputs = Usage.Channels(Pass);
            EXPECT(Inputs.Data == Channels);
            if (Pass == Stage::Surface)
            {
                EXPECT(Inputs.Colors == Channels);
                EXPECT(Inputs.BaseUV == (Slot == 0) && (Slot ? Inputs.UVs == Channels : Inputs.UVs.empty()));
            }
            else EXPECT(Inputs.Colors.empty() && Inputs.UVs.empty() && !Inputs.BaseUV);
        }
    }
    auto Bad = Source;
    Bad.Coverage = "alpha=GetColor(Pressure).a;";
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Stage=="Coverage" && Error.Field=="Pressure");
    Bad = Source;
    Bad.Surface = "surf.BaseColor=vec3(float(mp.InstanceId));";
    EXPECT(!CompileMaterialSurface(Bad,Error) && Error.Stage=="Surface");
}
