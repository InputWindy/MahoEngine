// Copyright (c) 2026 Maho Engine contributors.
#pragma once

void TestMaterialChannels(FRun& Run)
{
    FQuantizedVertexLayout Layout;
    std::uint64_t Bytes{};
    EXPECT(!Layout.Make(4, 1, false, Layout, Bytes, UINT64_MAX));
    EXPECT(!Layout.Make(4, 1, false, Layout, Bytes, UINT32_MAX-25u));
    EXPECT(Layout.Make(4, 1, true, Layout, Bytes, 8));
    EXPECT(Layout.Channels()==20 && Layout.Tangents==28 && Layout.Bounds==44 && Bytes==200);
    EXPECT(Layout.Make(4, 1, false, Layout, Bytes));
    EXPECT(Layout.Channels()==Layout.Bounds && Bytes==104);

    FMeshAssetMeta Meta;
    Meta.BoundsMin[0]=-.36f; Meta.BoundsMax[0]=.36f;
    Meta.BoundsMin[1]=-.4f; Meta.BoundsMax[1]=.4f;
    Meta.BoundingRadius=.54f;
    Meta.MaterialSlots={{"Tint",Left}};
    Meta.Lods={{0,4,6,0,1.f,{{0,6,0}}}};
    auto SkinMeta=Meta;
    SkinMeta.bIsSkinned=true;
    SkinMeta.SkeletonGuid=Skeleton;
    const std::array Rigid{MakeMesh<FStaticMeshLodPayload>(false)};
    std::array SkinnedData{MakeMesh<FSkinnedMeshLodPayload>(false)};
    for (auto& V : SkinnedData[0].Vertices)
    {
        V.UV0[0]=.5001f;
        V.UV0[1]=-.5001f;
    }
    std::array<FShaderFloat2,4> UVs{{{0,0},{1,0},{1,1},{0,1}}};
    std::array<FShaderFloat4,4> Colors{{{0,0,0,1},{1,0,0,1},{1,0,0,1},{0,0,0,1}}};
    std::array Fields{FVertexChannel::UV(1,UVs), FVertexChannel::Color(0,Colors)};
    std::array<FMeshChannels,2> Extras{{{Fields},{}}};
    const auto One=std::span(Extras).first(1);
    std::array Sources{FMeshSource{Mesh,0,&Meta,Rigid,{},One},
                       FMeshSource{Skinned,0,&SkinMeta,{},SkinnedData,One}};
    std::array<FRenderProxy,3> Objects{};
    FSplineMeshProxy Road{};
    Road.Mesh=Mesh;
    Road.Segment.Start={-.36f,0,0};
    Road.Segment.End={.36f,0,0};
    Road.Segment.StartTangent=Road.Segment.EndTangent={.72f,0,0};
    Objects[0].Payload=FStaticMeshProxy{Mesh};
    Objects[1].Payload=FSkeletalMeshProxy{Skinned};
    Objects[2].Payload=Road;
    const std::array Layers{Static,Skin,Spline};
    for (unsigned I=0; I<Objects.size(); ++I)
    {
        auto& Obj=Objects[I];
        Obj.Object=I+1;
        Obj.VisibilityMask=Layers[I];
        Obj.RelativePosition={0,0,.5f};
        Obj.RelativeWorldAabb={{-.4f,-.4f,.4f},{.4f,.4f,.6f}};
    }
    auto Backend=CreateBackend();
    std::string Error;
    FSceneInput Input{Publish(Objects),Sources,{},{},{},Materials};
    const auto Build=[&]() { return Backend->Build(Input,Error); };
    const auto Authored=Build();
    Input.Snapshot=Publish(std::span(Objects).first(1));
    const std::array BadFields{Fields[0],Fields[0]};
    const std::array<FMeshChannels,1> Unused{{{BadFields}}};
    Sources[1].Channels=Unused;
    EXPECT(!Build());
    Sources[1].Channels=One;
    Input.Snapshot=Publish(Objects);
    EXPECT(Authored && Authored->Vertices.size()==4 && Authored->Channels.EndVertex()==4);
    EXPECT(Authored->SkinChannels.EndVertex()==4 && Authored->SkinChannels.ReadColor(1,0)==Colors[1]);
    EXPECT(Authored->Channels.ReadUV(2,1)==UVs[2]);
    EXPECT(Authored->Channels.Words().size()==8 && Authored->SkinChannels.Words().size()==8);
    // Sparse semantic numbers and leading unpainted geometry consume no payload.
    FVertexChannelStore Sparse;
    const std::array High{FVertexChannel::UV(127,UVs)};
    EXPECT(Sparse.Append(1000000,4,High) && Sparse.Words().size()==4);
    EXPECT(Sparse.ReadUV(1000002,127)==UVs[2] && Sparse.ReadUV(999999,127)==FShaderFloat2{});
    EXPECT(Sparse.ReadUV(1000004,127)==FShaderFloat2{} && Sparse.ReadUV(1000002,126)==FShaderFloat2{});
    EXPECT(!Sparse.Append(1000003,4,High) && !Sparse.Append(UINT32_MAX-1u,4,High));
    FVertexChannelDirectory Directory;
    std::vector<std::uint32_t> Header;
    EXPECT(!Directory.Add(Sparse,0,UINT32_MAX-4u) && Directory.Add(Sparse,1,10));
    EXPECT(!Directory.Add(Sparse) && !Directory.Build(Header,13));
    EXPECT(!Directory.Build(Header,14,UINT32_MAX) && Directory.Build(Header,14));
    EXPECT(Header.size()==10 && Header[0]==1 && Header[1]==10 && Header[2]==1000001 && Header[4]==10);
    FVertexChannelStore Page;
    FVertexChannelDirectory Pages;
    EXPECT(Page.Append(0,4,High));
    for (unsigned I=0; I<2048; ++I) EXPECT(Pages.Add(Page,I*4,I*4));
    EXPECT(Pages.Build(Header,8192) && Header.size()==10 && Header[0]==1 && Header[3]==8192);
    // A gap in either the vertex or payload address prevents coalescing.
    // Repeated metadata still occupies only one four-word record.
    EXPECT(Pages.Add(Page,8193,8192) && Pages.Add(Page,8197,8197));
    EXPECT(Pages.Build(Header,8201) && Header.size()==18 && Header[0]==3
        && Header[5]==0 && Header[9]==0 && Header[13]==0);
    FVertexChannelStore Distinct;
    EXPECT(Distinct.Append(0,4,std::array{FVertexChannel::Color(127,Colors)}));
    EXPECT(Pages.Add(Distinct,8201,8201) && Pages.Build(Header,8205) && Header[0]==4 && Header[17]==4);
    const std::array Duplicate{High[0],High[0]};
    EXPECT(!Sparse.Append(1000004,4,Duplicate) && Sparse.Words().size()==4);
    EXPECT(!FVertexChannelStore::Validate(4,Duplicate) && FVertexChannelStore::Validate(4,High));
    EXPECT(!Sparse.Append(1000004,4,std::array{FVertexChannel::UV(0,UVs)}));
    EXPECT(!Sparse.Append(1000004,4,std::array{FVertexChannel::UV(1,UVs,EVertexChannelFormat::Float4)}));
    EXPECT(Authored->SkinVertices[0].UV0[0]==.5f && Authored->SkinVertices[0].UV0[1]==-.5f);
    EXPECT(SkinnedData[0].Vertices[0].UV0[0]==.5001f);
    SkinnedData[0].Vertices[0].UV0[0]=-65520.f;
    EXPECT(!Build());
    SkinnedData[0].Vertices[0].UV0[0]=.5001f;
    // A single 8-byte pair per vertex is shared by static and spline draws.
    Sources[0].Channels=Extras;
    EXPECT(!Build());
    Sources[0].Channels=One;
    Fields[0]=FVertexChannel::UV(1,std::span(UVs).first(3));
    EXPECT(!Build());
    Fields[0]=FVertexChannel::UV(1,UVs);
    UVs[1][0]=65520;
    EXPECT(!Build());
    UVs[1][0]=1;
    Extras[0].Streams=std::span(Fields).first(1);
    const auto UVOnly=Build();
    constexpr FShaderFloat4 Neutral{1,1,1,1};
    EXPECT(UVOnly && UVOnly->Channels.ReadColor(1,0)==Neutral && UVOnly->Channels.ReadUV(1,1)==UVs[1]);
    EXPECT(UVOnly->Channels.Words().size()==4);
    Extras[0].Streams=std::span(Fields).last(1);
    Fields[1]=FVertexChannel::Color(0,std::span(Colors).first(2));
    EXPECT(!Build());
    Fields[1]=FVertexChannel::Color(0,Colors);
    const auto ColorOnly=Build();
    EXPECT(ColorOnly && ColorOnly->SkinChannels.ReadUV(1,1)==FShaderFloat2{}
        && ColorOnly->SkinChannels.ReadColor(1,0)==Colors[1] && ColorOnly->SkinChannels.Words().size()==4);
    Extras[0].Streams=Fields;
    Colors[0][0]=1.01f;
    EXPECT(!Build());
    Colors[0][0]=NAN;
    EXPECT(!Build());
    Colors[0][0]=0;

    // Six UV sets including UV0, two colors (including signed HDR) and a
    // full-precision payload, deliberately declared out of semantic order.
    std::array<FShaderFloat2,4> UV2{},UV3{},UV4{};
    UV2.fill({.25f,0}); UV3.fill({.5f,0}); UV4.fill({.75f,0});
    std::array<FShaderFloat4,4> HDR{},User{};
    HDR.fill({2,-.5f,.25f,1}); User.fill({-3,.125f,123456.f,1});
    const std::array RichFields{FVertexChannel::UV(5,UVs,EVertexChannelFormat::Float2),
        FVertexChannel::Color(1,HDR,EVertexChannelFormat::Half4), FVertexChannel::UV(4,UV4),
        FVertexChannel::UV(2,UV2), FVertexChannel::UV(3,UV3),
        FVertexChannel::Data(0,User), Fields[1], Fields[0]};
    Extras[0].Streams=RichFields;
    const auto Rich=Build();
    EXPECT(Rich && Rich->Channels.ReadData(1,0)==User[1] && Rich->Channels.ReadUV(2,5)==UVs[2]);
    EXPECT(Rich->SkinChannels.ReadColor(3,1)==HDR[3] && Rich->SkinChannels.ReadUV(3,2)==UV2[3]);
    EXPECT(Rich->Channels.Words().size()==4*13);
    HDR[2][1]=65520.f;
    EXPECT(!Build());
    HDR[2][1]=-.5f;
    User[1][0]=NAN;
    EXPECT(!Build());
    User[1][0]=-3.f;
    Extras[0].Streams=Fields;
    std::array<float,Materials.size()> Padding{};
    Input.MaterialDisplacements=std::span(Padding).first(1);
    EXPECT(!Build());
    Input.MaterialDisplacements=Padding;
    Padding[0]=-.125f;
    EXPECT(!Build());
    Padding[0]=std::numeric_limits<float>::max();
    EXPECT(!Build());
    Padding[0]=.125f;
    const auto Wider=Build();
    EXPECT(Wider && Wider->Candidates.size()==3);
    for (const auto& Draw : Wider->Candidates)
        EXPECT(Draw.HalfSize[0]>=.525f && Draw.HalfSize[1]>=.525f && Draw.HalfSize[2]>=.225f);
    // All LODs of one instance must make the same visibility / LOD choice,
    // even when the largest displacement belongs only to a distant LOD.
    auto Split=Meta;
    Split.MaterialSlots.push_back({"Second",Override});
    Split.Lods.push_back({1,4,6,0,.75f,{{0,6,1}}});
    const std::array SplitData{Rigid[0],Rigid[0]};
    Sources[0]={Mesh,0,&Split,SplitData,{},Extras};
    Padding[2]=.25f;
    const auto Multi=Build();
    EXPECT(Multi && Multi->Candidates.size()==5 && Multi->Channels.EndVertex()==4);
    for (const auto& C : Multi->Candidates)
        EXPECT(C.VisibilityMask==Skin ? C.HalfSize[0]<.6f : C.HalfSize[0]>=.65f);
    // The static proxy opts out. The spline shares its material and mesh
    // but still needs all LODs padded for the largest displacement.
    Objects[0].Intent.Set(ERenderParticipation::VertexDisplacement,false);
    Input.Snapshot=Publish(Objects);
    const auto NoPadding=Build();
    EXPECT(NoPadding && NoPadding->Candidates.size()==Multi->Candidates.size());
    for (const auto& C:NoPadding->Candidates)
    {
        EXPECT(C.Intent.Allows(ERenderParticipation::VertexDisplacement)==(C.VisibilityMask!=Static));
        if (C.VisibilityMask==Static) EXPECT(std::abs(C.HalfSize[0]-.4f)<1.e-6f);
        if (C.VisibilityMask==Spline) EXPECT(C.HalfSize[0]>=.65f);
    }
    Objects[0].Intent.Set(ERenderParticipation::VertexDisplacement,true);
    Input.Snapshot=Publish(Objects);
    Sources[0]={Mesh,0,&Meta,Rigid,{},One};
    Input.MaterialDisplacements={};
    for (auto& Tint : Colors) Tint[1]=1;
    const auto Edited=Build();
    EXPECT(Edited && Edited->Channels.ReadColor(1,0)==Colors[1] && Authored->Channels.ReadColor(1,0)[1]==0);
    Sources[0].Channels=Sources[1].Channels={};
    const auto Plain=Build();
    EXPECT(Plain && Plain->Channels.empty() && Plain->SkinChannels.empty());
    auto AnimatedProxy=FStaticMeshProxy{Mesh};
    EXPECT(AnimatedProxy.OverrideMaterials.SetMaterial(0,Override));
    Objects[0].Payload=AnimatedProxy;
    Input.Snapshot=Publish(Objects);
    Padding.fill(0);
    Padding[2]=.25f;
    Input.MaterialDisplacements=Padding;
    const auto Animated=Build();
    EXPECT(Animated && Animated->MaterialDisplacements[2]==.25f);

    auto& Host=Run.Assets;
    auto& Renderer=Host.Renderer;
    std::vector<FSurface> Surfaces;
    for (const auto Id : Materials)
    {
        auto& S=Surfaces.emplace_back();
        S.Material=Id;
        S.Model=ESurfaceModel::Unlit;
        S.Program.Body=R"glsl(
            float valid = step(0.01,abs(GetUVDx(1).x)) * step(0.01,abs(GetUVDy(1).y));
            surf.BaseColor = vec3(step(0.5,GetUV(1).x),max(GetColor(0).g,step(0.50005,mp.UV0.x)),
                step(0.5,GetColor(0).r) * valid * step(0.5,mp.Time));
            if (abs(GetUV(2).x-.25)<.001 && abs(GetUV(3).x-.5)<.001 && abs(GetUV(4).x-.75)<.001
                && abs(GetColor(1).y+.5)<.001 && GetColor(1).x>1.99 && GetData(0).x< -2.99
                && GetData(0).z>123450.0 && abs(GetUVDx(5).x)>.01 && abs(GetUVDy(5).y)>.01)
                surf.BaseColor.g=step(.5,GetUV(5).x);
        )glsl";
        if (Id==Ground)
            S.Program.Body=R"glsl(
                float linearU=(mp.WorldPos.x+0.375)/0.75;
                surf.BaseColor=vec3(step(0.00004,linearU-mp.UV0.x),0.0,0.0);
            )glsl";
        if (Id==Override)
        {
            S.Program.Silhouette.WorldPositionOffset=
                "offset.x = time * 0.25 * step(1.5,GetColor(1).x) * step(0.5,GetData(0).w) * step(0.7,GetUV(4).x);";
            S.Program.Silhouette.MaxDisplacement=.25f;
        }
    }
    FGeometry Geometry(std::move(Surfaces));
    FCountProbe Counts;
    FAssets Owned{Host.Device,Renderer};
    FRun::FScopedObserver Observer(Run,Geometry);
    Owned.Attach(Geometry,Counts);
    WaitForPrograms(Geometry,*Renderer.GetMaterial());
    FVisibility Visibility{};
    auto& View=Run.View;
    View={};
    View.MaterialTime=1;
    const auto Draw=[&](std::uint32_t Mask, bool Resolve, FPixel A, FPixel B)
    {
        View.Visibility=Resolve ? &Visibility : nullptr;
        const auto G=Run.Enqueue(Mask,1,0);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(G.Slot);
        Run.Pixel(-.18f,A);
        Run.Pixel(.18f,B);
        return G.Slot;
    };
    constexpr FPixel Black{0,0,0,255}, Magenta{255,0,255,255}, White{255,255,255,255};
    View.Scene=Plain;
    Draw(Static,true,Green,Green);
    const auto BaseBytes=Counts.DeviceResidentBytes;
    View.Scene=Authored;
    Draw(Static,false,Black,Magenta);
    // Two sparse tables, each with header(2), one range(4), stride/count(2),
    // two semantic descriptors(4) and four two-word rows(8).
    constexpr std::size_t ExtraBytes=2*(2+4+2+4+8)*sizeof(std::uint32_t);
    EXPECT(Counts.DeviceResidentBytes==BaseBytes+ExtraBytes);
    const auto Direct=Run.Pixels;
    Draw(Static,true,Black,Magenta);
    EXPECT(Run.Pixels==Direct && !Counts.DeviceCopyBytes);
    Visibility.bShadeBinning=true;
    Draw(Static,true,Black,Magenta);
    EXPECT(Run.Pixels==Direct);
    View.MaterialTime=0;
    Draw(Static,true,Black,Red);
    View.MaterialTime=1;
    Draw(Spline,false,Black,Magenta);
    Draw(Skin,false,Black,Magenta);
    View.Scene=Rich;
    Draw(Static,false,Black,White);
    const auto RichPixels=Run.Pixels;
    Draw(Static,true,Black,White);
    EXPECT(Run.Pixels==RichPixels && !Counts.DeviceCopyBytes);
    Draw(Spline,false,Black,White);
    Draw(Skin,false,Black,White);
    View.Scene=UVOnly;
    Draw(Static,true,Cyan,White);
    Draw(Skin,false,Cyan,White);
    View.Scene=ColorOnly;
    Draw(Static,true,Black,Black);
    Draw(Skin,false,Black,Black);
    View.Scene=Edited;
    Draw(Skin,false,Green,White);
    Draw(Static,true,Green,White);
    View.Scene=Plain;
    Draw(Skin,false,Green,Green);
    Draw(Static,true,Green,Green);
    EXPECT(Counts.DeviceResidentBytes==BaseBytes && !Counts.DeviceCopyBytes);

    // A projected half extent of 0.65 includes the full 0.25 envelope.
    // Selection must agree between direct and replacement-tree culling on
    // both sides of 0.75. Adding that envelope twice would choose LOD 0.
    FVirtualTree Replacement;
    FVirtualGeometry CutLOD;
    const std::uint32_t Resident=0;
    EXPECT(BuildVirtualTree(*Multi,Replacement,Error) && Replacement.Parents.size()==1);
    EXPECT(PrepareVirtualGeometry(*Multi,Replacement,{&Resident,1},1008,CutLOD,Error));
    View.MaterialTime=0;
    for (const bool Virtual : {false,true})
    {
        View.Scene=Virtual ? CutLOD.Scene : Multi;
        View.VirtualGeometry=Virtual ? &CutLOD : nullptr;
        View.LodScale=1.14f;
        Draw(Static,false,Green,Green);
        View.LodScale=1.16f;
        Draw(Static,false,Black,Red);
    }
    FVirtualTree TightTree;
    FVirtualGeometry TightLOD;
    EXPECT(BuildVirtualTree(*NoPadding,TightTree,Error) && TightTree.Parents.size()==1);
    EXPECT(PrepareVirtualGeometry(*NoPadding,TightTree,{&Resident,1},1010,TightLOD,Error));
    for (const bool Virtual : {false,true})
    {
        View.Scene=Virtual ? TightLOD.Scene : NoPadding;
        View.VirtualGeometry=Virtual ? &TightLOD : nullptr;
        View.LodScale=1.84f; // .4 * 1.84 < .75
        Draw(Static,false,Green,Green);
        View.LodScale=1.92f;
        Draw(Static,false,Black,Red);
    }
    View.LodScale=1;

    // A real NMC3 page may introduce attributes on a base scene which had
    // none. Both full and streamed publication must use the new data, while
    // the ordinary draws still see neutral defaults.
    const std::array<FVec3,4> Positions{{{-.36f,-.4f,0},{.36f,-.4f,0},{.36f,.4f,0},{-.36f,.4f,0}}};
    const std::array<float,8> SecondUV{0,0,1,0,1,1,0,1};
    const std::array<float,16> Ramp{0,0,0,1,1,0,0,1,1,0,0,1,0,0,0,1};
    const std::array<float,16> Custom{-3,.125f,123456,1,-3,.125f,123456,1,-3,.125f,123456,1,-3,.125f,123456,1};
    const std::array<FNanoAttributeStreamView,3> Streams{{
        {ENanoAttributeType::UV1,ENanoInterpolationType::Linear,2,SecondUV},
        {ENanoAttributeType::Color,ENanoInterpolationType::Linear,4,Ramp},
        {ENanoAttributeType::Custom0,ENanoInterpolationType::Linear,4,Custom}}};
    const FNanoMeshBuildInput Patch{Positions,{},{},Rigid[0].Indices,"ChannelQuad",Streams};
    FNanoMeshBuildOptions Options{};
    Options.MaxLodLevels=1;
    const auto Cook=CreateNanoMeshBuilder();
    FNanoMeshAsset Built, Decoded;
    std::vector<std::byte> NMC;
    EXPECT(Cook && Cook->BuildClusterHierarchy(Patch,Options,Built));
    EXPECT(FNanoMeshCodec::Encode(Built,NMC) && FNanoMeshCodec::Decode(NMC,Decoded));
    std::uint32_t Anchor=KVirtualRoot;
    for (std::uint32_t I=0; I<Animated->Candidates.size(); ++I)
        if (Animated->Candidates[I].VisibilityMask==Static) Anchor=I;
    const auto* Second=Decoded.FindAttribute(ENanoAttributeType::UV1);
    EXPECT(Second && Decoded.Positions.size()==4 && Second->Data.size()==8);
    std::array<FShaderFloat2,4> DecodedUV{};
    for (std::size_t I=0; I<4; ++I) DecodedUV[I]={Second->Data[2*I], Second->Data[2*I+1]};
    auto CookedFields=RichFields;
    CookedFields[0]=FVertexChannel::UV(5,DecodedUV,EVertexChannelFormat::Float2);
    auto Extra=std::make_shared<FVertexChannelStore>();
    EXPECT(Extra->Append(0,4,std::span(CookedFields).first(5)));
    const FNanoSection Bind{Anchor,&Decoded,0.f,false,Extra};
    FScene Expanded;
    FVirtualTree Tree;
    FVirtualGeometry Whole, Streamed;
    auto DuplicateExtra=std::make_shared<FVertexChannelStore>();
    EXPECT(DuplicateExtra->Append(0,4,Fields));
    const FNanoSection InvalidBind{Anchor,&Decoded,0.f,false,DuplicateExtra};
    EXPECT(!BuildNanoMeshTree(*Animated,{&InvalidBind,1},Expanded,Tree,Error));
    EXPECT(BuildNanoMeshTree(*Animated,{&Bind,1},Expanded,Tree,Error));
    EXPECT(PrepareVirtualGeometry(Expanded,Tree,{},1009,Whole,Error));
    auto Spatial=GetService<ISpatialAccelService>();
    EXPECT(Spatial);
    const auto CheckMovement=[&](const FVirtualGeometry& Cut, bool Streaming)
    {
        View.Scene=Cut.Scene;
        View.VirtualGeometry=&Cut;
        View.Hierarchy=BuildHierarchy(View.Scene,*Spatial);
        EXPECT(View.Hierarchy && View.Scene->MaterialDisplacements[2]==.25f);
        // Unlike immutable geometry, streaming cuts have a separate
        // allocation in each flight slot. Warm every slot at time zero.
        const auto Slots=Renderer.GetRDG()->GetSlotCount();
        std::vector<bool> Warmed(Slots);
        View.MaterialTime=0;
        for (std::size_t I=0; I<Slots; ++I)
        {
            const auto Slot=Draw(Static,true,Black,Yellow);
            EXPECT(Slot<Slots && !Warmed[Slot]);
            Warmed[Slot]=true;
            if (Streaming) EXPECT(Counts.GeometryUploadWindows==1 && Counts.DeviceCopyBytes);
        }
        View.MaterialTime=1;
        std::vector<std::byte> Resolved;
        for (std::size_t I=0; I<Slots; ++I)
        {
            const auto Slot=Draw(Static,true,Clear,Black);
            EXPECT(Slot<Slots && Warmed[Slot]);
            Warmed[Slot]=false;
            EXPECT(!Counts.DeviceCopyBytes && !Counts.GeometryUploadWindows && !Counts.ResidentBuffersCreated
                && !Counts.EncodedVertices && !Counts.VertexUploadBytes && !Counts.IndexUploadBytes);
            Run.Pixel(.5f,White);
            if (I==0) Resolved=Run.Pixels;
            else EXPECT(Run.Pixels==Resolved);
        }
        Draw(Static,false,Clear,Black);
        EXPECT(Run.Pixels==Resolved && !Counts.DeviceCopyBytes);
        // Before displacement the entire cluster is left of the viewport.
        // The rightmost strip must survive the BVH, node and cluster tests.
        View.Visibility=&Visibility;
        const auto G=Run.Enqueue(Static,1,-1.5f);
        EXPECT(Renderer.WaitForSubmissions() && G.GetStatus()==ERDGSubmitStatus::Accepted);
        Run.Read(G.Slot);
        Run.Pixel(-.95f,White);
        Run.Pixel(-.8f,Clear);
        Draw(Spline,false,Green,Green);
        View.Hierarchy={};
    };
    CheckMovement(Whole,false);

    auto Files=GetService<IVirtualFileSystem>();
    EXPECT(Files);
    const auto Mount=Files->MountMemory("/NanoColors");
    const FVirtualFile File{Anchor,"/NanoColors/Patch",0,NMC.size(),0.f,false,Extra};
    EXPECT(Mount.IsValid() && Files->WriteFile(File.Path,NMC));
    FVirtualStreaming Stream;
    FVirtualStreamStats Stats{};
    const auto Opening=Stream.Open(Run.Tasks,GetService<IVirtualFileSystem>(),Animated,{&File,1},1010);
    EXPECT(Opening.IsValid());
    Run.Tasks.Wait(Opening);
    EXPECT(Stream.Poll(Streamed,Stats,Error)==EVirtualStreamStatus::Published);
    EXPECT(Stats.PinnedBytes==Decoded.Positions.size()*(16u+13u*4u)+Decoded.Indices.size()*4u);
    EXPECT(Files->Unmount(Mount));
    CheckMovement(Streamed,true);

    // UVs of the inner grid vertices are 1/3 and 2/3. Their half2 values
    // sit below the ideal affine UV by more than 4e-5 at both probes.
    auto& Image=Owned.HeightImage;
    Image.Desc={4,2,1,ERHIFormat::R8G8B8A8_UNorm,
                ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst,"Test.NonDyadicUV"};
    Image.Texture=Host.Device.CreateTexture(Image.Desc);
    const std::array<FPixel,8> Flat{};
    EXPECT(Image.Texture.IsValid() && Host.Device.UploadTextureBlocking(Image.Texture,std::as_bytes(std::span(Flat))));
    FRenderProxy Terrain=Objects[0];
    Terrain.VisibilityMask=Landscape;
    Terrain.Payload=FLandscapeProxy{Height,Ground,{},3,1};
    Terrain.RelativePosition={-.375f,-.4f,.5f};
    const FHeightSource Tile{Height,4,2,0,0,{.25f,.8f},1,0,{}};
    View={};
    View.Scene=Backend->Build({Publish({&Terrain,1}),{},{},{},{&Tile,1},Materials},Error);
    EXPECT(View.Scene);
    View.Heights={&Image,1};
    Draw(Landscape,false,Red,Red);

    View={};
    EXPECT(Owned.Release());
    std::printf("GPUDriven 6 UV, 2 color, float4 direct, resolve, bins, skin, spline, land, NMC3 WPO streaming"
                " extra bytes=%zu animation_copy_bytes=0\n",
                ExtraBytes);
}
