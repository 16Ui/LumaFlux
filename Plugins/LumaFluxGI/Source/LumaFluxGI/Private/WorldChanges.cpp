#include "WorldChanges.h"
#include "LFBridge.h"
#include "LFMetrics.h"
#include "DrawDebugHelpers.h"
#include "DynamicRHI.h"
#include "SceneView.h"
#include "SceneInterface.h"
#include "EngineUtils.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "Components/MeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include <atomic>
#include "Components/DirectionalLightComponent.h"
#include "Components/SpotLightComponent.h"
#include "Components/RectLightComponent.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformMisc.h"

namespace
{
TAutoConsoleVariable<int32> Profile(TEXT("r.LumaFluxGI.Profile"),1,TEXT("0 stock budget, 1 fast, 2 balanced, 3 economy"));
TAutoConsoleVariable<int32> EditorEnabled(TEXT("r.LumaFluxGI.Enabled"),1,TEXT("Matched editor: enable LumaFlux view flags at native budget"));
TAutoConsoleVariable<int32> ProbeReuse(TEXT("r.LumaFluxGI.ProbeReuse"),1,TEXT("Matched editor: allow P7 receiver history for gradual point lights (0 = strict P6)"));
bool IsMatchedEditor()
{
    static const bool Active=GIsEditor && FParse::Param(FCommandLine::Get(),TEXT("LFEditorMatched")) &&
        FParse::Param(FCommandLine::Get(),TEXT("LFPanel")) && !FParse::Param(FCommandLine::Get(),TEXT("LFStress"));
    return Active;
}
TAutoConsoleVariable<int32> ShowDirty(TEXT("r.LumaFluxGI.ShowDirty"),0,TEXT("Draw dirty bounds"));
TAutoConsoleVariable<int32> Diagnostics(TEXT("r.LumaFluxGI.Diagnostics"),0,TEXT("Collect live telemetry"),ECVF_RenderThreadSafe);
#define LF_STAT(Name,Type) TAutoConsoleVariable<Type> LF##Name(TEXT("r.LumaFluxGI.Stats." #Name),Type(-1),TEXT("Live telemetry"),ECVF_ReadOnly)
LF_STAT(GPUms,float);
LF_STAT(GIms,float);
LF_STAT(GIPartialMs,float);
LF_STAT(CPUus,float);
LF_STAT(Tracked,int32);
LF_STAT(Changed,int32);
LF_STAT(Regions,int32);
LF_STAT(Probes,int32);
LF_STAT(Reused,int32);
LF_STAT(Rays,int32);
LF_STAT(SampleFrame,int32);
LF_STAT(ViewFrame,int32);
LF_STAT(EditorFlags,int32);
LF_STAT(GuardCm,int32);
#undef LF_STAT

void ApplyProfile(int32 Index)
{
    static int32 Last=INDEX_NONE;
    if (Last==Index) return;
    Last=Index;
    static const TCHAR* Names[]={
        TEXT("r.Lumen.ScreenProbeGather.DownsampleFactor"),TEXT("r.Lumen.ScreenProbeGather.IntegrateDownsampleFactor"),
        TEXT("r.Lumen.ScreenProbeGather.ShortRangeAO.DownsampleFactor"),TEXT("r.Lumen.ScreenProbeGather.RadianceCache.ProbeResolution"),
        TEXT("r.Lumen.ScreenProbeGather.RadianceCache.NumProbesToTraceBudget"),TEXT("r.Lumen.ScreenProbeGather.RadianceCache.GridResolution"),
        TEXT("r.LumenScene.DirectLighting.UpdateFactor"),TEXT("r.LumenScene.Radiosity.UpdateFactor"),
        TEXT("r.Lumen.ScreenProbeGather.SpatialFilterNumPasses")};
    static constexpr int32 Values[][9]={{16,1,1,32,150,48,32,64,3},{24,2,2,16,64,32,128,256,2},
        {20,2,2,16,64,32,128,256,2},{32,2,2,16,48,32,128,256,1}};
    for (int32 I=0; I<UE_ARRAY_COUNT(Names); ++I)
        if (auto* Var=IConsoleManager::Get().FindConsoleVariable(Names[I]))
            if (Var->GetInt()!=Values[Index][I]) Var->Set(Values[Index][I],ECVF_SetByConsole);
    UE_LOG(LogTemp,Display,TEXT("LF PROFILE %d"),Index);
}
TAutoConsoleVariable<int32> Protection(TEXT("r.LumaFluxGI.WorldProtection"),1,
    TEXT("World GI: 0 no protection, 1 local cells, 2 global on change."));

struct FSample
{
    // Cold data for changed or explicitly polled components.
    bool Visible=false, Global=false, CastsShadow=false, PointCandela=false;
    FColor Color=FColor::White;
    float Power=0, Indirect=0;
    FQuat Rotation=FQuat::Identity;
    FVector Center=FVector::ZeroVector;
    FVector Extent=FVector::ZeroVector;

    bool Same(const FSample& B) const
    {
        if (Visible!=B.Visible) return false;
        if (!Visible) return true;
        return Global==B.Global && PointCandela==B.PointCandela && Center.Equals(B.Center,0.01) && Extent.Equals(B.Extent,0.01)
            && Rotation.Equals(B.Rotation,1.e-6) && Color==B.Color && Power==B.Power
            && Indirect==B.Indirect && CastsShadow==B.CastsShadow;
    }
};

FSample Sample(USceneComponent& Component)
{
    FSample S;
    if (!Component.IsRegistered() || !Component.IsVisible() || Component.bHiddenInGame) return S;
    const auto* Actor=Component.GetOwner();
    if (Actor && Actor->IsHidden()) return S;
    S.Visible=true;
    S.Rotation=Component.GetComponentQuat();
    if (auto* Light=Cast<ULightComponent>(&Component))
    {
        S.Visible=Light->bAffectsWorld && Light->Intensity>0.f;
        S.Color=Light->LightColor;
        S.Power=Light->Intensity;
        S.Indirect=Light->IndirectLightingIntensity;
        S.CastsShadow=Light->CastShadows;
        if (auto* Local=Cast<ULocalLightComponent>(Light))
        {
            S.Center=Local->GetComponentLocation();
            S.Extent=FVector(Local->AttenuationRadius);
            // 锥角与灯面尺寸变化也会改变受光区域，即使位置未变。
            if (auto* Spot=Cast<USpotLightComponent>(Local))
                S.Extent=FVector(Local->AttenuationRadius,Spot->InnerConeAngle,Spot->OuterConeAngle);
            else if (auto* Rect=Cast<URectLightComponent>(Local))
                S.Extent=FVector(Local->AttenuationRadius,Rect->SourceWidth,Rect->SourceHeight);
            else if (auto* Point=Cast<UPointLightComponent>(Local))
            {
                S.Extent=FVector(Local->AttenuationRadius,Point->SourceRadius,Point->SourceLength);
                S.PointCandela=Point->bUseInverseSquaredFalloff && Point->IntensityUnits==ELightUnits::Candelas;
            }
        }
        else S.Global=true;
    }
    else
    {
        auto& Mesh=*CastChecked<UMeshComponent>(&Component);
        S.Center=Mesh.Bounds.Origin;
        S.Extent=Mesh.Bounds.BoxExtent;
        S.CastsShadow=Mesh.CastShadow;
    }
    return S;
}

struct FChanges
{
    TArray<FSphere> Bounds;
    TArray<FSphere> Fine;
    TArray<FBox2D> Boxes;
    FSphere Sphere=FSphere(FVector::ZeroVector,0.);
    bool Global=false;
    bool MeshMotion=false;
    bool OnlyGradualLights=true;
    bool ShadowTravel=false;
    double NearLightCm=0.;
    // Sum of angular areas of moving shadow casters. Overlap intentionally
    // counts twice. A receiver can be occluded by several layers of motion.
    double MovingSolidAngle=0.;
    // 只用于局部历史的优先失效。光源强度、UE 的实际衰减半径和追踪方向保持不变。
    void TrackFine(const FSample& A,const FSample& B,bool Light)
    {
        if (Global || A.Global || B.Global) return;
        const double Travel=FVector::Distance(A.Center,B.Center);
        // 只允许连续的小幅点光变化进入短历史。新增、开关、换色、变投影或瞬移
        // 都保留原有整球失效。近灯区按强度变化和位移对照度的影响估计。
        if (Light && A.Visible && B.Visible && A.PointCandela && B.PointCandela &&
            // 投影灯位移单独标记；仅对慢变灯的几何稳定远端允许一帧历史。
            (!A.CastsShadow || Travel < A.Extent.X*.07) &&
            A.CastsShadow==B.CastsShadow && A.Extent.Equals(B.Extent,0.01) &&
            A.Color==B.Color && A.Indirect==B.Indirect && A.Rotation.Equals(B.Rotation,1.e-6) &&
            Travel < A.Extent.X*.125 && FMath::Abs(A.Power-B.Power)<.25*FMath::Max(A.Power,B.Power))
        {
            ShadowTravel |= A.CastsShadow && Travel>UE_DOUBLE_SMALL_NUMBER;
            const double DeltaLux=A.CastsShadow?6.:8.;
            const double Scale=FMath::Max(1.,double(B.Indirect));
            const double Energy=100.*FMath::Sqrt(Scale*FMath::Abs(A.Power-B.Power)/DeltaLux);
            const double Shift=100.*FMath::Pow(2.*Scale*FMath::Max(A.Power,B.Power)*Travel*.01/DeltaLux,1./3.);
            NearLightCm=FMath::Max(NearLightCm,FMath::Max3(A.Extent.X*.20,Energy,Shift)+Travel+1.);
        }
        else OnlyGradualLights=false;
        double Radius=0.;
        if (Light && A.Visible && B.Visible && A.PointCandela && B.PointCandela &&
            !A.CastsShadow && !B.CastsShadow && A.Extent.Equals(B.Extent,0.01) && A.Color==B.Color &&
            A.Indirect==B.Indirect && A.Rotation.Equals(B.Rotation,1.e-6) &&
            Travel < A.Extent.X*.125 && FMath::Abs(A.Power-B.Power) < .25*FMath::Max(A.Power,B.Power))
        {
            // 近似估计 ΔI/r² 和 2IΔx/r³ 的影响范围。超过阈值的突变仍使用完整半径。
            constexpr double Lux=2.;
            const double Scale=FMath::Max(1.,double(B.Indirect));
            const double Bright=100.*FMath::Sqrt(Scale*FMath::Abs(A.Power-B.Power)/Lux);
            const double Move=100.*FMath::Pow(2.*Scale*FMath::Max(A.Power,B.Power)*Travel*.01/Lux,1./3.);
            Radius=FMath::Min(A.Extent.X,FMath::Max3(A.Extent.X*.20,Bright,Move)+Travel);
        }
        auto Extent=[&](const FSample& S){
            if (Light) return Radius>0. ? Radius : S.Extent.X;
            const double R=S.Extent.Size();
            return R+FMath::Clamp(R*.55,12.,85.);
        };
        if (A.Visible && B.Visible && Travel <= FMath::Min(Extent(A),Extent(B)))
        {
            // 半径加半段位移包住新旧两端，瞬移时保留两个独立区域。
            Fine.Emplace((A.Center+B.Center)*.5,FMath::Max(Extent(A),Extent(B))+.5*Travel);
            return;
        }
        if (A.Visible) Fine.Emplace(A.Center,Extent(A));
        if (B.Visible) Fine.Emplace(B.Center,Extent(B));
    }
    void Add(const FSample& S,bool Light)
    {
        if (!S.Visible || Global) return;
        // 极端密集变化时不丢对象，退回全屏保护。平面格贯穿整个高度。
        if (S.Global || Boxes.Num()>=65536) { Global=true; return; }
        const FVector2D Extent=Light?FVector2D(S.Extent.X,S.Extent.X):FVector2D(S.Extent)+FVector2D(85,85);
        Boxes.Emplace(FVector2D(S.Center)-Extent,FVector2D(S.Center)+Extent);
        const FSphere Bound(S.Center,Light?S.Extent.X:S.Extent.Size()+85.);
        Bounds.Add(Bound);
        if (Boxes.Num()==1) Sphere=Bound;
        else Sphere+=Bound;
    }
};

// 与着色器一致，最外格延伸到无穷远，远处物体不会因越界而漏标。
int32 Cell(double Distance,double Size)
{
    return FMath::FloorToInt(FMath::Clamp(Distance/Size+2.,0.,3.));
}
}

struct FLFWorldChanges::FTracker
{
    TWeakObjectPtr<UWorld> Owner;
    TSet<TWeakObjectPtr<AActor>> Known;
    TArray<TWeakObjectPtr<AActor>> Actors;
    TArray<TWeakObjectPtr<AActor>> Pending;
    struct FRecord
    {
        FDelegateHandle Movement;
        bool Pending=true;
        bool Mesh=false;
        bool Rigid=false;
        uint8 QuietFrames=0;
        // Keep the weak key, notification flags and observed visibility
        // together. Never retain a pointer into a resizable container.
        bool WasVisible=false;
        int32 SampleIndex=INDEX_NONE;
        void Commit(TSparseArray<FSample>& Samples,const FSample& Now)
        {
            Samples[SampleIndex]=Now;
            WasVisible=Now.Visible;
        }
    };
    TSparseArray<FSample> Observations;
    struct FNotifications
    {
        TMap<TWeakObjectPtr<USceneComponent>,FRecord> Samples;
        // Worker notifications cannot safely walk the game-thread TMap.
        // Consume the bit with exchange, so a racing second update is not lost.
        std::atomic<bool> Resample{false};
        void Touch(USceneComponent* Component)
        {
            if (auto* R=Samples.Find(Component)) R->Pending=true;
        }
        void Moved(USceneComponent* Component,EUpdateTransformFlags,ETeleportType)
        {
            if (IsInGameThread()) Touch(Component);
            else Resample.store(true,std::memory_order_release);
        }
        void RenderChanged(UActorComponent& Component)
        {
            if (!IsInGameThread()) { Resample.store(true,std::memory_order_release); return; }
            if (auto* C=Cast<USceneComponent>(&Component)) Touch(C);
        }
    };
    TSharedRef<FNotifications,ESPMode::ThreadSafe> Notifications=MakeShared<FNotifications,ESPMode::ThreadSafe>();
    FDelegateHandle Spawned,LevelAdded,RenderDirty;
    FChanges History[3];
    int32 Cursor=0, Head=0, Frame=0;
    uint64 LastFrame=MAX_uint64;
    int32 Changes=0, Removed=0;
    bool Audit=FParse::Param(FCommandLine::Get(),TEXT("LFWorldAudit"));
    bool FinePlan=false;
    bool PollMeshes=false;
    int32 Sleeping=0;
    // A capture records every observation, but synchronous per-frame console
    // writes must not contend with the game thread or add work in the editor.
    struct FAuditRow
    {
        int32 Frame, Tracked, Changed, Removed;
        uint32 Bits;
        double Us;
        int32 Spatial, Regions;
    };
    TArray<FAuditRow> AuditRows;
    void FlushAudit()
    {
        for (const auto& R:AuditRows)
            UE_LOG(LogTemp,Display,TEXT("LF WORLD frame=%d tracked=%d changed=%d removed=%d bits=%u us=%.2f spatial=%d regions=%d"),
                R.Frame,R.Tracked,R.Changed,R.Removed,R.Bits,R.Us,R.Spatial,R.Regions);
        AuditRows.Reset();
    }

    explicit FTracker(UWorld* World) : Owner(World)
    {
        if (Audit) AuditRows.Reserve(32768);
        FString Plan;
        FParse::Value(FCommandLine::Get(),TEXT("LFSchedule="),Plan);
        FinePlan=Plan.Contains(TEXT("5")) || Plan.Contains(TEXT("6")) || Plan.Contains(TEXT("7"))
            || Plan.Contains(TEXT("8")) || Plan.Contains(TEXT("9"));
        for (TActorIterator<AActor> It(World);It;++It) Pending.Add(*It);
        Spawned=World->AddOnActorSpawnedHandler(FOnActorSpawned::FDelegate::CreateRaw(this,&FTracker::Spawn));
        LevelAdded=FWorldDelegates::LevelAddedToWorld.AddRaw(this,&FTracker::Added);
        RenderDirty=UActorComponent::MarkRenderStateDirtyEvent.AddSP(Notifications,&FNotifications::RenderChanged);
    }

    ~FTracker()
    {
        FlushAudit();
        FWorldDelegates::LevelAddedToWorld.Remove(LevelAdded);
        UActorComponent::MarkRenderStateDirtyEvent.Remove(RenderDirty);
        for (auto& Pair:Notifications->Samples)
            if (Pair.Key.IsValid() && Pair.Value.Movement.IsValid())
                Pair.Key->TransformUpdated.Remove(Pair.Value.Movement);
        if (Owner.IsValid()) Owner->RemoveOnActorSpawnedHandler(Spawned);
    }

    void Spawn(AActor* Actor) { Pending.Add(Actor); }
    void Added(ULevel* Level,UWorld* World)
    {
        if (Level && World==Owner.Get())
            for (AActor* Actor:Level->Actors) if (Actor) Pending.Add(Actor);
    }

    void Discover(UActorComponent* Component)
    {
        auto* C=Cast<USceneComponent>(Component);
        if (!C || !IsValid(C)) return;
        const bool Mesh=C->IsA<UMeshComponent>() && C->Mobility==EComponentMobility::Movable;
        if (!Mesh && !C->IsA<ULocalLightComponent>() && !C->IsA<UDirectionalLightComponent>()) return;
        auto& Record=Notifications->Samples.FindOrAdd(C);
        if (Record.SampleIndex==INDEX_NONE)
            Record.SampleIndex=Observations.Add(FSample{});
        Record.Pending=true; // 分批复查未发出事件的组件变化
        Record.Mesh=Mesh;
        // ISM, skeletal and custom components may change bounds with no
        // transform event. Restrict the dormant path to plain rigid meshes.
        Record.Rigid=Mesh && C->GetClass()==UStaticMeshComponent::StaticClass();
        if (Mesh && !PollMeshes && !Record.Movement.IsValid())
            Record.Movement=C->TransformUpdated.AddSP(Notifications,&FNotifications::Moved);
    }
    void Discover(AActor& Actor)
    {
        for (UActorComponent* Component:Actor.GetComponents()) Discover(Component);
    }

    void Update(bool GPU,const FVector& Eye)
    {
        // 同一世界的分屏相机只采一次变化，各视图分别编码，避免第二个视图提前消耗历史。
        if (LastFrame==GFrameCounter) return;
        LastFrame=GFrameCounter;
        Head=(Head+1)%3;
        FChanges& Dirty=History[Head];
        Dirty.Global=false;
        Dirty.MeshMotion=false;
        Dirty.OnlyGradualLights=true;
        Dirty.ShadowTravel=false;
        Dirty.NearLightCm=0.;
        Dirty.MovingSolidAngle=0.;
        // 变换回调在 TickActors 内同步执行，不在 SetupView 的计时区间。
        // GPU 路径按帧读取 UE 已维护的包围体，避免每次变换进入委托和哈希表。
        // 旧路径恢复订阅，切换时重新采样以免漏掉本帧已发生的移动。
        if (PollMeshes!=GPU)
        {
            PollMeshes=GPU;
            for (auto& Pair:Notifications->Samples)
            {
                auto* Component=Pair.Key.Get();
                auto& Record=Pair.Value;
                if (!Component || !Record.Mesh) continue;
                if (GPU && Record.Movement.IsValid())
                {
                    Component->TransformUpdated.Remove(Record.Movement);
                    Record.Movement.Reset();
                }
                else if (!GPU && !Record.Movement.IsValid())
                    Record.Movement=Component->TransformUpdated.AddSP(Notifications,&FNotifications::Moved);
                Record.Pending=true;
                Record.QuietFrames=0;
            }
        }
        Dirty.Boxes.Reset();
        Dirty.Bounds.Reset();
        Dirty.Fine.Reset();
        // When the prior frame changed, do the ordinary full update once.
        // Never skip observations based on this hint.
        const bool PreviouslyQuiet=(Changes==0 && Removed==0);
        Changes=Removed=0;
        for (auto& Ref:Pending)
            if (AActor* Actor=Ref.Get(); Actor && !Known.Contains(Ref))
            {
                Known.Add(Ref);
                Actors.Add(Actor);
                Discover(*Actor);
            }
        Pending.Reset();
        // 已有 Actor 在运行时新增组件时，分摊复查的成本，避免每帧扫描整个世界。
        // Stage the same actor sequence and all components in bounded
        // game-thread batches. Never cache a raw pointer across ticks.
        int32 Left=FMath::DivideAndRoundUp(Actors.Num(),32);
        while (Left>0 && Actors.Num())
        {
            const TSet<UActorComponent*>* Batch[32];
            int32 ActorsRead=0;
            for (;Left>0 && Actors.Num() && ActorsRead<UE_ARRAY_COUNT(Batch);--Left)
            {
                if (Cursor>=Actors.Num()) Cursor=0;
                if (auto* A=Actors[Cursor].Get())
                {
                    ++Cursor;
                    if (Left==1 && ActorsRead==0)
                    {
                        Discover(*A);
                        continue;
                    }
                    const auto& Owned=A->GetComponents();
#if PLATFORM_CPU_X86_FAMILY || PLATFORM_CPU_ARM_FAMILY
                    FPlatformMisc::PrefetchBlock(&Owned,2*PLATFORM_CACHE_LINE_SIZE);
#endif
                    Batch[ActorsRead++]=&Owned;
                }
                else
                {
                    Known.Remove(Actors[Cursor]);
                    Actors.RemoveAtSwap(Cursor,1,EAllowShrinking::No);
                }
            }
            if (ActorsRead==0) continue;
            UActorComponent* Components[32];
            int32 NumComponents=0;
            auto Flush=[&]()
            {
                for (int32 j=0;j<NumComponents;++j) Discover(Components[j]);
                NumComponents=0;
            };
            for (int32 i=0;i<ActorsRead;++i)
                for (UActorComponent* C:*Batch[i])
                {
#if PLATFORM_CPU_X86_FAMILY || PLATFORM_CPU_ARM_FAMILY
                    if (C) FPlatformMisc::PrefetchBlock(C,2*PLATFORM_CACHE_LINE_SIZE);
#endif
                    Components[NumComponents++]=C;
                    if (NumComponents==UE_ARRAY_COUNT(Components)) Flush();
                }
            Flush();
        }
        const bool Resample=Notifications->Resample.exchange(false,std::memory_order_acquire);
        UWorld* const CurrentWorld=Owner.Get();
        // A completely stationary view still needs a visibility check each frame.
        // Keep references only inside this game-thread pass. Once a component
        // fails validation, the ordinary path must see the original dirty flags.
        if (GPU && !Resample && Sleeping>=64 && Sleeping*2>=Notifications->Samples.Num() && PreviouslyQuiet)
        {
            struct FWatch
            {
                USceneComponent* Component;
                bool Visible;
            };
            // Keep one half in flight while checking the other. Only this tick
            // owns the resolved pointers. Neither half commits any state.
            constexpr int32 Half=32;
            FWatch Watch[Half*2];
            TArray<FRecord*,TInlineAllocator<64>> Confirmed;
            int32 Dormant=0;
            // Pipeline owner lookups behind component cache fills. Keep the
            // second lookahead inside this batch, even for a partial tail.
            const AActor* Owners[UE_ARRAY_COUNT(Watch)];
            auto ResolveOwner=[&](int32 Index)
            {
                const AActor* Actor=Watch[Index].Component->GetOwner();
                Owners[Index]=Actor;
#if PLATFORM_CPU_X86_FAMILY || PLATFORM_CPU_ARM_FAMILY
                if (Actor) FPlatformMisc::Prefetch(&Actor->PrimaryActorTick,sizeof(Actor->PrimaryActorTick));
#endif
            };
            constexpr int32 Lead=16;
            auto ValidateRange=[&](int32 Begin,int32 End)
            {
                for (int32 Index=Begin;Index<End;++Index)
                {
                    USceneComponent* C=Watch[Index].Component;
                    if (!C->IsRegistered() || C->GetWorld()!=CurrentWorld) return false;
                    const AActor* Actor=Owners[Index];
                    if (Watch[Index].Visible)
                    {
                        // Only exact UStaticMeshComponent instances enter Watch.
                        // Use the 5.8.4 USceneComponent visibility predicate on
                        // that sealed type. All subclasses use the virtual path.
                        const FLevelCollection* Levels=C->CachedLevelCollection;
                        if (C->bHiddenInGame || !C->GetVisibleFlag() || (Levels && !Levels->IsVisible()) ||
                            (Actor && Actor->IsHidden())) return false;
                    }
                    else if (C->IsVisible() && !C->bHiddenInGame && (!Actor || !Actor->IsHidden()))
                        return false;
                }
                return true;
            };
            // Full ring: keep the newest half live across the wrap.
            // Tail: drain owner prefetch and check each remaining entry once.
            bool Wrapped=false;
            auto CheckBatch=[&](int32 Count)
            {
                if (Count==UE_ARRAY_COUNT(Watch))
                {
                    Wrapped=true;
                    return ValidateRange(0,Half);
                }
                for (int32 k=FMath::Max(Wrapped ? -Lead : 0,Count-Lead);k<Count;++k)
                    ResolveOwner(k<0 ? k+2*Half : k);
                if (Wrapped && Count<Half && !ValidateRange(Half,2*Half)) return false;
                return ValidateRange(0,Count);
            };
            auto AllUnchanged=[&]()
            {
                int32 Count=0;
                for (auto& Pair:Notifications->Samples)
                {
                    auto& R=Pair.Value;
                    // Non-rigid components always need a full sample. One unchanged
                    // such component must not discard all other visibility checks.
                    const bool Poll=!R.Rigid || !R.Movement.IsValid();
                    if (R.Mesh && R.Rigid && Poll) return false;
                    auto* C=Pair.Key.Get();
                    if (!C) return false;
                    if (!R.Mesh || R.Pending || Poll)
                    {
                        // Always sample light properties and periodic rediscovery,
                        // including changes without a transform notification.
                        if (!C->IsRegistered() || C->GetWorld()!=CurrentWorld || !Observations[R.SampleIndex].Same(Sample(*C)))
                            return false;
                        if (R.Pending) Confirmed.Add(&R);
                        continue;
                    }
#if PLATFORM_CPU_X86_FAMILY || PLATFORM_CPU_ARM_FAMILY
                    // Request the cache lines near owner/world, component flags and
                    // visibility. These are hints only. Predicates use the UE
                    // accessors and never decode private fields by offset.
                    FPlatformMisc::Prefetch(&C->CreationMethod);
                    FPlatformMisc::Prefetch(C,STRUCT_OFFSET(UActorComponent,CreationMethod)-2*sizeof(void*));
                    FPlatformMisc::Prefetch(&C->ComponentTags,3*sizeof(C->ComponentTags)+3*sizeof(int32));
                    FPlatformMisc::Prefetch(&C->CachedLevelCollection);
                    FPlatformMisc::Prefetch(&C->ComponentVelocity,sizeof(C->ComponentVelocity));
#endif
                    Watch[Count++]={C,R.WasVisible};
                    if (Count>Lead) ResolveOwner(Count-Lead-1);
                    else if (Wrapped) ResolveOwner(2*Half+Count-Lead-1);
                    if (Wrapped && Count==Half && !ValidateRange(Half,2*Half)) return false;
                    ++Dormant;
                    if (Count==UE_ARRAY_COUNT(Watch))
                    {
                        if (!CheckBatch(Count)) return false;
                        Count=0;
                    }
                }
                return CheckBatch(Count);
            };
            if (AllUnchanged())
            {
                for (FRecord* R:Confirmed) R->Pending=false;
                Sleeping=Dormant;
                ++Frame;
                return;
            }
        }
        Sleeping=0;
        for (auto It=Notifications->Samples.CreateIterator();It;++It)
        {
            USceneComponent* C=It.Key().Get();
            auto& Record=It.Value();
            // 网格由变换与渲染状态事件唤醒。灯光强度可以直接改变，每帧读取。
            if (!Record.Pending && !Resample && Record.Movement.IsValid() && C && C->IsRegistered())
            {
                // Even without a render-state notification, catch an owner
                // being hidden or an object leaving the world immediately.
                AActor* Actor=C->GetOwner();
                if (C->GetWorld()==CurrentWorld && Record.WasVisible==
                    bool(C->IsVisible() && !C->bHiddenInGame && (!Actor || !Actor->IsHidden())))
                {
                    ++Sleeping;
                    continue;
                }
            }
            Record.Pending=false;
            const FSample& Old=Observations[Record.SampleIndex];
            if (!C || C->GetWorld()!=CurrentWorld)
            {
                Dirty.Add(Old,!Record.Mesh);
                if (GPU && Record.Mesh) Dirty.Global=true;
                if (FinePlan) Dirty.TrackFine(Old,FSample{},!Record.Mesh);
                if (C && Record.Movement.IsValid()) C->TransformUpdated.Remove(Record.Movement);
                Observations.RemoveAt(Record.SampleIndex);
                It.RemoveCurrent();
                ++Removed;
                continue;
            }
            const FSample Now=Sample(*C);
            if (Old.Same(Now))
            {
                if (GPU && Record.Rigid && !Record.Movement.IsValid() && ++Record.QuietFrames>=8)
                    Record.Movement=C->TransformUpdated.AddSP(Notifications,&FNotifications::Moved);
                continue;
            }
            Record.QuietFrames=0;
            if (GPU && Record.Movement.IsValid())
            {
                C->TransformUpdated.Remove(Record.Movement);
                Record.Movement.Reset();
            }
            if (Frame)
            {
                // CPU 仅负责唤醒和计数。运动包络与空间位图由 GPU Scene 构造。
                // 注册、隐藏、投影状态变化保留旧位置并使历史失效。
                if (GPU && Record.Mesh)
                {
                    Dirty.MeshMotion=true;
                    if (Old.Visible && Now.Visible && Old.CastsShadow==Now.CastsShadow)
                    {
                        if (Now.CastsShadow)
                        {
                            // pi*r^2/d^2, bounded for a camera inside the sphere.
                            // This estimates pressure, not a visibility fraction.
                            const double R2=Now.Extent.SizeSquared();
                            const double D2=(Now.Center-Eye).SizeSquared();
                            Dirty.MovingSolidAngle+=UE_DOUBLE_PI*R2/FMath::Max3(R2,D2,UE_DOUBLE_SMALL_NUMBER);
                        }
                        Record.Commit(Observations,Now);
                        ++Changes;
                        continue;
                    }
                    if (Old.Visible) Dirty.Global=true;
                }
                const bool Light=C->IsA<ULightComponent>();
                Dirty.Add(Old,Light);
                Dirty.Add(Now,Light);
                if (FinePlan) Dirty.TrackFine(Old,Now,Light);
                ++Changes;
            }
            Record.Commit(Observations,Now);
        }
        ++Frame;
    }

    // 密集变化先按三维格合并成保守球，限制 GPU 链表长度，稀疏时保留原始边界。
    int32 Upload(FSceneViewFamily& Family,const FVector& Eye,bool Draw,bool Bind,bool UseFine,bool GPU) const
    {
        auto Areas=[&](const FChanges& D)->const TArray<FSphere>& {return UseFine?D.Fine:D.Bounds;};
        int32 Count=0;
        for (const auto& D:History) Count+=Areas(D).Num();
        if (!Count && !GPU) return 0;
        FLFViewData::FEntry Scratch;
        auto& Entry=Bind?Family.GetOrCreateExtentionData<FLFViewData>()->Views.AddDefaulted_GetRef():Scratch;
        Entry.Eye=Eye;
        auto& Buffer=Entry.Spheres;
        if (!Count) { Buffer.Emplace(0.f,0.f,0.f,0.f); return 1; }
        Buffer.Reserve(FMath::Min(Count,4096));
        auto Emit=[&](const FSphere& S)
        {
            const FVector P=S.Center-Eye;
            Buffer.Emplace(float(P.X),float(P.Y),float(P.Z),float(S.W+1.0));
            if (Draw && Buffer.Num()<=128)
                DrawDebugSphere(Owner.Get(),S.Center,S.W,12,FColor(244,161,44),false,0.f,0,1.25f);
        };
        if (Count<=256)
        {
            for (const auto& D:History) for (const auto& S:Areas(D)) Emit(S);
        }
        else
        {
            TMap<FIntVector,FSphere> Cells;
            Cells.Reserve(FMath::Min(Count,4096));
            const double Pitch=UseFine?96.:256.;
            for (const auto& D:History) for (const auto& S:Areas(D))
            {
                if (S.W>384.) { Emit(S); continue; }
                const FIntVector Key(FMath::FloorToInt(S.Center.X/Pitch),FMath::FloorToInt(S.Center.Y/Pitch),FMath::FloorToInt(S.Center.Z/Pitch));
                if (FSphere* Cell=Cells.Find(Key)) *Cell+=S;
                else Cells.Add(Key,S);
            }
            for (const auto& Pair:Cells) Emit(Pair.Value);
        }
        return Buffer.Num();
    }

    uint32 Encode(const FVector& Camera,int32 Policy) const
    {
        if (!Policy) return 0;
        const FVector2D Eye(Camera);
        FSphere Combined(FVector::ZeroVector,0.);
        for (const auto& Dirty:History)
        {
            if (Dirty.Global || (Policy==2 && Dirty.Boxes.Num())) return 0x10000u;
            if (!Dirty.Boxes.Num()) continue;
            if (Combined.W==0.) Combined=Dirty.Sphere;
            else Combined+=Dirty.Sphere;
        }
        if (Combined.W==0.) return 0;
        // 集中的区域用三维球，按量化后的实际球心扩张半径，防止漏掉边界。
        const FVector D=Combined.Center-Camera;
        if (D.GetAbsMax()<2048.)
        {
            const int32 X=FMath::Clamp(FMath::RoundToInt(D.X/64.),-16,15);
            const int32 Y=FMath::Clamp(FMath::RoundToInt(D.Y/64.),-16,15);
            const int32 Z=FMath::Clamp(FMath::RoundToInt(D.Z/64.),-4,3);
            const double Bound=Combined.W+(D-FVector(X,Y,Z)*64.).Size()+1.;
            // 半径编码前四档 64 cm 一步，后四档 128 cm 一步，减少中等范围误触发整列刷新。
            if (Bound<=768.)
            {
                const uint32 Code=Bound<=256.?FMath::CeilToInt(Bound/64.):4+FMath::CeilToInt((Bound-256.)/128.);
                return 0x80080000u | (X+16) | ((Y+16)<<5) | ((Z+4)<<10) | ((Code-1)<<13);
            }
        }
        const double Size=640.;
        uint32 Mask=0;
        for (const auto& Dirty:History)
            for (const auto& Box:Dirty.Boxes)
            {
                const FVector2D Lo=Box.Min-Eye-FVector2D(1,1), Hi=Box.Max-Eye+FVector2D(1,1);
                const uint32 Left=Cell(Lo.X,Size), Right=Cell(Hi.X,Size);
                const uint32 Row=((2u<<Right)-1u) & ~((1u<<Left)-1u);
                for (int32 Y=Cell(Lo.Y,Size);Y<=Cell(Hi.Y,Size);++Y) Mask|=Row<<(4*Y);
                if (Mask==0xffffu) return 0x10000u;
            }
        return Mask ? Mask | 0x80000u : 0u;
    }
};

FLFWorldChanges::FLFWorldChanges(const FAutoRegister& Register):FSceneViewExtensionBase(Register)
{
    LFMetrics::Start();
    if (FParse::Param(FCommandLine::Get(),TEXT("LFPanel")))
        Diagnostics->Set(1,ECVF_SetByCode);
    if (IsMatchedEditor())
    {
        if (auto* RouteVar=IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumaFlux.PairedPath")))
            RouteVar->Set(9,ECVF_SetByCode);
    }
    Cleanup=FWorldDelegates::OnWorldCleanup.AddLambda([this](UWorld* World,bool,bool)
    {
        Worlds.Remove(World);
    });
}
FLFWorldChanges::~FLFWorldChanges()
{
    LFMetrics::Stop();
    FWorldDelegates::OnWorldCleanup.Remove(Cleanup);
}

void FLFWorldChanges::SetupView(FSceneViewFamily& Family,FSceneView& View)
{
    UWorld* World=Family.Scene?Family.Scene->GetWorld():nullptr;
    static const bool Panel=FParse::Param(FCommandLine::Get(),TEXT("LFPanel"));
    if (!World || (!World->IsGameWorld() && !(Panel && World->WorldType==EWorldType::Editor)) || View.bIsSceneCapture || View.bIsReflectionCapture ||
        View.bIsPlanarReflection || !View.IsPerspectiveProjection()) return;
    const int32 Quality=FMath::Clamp(Profile.GetValueOnGameThread(),0,3);
    // 编辑器继承视口预算，不写入任何 Lumen 质量变量。
    const bool EditorView=Panel && IsMatchedEditor() && World->WorldType==EWorldType::Editor;
    if (Panel && !IsMatchedEditor()) ApplyProfile(Quality);
    auto& Entry=Worlds.FindOrAdd(World);
    if (!Entry)
    {
        Entry=MakeUnique<FTracker>(World);
        for (auto It=Worlds.CreateIterator();It;++It) if (!It.Key().IsValid()) It.RemoveCurrent();
    }
    auto& Tracker=*Entry;
    const double Start=FPlatformTime::Seconds();
    const bool NewFrame=Tracker.LastFrame!=GFrameCounter;
    auto& PP=View.FinalPostProcessSettings;
    const FVector Eye(View.ViewMatrices.GetViewOrigin());
    static const int32 StressMatched=[](){
        if (!FParse::Param(FCommandLine::Get(),TEXT("LFStress"))) return 0;
        int32 M=0;
        FParse::Value(FCommandLine::Get(),TEXT("LFMatched="),M);
        return M;
    }();
    const int32 Matched=EditorView ? 2 : StressMatched;
    static const bool NativeGrid=FParse::Param(FCommandLine::Get(),TEXT("LFRDGQueue")) &&
        IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumaFlux.ScreenQueue"))!=nullptr;
    static const auto* Path=IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumaFlux.PairedPath"));
    const int32 Route=Tracker.FinePlan && Path ? Path->GetInt() : 0;
    static const auto* QueueVar=IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumaFlux.ScreenQueue"));
    const bool Enabled=EditorView ? EditorEnabled.GetValueOnGameThread()==1 && NativeGrid && Route==9 : Quality!=0;
    const int32 Policy=Enabled && Matched!=1 ? Protection.GetValueOnGameThread():0;
    const bool GPU=Route>=8 && NativeGrid && Policy==1 && View.State && Family.Views.Num()<=1;
    Tracker.Update(GPU,Eye);
    const bool TrackGPU=GPU && (Tracker.History[0].MeshMotion || Tracker.History[1].MeshMotion || Tracker.History[2].MeshMotion);
    const bool Global=Tracker.History[0].Global || Tracker.History[1].Global || Tracker.History[2].Global;
    const bool Spatial=NativeGrid && Policy==1 && !Global;
    const bool Draw=ShowDirty.GetValueOnGameThread()!=0 && (!EditorView || Enabled);
    const int32 Regions=Spatial || Draw ? Tracker.Upload(Family,Eye,Draw,Spatial,Route>=5 && Spatial,TrackGPU && Spatial) : 0;
    // 空间网格启用时低 16 位不承载旧的平面掩码。位 1 标记采用组内连续的距离场射线队列。
    const uint32 Bits=Spatial ? (Regions ? (0x80000u | (Route>=7?2u:0u) | (TrackGPU?4u:0u) |
        (Route==9?8u:0u)) : 0u) : Tracker.Encode(Eye,Policy);
    // 专用启动入口独占视图 UserFlags，避免污染相机资产和其他实验。
    uint32 Features=0x6ea60000u;
    // 1 只用调度，2 增加历史复用和局部失效，3 再启用方向和缓存调度，4 使用完整策略。
    // 关闭几何删点和额外滤波早退。第 28 位只在关闭几何删点时表示保留全部射线。
    if (Matched>=1 && Matched<=3) Features &= ~0x0c000000u;
    if (Matched==1 || Matched==2) Features=(Features & ~0x00300000u) | 0x10000000u;
    if (Matched==1) Features &= ~0x00c20000u;
    // 仅空间模式使用空闲位 4..11，向上量化三帧中最大的近灯保护半径。
    // 超量或本帧包含其他类型的 CPU 变化，零值让着色器退回严格失效。
    static const bool ShortHistory=FParse::Param(FCommandLine::Get(),TEXT("LFProbeReuse"));
    // Only a shader which tests the swept-shadow flag may use moving light history.
    static const bool SweptShadowGuard=FParse::Param(FCommandLine::Get(),TEXT("LFSweptShadowGuard"));
    uint32 Guard=0;
    const bool AllowHistory=!EditorView || (ProbeReuse.GetValueOnGameThread()==1 && QueueVar &&
        QueueVar->GetInt()==1 && GPU);
    if (ShortHistory && AllowHistory && Spatial && Route==9 && Regions>0 && Regions<=32 && Matched==2)
    {
        double Near=0.;
        bool Eligible=true;
        bool HasShadowTravel=false;
        for (const auto& D:Tracker.History)
        {
            Eligible &= D.OnlyGradualLights;
            HasShadowTravel |= D.ShadowTravel;
            Near=FMath::Max(Near,D.NearLightCm);
        }
        if (Eligible && (!HasShadowTravel || SweptShadowGuard) && Near>0. && Near<=1020.)
        {
            Guard=uint32(FMath::CeilToInt(Near/4.))<<4u;
            if (HasShadowTravel) Guard |= 0x1000u;
        }
    }
    // Only the spatial route owns bit 13. Avoid stale shadowing when the
    // motion load exceeds a view's solid angle. Preserve the three-frame
    // invalidation window through a stop or a sudden change in velocity.
    if (AllowHistory && Spatial && TrackGPU && Route==9 && Matched==2)
    {
        const FMatrix& P=View.ViewMatrices.GetViewToClip();
        const double Projected=FMath::Abs(P.M[0][0]*P.M[1][1]);
        const double Pressure=FMath::Max3(Tracker.History[0].MovingSolidAngle,
            Tracker.History[1].MovingSolidAngle,Tracker.History[2].MovingSolidAngle);
        if (Pressure*Projected>=4.) Guard|=0x2000u;
    }
    PP.UserFlags=Enabled?int32(Features|Bits|Guard):0;
    // Read-only private telemetry. These values are sampled directly by the
    // panel. They have no global console sinks and must not wake those sinks.
    constexpr EConsoleVariableFlags StatsFlags=EConsoleVariableFlags(ECVF_SetByCode | ECVF_Set_NoSinkCall_Unsafe);
    if (EditorView)
    {
        const int32 RadiusCm=int32((Guard>>4u)&255u)*4;
        if (LFEditorFlags.GetValueOnGameThread()!=PP.UserFlags) LFEditorFlags->Set(PP.UserFlags,StatsFlags);
        if (LFGuardCm.GetValueOnGameThread()!=RadiusCm) LFGuardCm->Set(RadiusCm,StatsFlags);
    }
    if (Matched && NewFrame && Tracker.Frame==1)
        UE_LOG(LogTemp,Display,TEXT("LF MATCHED mode=%d features=%08x grid=%d"),Matched,Features,int32(NativeGrid));
    if (Diagnostics.GetValueOnGameThread() && NewFrame)
    {
        LFViewFrame->Set(int32(GFrameCounter&0x7fffffff),StatsFlags);
        LFCPUus->Set(float((FPlatformTime::Seconds()-Start)*1.e6),StatsFlags);
        LFTracked->Set(Tracker.Notifications->Samples.Num(),StatsFlags);
        LFChanged->Set(Tracker.Changes+Tracker.Removed,StatsFlags);
        LFRegions->Set(Regions,StatsFlags);
        LFGPUms->Set(float(FPlatformTime::ToMilliseconds(RHIGetGPUFrameCycles())),StatsFlags);
        if (!Enabled || int32(GFrameCounter&0x7fffffff)-LFSampleFrame.GetValueOnGameThread()>120)
        {
            LFProbes->Set(-1,StatsFlags);
            LFReused->Set(-1,StatsFlags);
            LFRays->Set(-1,StatsFlags);
        }
    }
    if (Tracker.Audit && NewFrame)
    {
        const double Us=(FPlatformTime::Seconds()-Start)*1.e6;
        Tracker.AuditRows.Add(FTracker::FAuditRow{Tracker.Frame,Tracker.Notifications->Samples.Num(),
            Tracker.Changes,Tracker.Removed,Bits,Us,int32(Spatial),Regions});
        if (Tracker.AuditRows.Num()>=32768) Tracker.FlushAudit();
    }
}
