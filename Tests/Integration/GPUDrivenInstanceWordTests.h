// Copyright (c) 2026 Maho Engine contributors.
#pragma once

// One mesh and one material row, with the candidate order deliberately
// opposite to the object order. A material-row or draw-index lookup fails.
void TestRigidInstanceWord(FRun& Run)
{
    FMaterialSource Source{.Name="Test.InstanceWord"};
    FMaterialSourceError Error;
    Source.WorldPositionOffset="offset.x=float(GetInstanceWord());";
    Source.MaxDisplacement=1;
    EXPECT(!CompileMaterialSurface(Source,Error) && Error.Stage=="Position");
    Source.WorldPositionOffset={};
    Source.MaxDisplacement=0;
    Source.Varyings={{"InstanceValue",EMaterialInput::Float,"float(GetInstanceWord())"}};
    Source.Surface="surf.BaseColor.r=GetVarying(InstanceValue);";
    EXPECT(!CompileMaterialSurface(Source,Error) && Error.Stage=="Vertex");
    Source.Varyings={};
    Source.Surface="surf.BaseColor=unpackUnorm4x8(GetInstanceWord(1)).rgb;";
    EXPECT(!CompileMaterialSurface(Source,Error));
    Source.Surface="surf.BaseColor=unpackUnorm4x8(GetInstanceWord()).rgb;";
    std::vector<FSurface> Rows;
    for (const auto Id : Materials)
    {
        auto& Surface=Rows.emplace_back();
        Surface.Material=Id;
        Surface.Model=ESurfaceModel::Unlit;
        Surface.Blend=Id==Right ? ESurfaceBlend::Masked : Id==Override ? ESurfaceBlend::Translucent : ESurfaceBlend::Opaque;
        if (Id==Override) Surface.Color.W=.5f;
        Source.Coverage=Id==Right ? "alpha*=unpackUnorm4x8(GetInstanceWord()).a;" : "";
        const auto Program=CompileMaterialSurface(Source,Error);
        EXPECT(Program && Program->IsValid() && Program->Inputs().InstanceWord);
        EXPECT(Program->Silhouette.Inputs().InstanceWord==(Id==Right));
        Surface.Program=*Program;
    }

    auto& Renderer=Run.Assets.Renderer;
    auto& Device=Run.Assets.Device;
    FGeometry Geometry(std::move(Rows));
    FCountProbe Counts;
    FAssets Owned{Device,Renderer};
    Owned.Attach(Geometry,Counts);
    WaitForPrograms(Geometry,*Renderer.GetMaterial());
    FDepthViews Depth;
    Depth.Mode=FDepthViews::ECase::Whole;
    Depth.LightMain=false;
    FReadDepthAtlas Reader;
    struct FScoped
    {
        FRenderer& Owner;
        IRenderFeature& Stage;
        FScoped(FRenderer& R, IRenderFeature& F) : Owner(R), Stage(F) { EXPECT(R.AttachExternalFeature(&F)); }
        ~FScoped() { if (!Owner.DetachExternalFeature(&Stage)) Owner.Shutdown(); }
    } Capture(Renderer,Depth), Inspect(Renderer,Reader);
    auto& View=Run.View;
    View={};
    View.Scene=BuildScene(EScene::Fixed);
    View.Heights={&Run.Assets.HeightImage,1};
    const auto Id=Run.Tasks.Frame()+1;
    EXPECT(Run.Tasks.Advance(Id).Frame==Id);
    EXPECT(!Renderer.RenderFrame(Run.Tasks,{.UserFrameData=&View}));

    FMeshAssetMeta Meta;
    Meta.BoundsMin[0]=Meta.BoundsMin[1]=-.25f;
    Meta.BoundsMax[0]=Meta.BoundsMax[1]=.25f;
    Meta.BoundingRadius=.36f;
    Meta.MaterialSlots={{"Shared",Left}};
    Meta.Lods={{0,4,6,0,1.f,{{0,6,0}}}};
    auto Quad=MakeMesh<FStaticMeshLodPayload>(false);
    for (auto& Vertex : Quad.Vertices)
        for (unsigned Axis=0; Axis<2; ++Axis) Vertex.Position[Axis]=Vertex.Position[Axis]<0 ? -.25f : .25f;
    const FMeshSource GeometrySource{Mesh,0,&Meta,{&Quad,1},{}};
    std::array<FMeshInstance,2> Items{};
    Items[0].LocalTransform.Position.X=-.5;
    Items[1].LocalTransform.Position.X=.5;
    const FMeshInstanceStreamView Stream{InstanceStreamId,1,Items};
    FRenderProxy Group{};
    Group.Object=1;
    Group.RelativePosition.Z=.5f;
    Group.RelativeWorldAabb={{-.75f,-.25f,.5f},{.75f,.25f,.5f}};
    Group.Payload=FInstancedStaticMeshProxy{Mesh,{}, {InstanceStreamId,0,2,1}};
    const auto Backend=CreateBackend();
    EXPECT(Backend);
    std::string Diagnostic;
    const auto Base=Backend->Build({Publish({&Group,1}),{&GeometrySource,1},{&Stream,1},{},{},Materials},Diagnostic);
    EXPECT(Base && Base->Objects.size()==2 && Base->Candidates.size()==2 && Base->Vertices.size()==4);
    FVisibility Visibility{};
    std::vector<float> Z(Side*Side);
    for (const auto Row : {0u,1u,2u})
    for (bool Swap : {false,true})
    {
        auto Packet=std::make_shared<FScene>(*Base);
        auto& Draws=Packet->Candidates.Edit();
        std::swap(Draws[0],Draws[1]);
        for (auto& Draw : Draws) Draw.Draw.MaterialIndex=Row;
        auto& Objects=Packet->Objects.Edit();
        FRigidInstanceWord::Set(Objects[Swap],0xff0000ffu);
        FRigidInstanceWord::Set(Objects[!Swap],0x0000ff00u);
        View.Scene=Packet;
        for (bool Resolve : {false,true})
        {
            View.Visibility=Resolve ? &Visibility : nullptr;
            Reader.Visited=false;
            const auto Job=Run.Enqueue(Instances,1,0);
            EXPECT(Reader.Visited && Renderer.WaitForSubmissions() && Job.GetStatus()==ERDGSubmitStatus::Accepted);
            // Only opaque rigid draws should actually produce a visibility buffer.
            EXPECT(Counts.HasVisibility==(Resolve && Row==0));
            Run.Read(Job.Slot);
            EXPECT(Device.ReadbackBuffer(Reader.Buffer,std::as_writable_bytes(std::span(Z))));
            for (unsigned I=0; I<Side*Side; ++I)
            {
                const auto X=I%Side, Y=I/Side;
                const bool IsRed=(X>=64)==Swap;
                const bool Visible=Y>=48 && Y<80 && X%64>=16 && X%64<48 && (Row!=1 || IsRed);
                const FPixel Value=!Visible ? Clear : Row!=2 ? (IsRed ? Red : Green)
                    : IsRed ? FPixel{128,0,0,128} : FPixel{0,128,0,128};
                const float ExpectedDepth=Visible && Row!=2 ? .5f : 0.f;
                EXPECT(std::abs(Z[I]-ExpectedDepth)<1.e-5f);
                for (unsigned Channel=0; Channel<4; ++Channel)
                    EXPECT(std::abs(std::to_integer<int>(Run.Pixels[4*I+Channel])-Value[Channel])<=1);
            }
        }
    }
    EXPECT(!FRigidInstanceWord::Get(Base->Objects[0]) && !FRigidInstanceWord::Get(Base->Objects[1]));
    View={};
    std::printf("GPUDriven shared row, two object words, swapped, colour and depth pixels=%u\n",12*Side*Side);
}
