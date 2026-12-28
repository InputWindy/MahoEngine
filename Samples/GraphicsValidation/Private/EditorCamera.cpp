// Copyright (c) 2026 Maho Engine contributors.
#include "EditorCamera.h"
#include "Scene.h"

#include <GameplayFramework/GameplayFramework.h>
#include <RenderComponent/RenderComponents.h>
#include <SceneComponent/SceneComponents.h>
#include <Script/IScript.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Maho::GraphicsValidation
{
namespace
{
using Gameplay::FCameraComponent;
using FValue = FScriptValue;

template<class T>
T Checked(TScriptResult<T> Result)
{
    if (!Result) throw std::runtime_error("EditorCamera.lua: " + Result.Error.Message);
    return std::move(Result.Value);
}

// A project feature in a single-driver world. VM references and the service
// lease stay here, never in ECS or an in-flight render graph.
class FCameraControl final : public IGameplayFeature
{
    TServiceLease<IScriptRuntime> Script;
    std::unique_ptr<IScriptVM> VM;

    static FWorldTransform3DComponent Pose(const FValue& Value)
    {
        const auto* Row = Value.TryGetArray();
        Require(Row && Row->size()==5, "EditorCamera.lua must return x, y, z, yaw, pitch");
        for (const auto& V : *Row)
            Require(V.IsNumber() && std::abs(V.AsDouble()) <= std::numeric_limits<float>::max(),
                "EditorCamera.lua returned an invalid pose");
        FWorldTransform3DComponent Result;
        Result.Absolute.Position = {(*Row)[0].AsDouble(),(*Row)[1].AsDouble(),(*Row)[2].AsDouble()};
        Result.RelativePosition = Result.Absolute.Position.ToFloat();
        // Positive script yaw means turn right from -Z. The right-handed
        // transform uses a negative rotation around the global Y axis.
        Result.Absolute.Rotation = FQuat::FromEulerXYZ({float((*Row)[4].AsDouble()),
            -float((*Row)[3].AsDouble()),0}).Normalized();
        return Result;
    }

public:
    FEntity Entity{};
    std::string Error;

    std::string_view GetName() const noexcept override { return "EditorCamera"; }

    bool OnAttach(const FGameplayContext& Context) override
    {
        auto Runtime = GetScriptRuntime(*Context.Services);
        if (!Runtime) return false;
        Entity = Context.Registry->CreateEntity(FCameraComponent{},FWorldTransform3DComponent{},FCameraInput{});
        if (!Entity.IsValid()) return false;
        Script = std::move(Runtime);
        return true;
    }

    void Load(std::string_view Source)
    {
        FScriptVMDesc Desc;
        Desc.Name = "EditorCamera";
        Desc.MaxMemoryBytes = 4u * 1024u * 1024u;
        Desc.MaxInstructionsPerCall = 100000;
        VM = Checked(Script->CreateVM(Desc));
        Require(bool(VM),"EditorCamera VM creation failed");
        Checked(VM->ExecuteSource(Source,"EditorCamera.lua"));
    }

    void Adopt(IECSRegistry& Registry, const FCamera& Lens)
    {
        const auto& P = Lens.VP;
        // Column-major perspective: W is the authored viewing direction,
        // and the norm of the Y row is cot(vertical field of view / 2).
        const float Focal = std::hypot(P[1],P[5],P[9]);
        Require(std::abs(std::hypot(P[3],P[7],P[11])-1.f)<.001f && Focal>0 && std::isfinite(Focal)
            && Lens.Near>0 && Lens.Far>Lens.Near && std::isfinite(Lens.Far),"Invalid island camera");
        auto* Camera = Registry.GetComponent<FCameraComponent>(Entity);
        auto* Transform = Registry.GetComponent<FWorldTransform3DComponent>(Entity);
        Require(Camera && Transform,"Editor camera entity missing");
        *Transform = Pose(Checked(VM->CallFunction("EditorCamera","adopt",{
            FValue::MakeDouble(Lens.Eye[0]), FValue::MakeDouble(Lens.Eye[1]), FValue::MakeDouble(Lens.Eye[2]),
            FValue::MakeDouble(P[3]), FValue::MakeDouble(P[7]), FValue::MakeDouble(P[11])})));
        Camera->Proxy.Projection = Gameplay::ECameraProjection::Perspective;
        Camera->Proxy.VerticalFovRad = 2.f * std::atan(1.f/Focal);
        Camera->Proxy.NearPlane = Lens.Near;
        Camera->Proxy.FarPlane = Lens.Far;
    }

    void OnTick(const FGameplayTickContext& Context) override
    {
        const auto* Input = Context.Registry->GetComponentConst<FCameraInput>(Entity);
        auto* Transform = Context.Registry->GetComponent<FWorldTransform3DComponent>(Entity);
        if (!Input || !Transform) return Context.Fail();
        const auto& P = Transform->Absolute.Position;
        try
        {
            *Transform = Pose(Checked(VM->CallFunction("EditorCamera","tick",{
                FValue::MakeDouble(Context.StepDeltaTime),
                FValue::MakeDouble(P.X), FValue::MakeDouble(P.Y), FValue::MakeDouble(P.Z),
                FValue::MakeDouble(Input->Forward), FValue::MakeDouble(Input->Right), FValue::MakeDouble(Input->Up),
                FValue::MakeDouble(Input->MouseX), FValue::MakeDouble(Input->MouseY), FValue::MakeDouble(Input->Wheel),
                FValue::MakeBool(Input->Fast), FValue::MakeBool(Input->Slow), FValue::MakeBool(Input->Reset)})));
        }
        catch (const std::exception& E)
        {
            Error = E.what();
            Context.Fail();
        }
    }

    void OnDetach(const FGameplayContext&) noexcept override
    {
        VM.reset();
        Script.Reset();
    }
};
} // namespace

struct FEditorCamera::FSession
{
    // The externally attached feature outlives its gameplay world.
    FCameraControl Controller;
    TGameplayFramework<ESpaceDimType::Space3D> Game;
    std::uint64_t Frame{};
    float Aspect{};
    FCamera Snapshot;

    void Extract()
    {
        const auto& Registry = Game.GetRegistry();
        const auto* Camera = Registry.GetComponent<FCameraComponent>(Controller.Entity);
        const auto* Pose = Registry.GetComponent<FWorldTransform3DComponent>(Controller.Entity);
        Require(Camera && Pose,"Editor camera extraction failed");
        const auto& Lens = Camera->Proxy;
        const auto Eye = Pose->RelativePosition;
        const auto View = Pose->Absolute.Rotation.Conjugate().ToMat4() * FMat4::Translation(-Eye);
        const auto Projection = FMat4::Perspective(Lens.VerticalFovRad,Aspect,Lens.NearPlane,Lens.FarPlane,
            EClipDepthRangeType::ReverseZeroToOne,EClipYOrientationType::YDown);
        const auto VP = Projection * View;
        Require(std::ranges::all_of(VP.M,[](float X){return std::isfinite(X);}),"Non-finite camera projection");
        Snapshot.Eye = {Eye.X, Eye.Y, Eye.Z};
        Snapshot.Near = Lens.NearPlane;
        Snapshot.Far = Lens.FarPlane;
        std::ranges::copy(VP.M,Snapshot.VP.begin());
    }

    void Adopt(const FCamera& Lens)
    {
        Controller.Adopt(Game.GetRegistry(),Lens);
        Snapshot.Id = Lens.Id;
        Snapshot.Name = Lens.Name;
        Extract();
    }
};

FEditorCamera::FEditorCamera() = default;
FEditorCamera::~FEditorCamera() = default;

void FEditorCamera::Spawn(const FCamera& Lens, std::string_view LuaSource, float Aspect)
{
    Require(Aspect>0 && std::isfinite(Aspect),"Invalid editor camera aspect");
    auto Next = std::make_unique<FSession>();
    Next->Aspect = Aspect;
    Require(Next->Game.AttachExternalFeature(&Next->Controller) && Next->Game.Initialize({"IslandPreview"}),
        "Editor camera needs ECS and Script");
    Next->Controller.Load(LuaSource);
    Next->Adopt(Lens);
    State = std::move(Next);
}

void FEditorCamera::SetAspect(float Aspect)
{
    Require(State && Aspect>0 && std::isfinite(Aspect),"Invalid editor camera aspect");
    State->Aspect=Aspect;
    State->Extract();
}

void FEditorCamera::ResetLens(const FCamera& Lens)
{
    Require(bool(State),"Editor camera has not spawned");
    State->Adopt(Lens);
}

const FCamera& FEditorCamera::Tick(const FCameraInput& Input, double Seconds)
{
    Require(bool(State),"Editor camera has not spawned");
    Require(Seconds>=0 && std::isfinite(Seconds) && std::isfinite(Input.Forward) && std::isfinite(Input.Right)
        && std::isfinite(Input.Up) && std::isfinite(Input.MouseX) && std::isfinite(Input.MouseY)
        && std::isfinite(Input.Wheel),"Invalid editor camera input");
    auto* Controls = State->Game.GetRegistry().GetComponent<FCameraInput>(State->Controller.Entity);
    Require(Controls!=nullptr,"Editor camera input missing");
    *Controls = Input;
    if (State->Game.Tick({.FrameNumber=++State->Frame,.DeltaTime=Seconds})!=EGameplayTickResult::Success)
        throw std::runtime_error(State->Controller.Error.empty() ? "Camera tick failed" : State->Controller.Error);
    State->Extract();
    return State->Snapshot;
}

const FCamera& FEditorCamera::View() const
{
    Require(bool(State),"Editor camera has not spawned");
    return State->Snapshot;
}
} // namespace Maho::GraphicsValidation
