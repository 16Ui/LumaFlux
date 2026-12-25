#include "LFMetrics.h"

#include "CoreMinimal.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Parse.h"
#include "RHIDefinitions.h"

#if STATS && HAS_GPU_STATS
#include "Stats/StatsData.h"
#include "Stats/StatsSystem.h"
#include "Tasks/Pipe.h"

// UE 5.8 exports this from Core (see StatsCommand.cpp). Only read History
// on the same pipe that owns FStatsThreadState::AddToHistoryAndEmpty.
extern CORE_API UE::Tasks::FPipe GStatsPipe;
#endif

namespace LFMetrics
{
namespace
{
    bool IsAudit()
    {
        static const bool bAudit = FParse::Param(FCommandLine::Get(), TEXT("LFPanelAudit"));
        return bAudit;
    }
}

#if STATS && HAS_GPU_STATS
namespace
{
    constexpr const TCHAR* Markers[] = {
        TEXT("UpdateLumenSceneBuffers"),
        TEXT("LumenSceneUpdate"),
        TEXT("LumenSceneLighting"),
        TEXT("LumenScreenProbeGather")
    };
    constexpr int32 Count = UE_ARRAY_COUNT(Markers);
    constexpr uint32 All = (1u << Count) - 1u;
    constexpr double MaxAgeSeconds = 1.0;

    struct FSample
    {
        int64 Frame = -1;
        double Ms[Count] = {};
        uint32 Graphics = 0;
        uint32 Compute = 0;

        uint32 Mask() const { return Graphics | Compute; }
        // 只有 SceneUpdate 缺失时才允许显示三项小计。禁止把丢失的更新当作 0。
        bool OnlyUpdateMissing() const { return Mask() == (All & ~(1u << 1)); }
        float Observed() const
        {
            double Sum = 0.0;
            for (double Value : Ms)
            {
                Sum += Value;
            }
            return (Mask() == All || OnlyUpdateMissing()) && FMath::IsFinite(Sum) && Sum > 0.0 && Sum <= TNumericLimits<float>::Max()
                ? static_cast<float>(Sum) : -1.0f;
        }
    };

    struct FQuery
    {
        int64 Through = -1;
        double SampleTime = 0.0;
        int32 Packets = 0;
        int32 Counters = 0;
        FSample Sample;
    };

    // Like StatsRender2, decode the short FName. Busy has number 0, whereas
    // Wait and Idle have numbered suffixes and cannot match these exact keys.
    int32 FindSlot(const FStatNameAndInfo& Info, bool bAudit)
    {
        static TMap<FName, int32> Slots;
        const FName Raw = Info.GetRawName();
        if (const int32* Cached = Slots.Find(Raw))
        {
            return *Cached;
        }

        static const auto Names = []
        {
            TMap<FName, int32> Result;
            for (int32 I = 0; I < Count; ++I)
            {
                Result.Add(FName(*FString::Printf(TEXT("STAT_GPU0_Graphics0_%s"), Markers[I])), I);
                Result.Add(FName(*FString::Printf(TEXT("STAT_GPU0_Compute0_%s"), Markers[I])), I + Count);
            }
            return Result;
        }();
        const FName Short = Info.GetShortName();
        const int32* Slot = Names.Find(Short);
        if (Slots.Num() < 4096)
        {
            Slots.Add(Raw, Slot ? *Slot : INDEX_NONE);
            if (bAudit && Short.GetNumber() == 0 && Short.ToString().Contains(TEXT("Lumen")))
            {
                UE_LOG(LogTemp, Display, TEXT("LF METRICS name=%s slot=%d"), *Short.ToString(), Slot ? *Slot : -1);
            }
        }
        return Slot ? *Slot : INDEX_NONE;
    }

    FSample ReadPacket(const FStatPacket& Packet, FQuery& Query, bool bAudit)
    {
        FSample Sample;
        Sample.Frame = Packet.Frame;
        ++Query.Packets;
        for (const FStatMessage& Message : Packet.StatMessages)
        {
            const FStatNameAndInfo& Info = Message.NameAndInfo;
            if (Info.GetField<EStatOperation>() != EStatOperation::Set ||
                Info.GetField<EStatDataType>() != EStatDataType::ST_double)
            {
                continue;
            }
            ++Query.Counters;
            const int32 Slot = FindSlot(Info, bAudit);
            if (Slot == INDEX_NONE)
            {
                continue;
            }

            const double Value = Message.GetValue_double();
            const int32 Index = Slot % Count;
            uint32& Seen = Slot < Count ? Sample.Graphics : Sample.Compute;
            const uint32 Bit = 1u << Index;
            if ((Seen & Bit) || !FMath::IsFinite(Value) || Value < 0.0)
            {
                return {};
            }
            Seen |= Bit;
            Sample.Ms[Index] += Value;
        }
        return Sample;
    }

    FQuery QueryGPU(int64 First, bool bAudit)
    {
        // EOP packets are flushed even when CPU cycle stats are disabled. The
        // regular NewFrameDelegate requires a good CPU frame as well. Inspect
        // only finished EOP frames, without globally enabling CPU collection.
        const FStatsThreadState& State = FStatsThreadState::GetLocalState();
        FQuery Query;
        Query.Through = State.CurrentEndOfPipeFrame - 1;
        First = FMath::Max(First, Query.Through - 15);
        for (int64 Frame = Query.Through; Frame >= First; --Frame)
        {
            const FStatPacketArray* History = State.History.Find(Frame);
            if (!History)
            {
                continue;
            }
            // The editor can submit multiple packets and UI-only frames.
            // GPUProfiler flushes both queues together. Never stitch packets.
            for (int32 I = History->Packets.Num() - 1; I >= 0; --I)
            {
                const FStatPacket& Packet = *History->Packets[I];
                if (Packet.ThreadType != EThreadType::EndOfPipe)
                {
                    continue;
                }
                const FSample Candidate = ReadPacket(Packet, Query, bAudit);
                if (Candidate.Observed() >= 0.0f)
                {
                    Query.Sample = Candidate;
                    Query.SampleTime = FPlatformTime::Seconds();
                    return Query;
                }
                if (!Query.Sample.Mask() && Candidate.Mask())
                {
                    Query.Sample = Candidate; // Partial data for audit only.
                }
            }
        }
        return Query;
    }

    // Game-thread state. At most one asynchronous history query is outstanding.
    FDelegateHandle DiagnosticsHandle;
    FDelegateHandle EndFrameHandle;
    IConsoleVariable* Output = nullptr;
    IConsoleVariable* PartialOutput = nullptr;
    UE::Tasks::TTask<FQuery> Pending;
    int64 NextFrame = 0;
    FSample Latest;
    double LatestTime = 0.0;

    struct FAudit
    {
        double NextLog = 0.0;
        bool bWasValid = false;
        int32 Packets = 0;
        int32 Counters = 0;
        int32 Complete = 0;
        FSample Partial;

        void Record(const FQuery& Query, float Value)
        {
            Packets += Query.Packets;
            Counters += Query.Counters;
            if (Query.SampleTime > 0.0 && Query.Sample.Mask()==All)
            {
                ++Complete;
            }
            else if (Query.Sample.Mask())
            {
                Partial = Query.Sample;
            }

            const bool bValid = Value >= 0.0f;
            const double Now = FPlatformTime::Seconds();
            if (Now < NextLog && bValid == bWasValid)
            {
                return;
            }
            const FSample& Sample = bValid ? Latest : Partial;
            UE_LOG(LogTemp, Display, TEXT("LF METRICS gt=%d eop=%lld packets=%d doubles=%d complete=%d frame=%lld gfx=0x%X compute=0x%X buffers=%.4f update=%.4f lighting=%.4f gather=%.4f GIms=%.4f"),
                UE::Stats::FStats::GameThreadStatsFrame.Load(), Query.Through, Packets, Counters, Complete,
                Sample.Frame, Sample.Graphics, Sample.Compute, Sample.Ms[0], Sample.Ms[1],
                Sample.Ms[2], Sample.Ms[3], Value);
            *this = {};
            NextLog = Now + 2.0;
            bWasValid = bValid;
        }
    };
    FAudit Audit;

    void Publish(float Value)
    {
        // SetupView can run only on occasional editor redraws, before the GPU
        // result arrives. Also update the panel when a result arrives or expires.
        const float PartialMs = EndFrameHandle.IsValid() && Latest.OnlyUpdateMissing()
            && FPlatformTime::Seconds()-LatestTime <= MaxAgeSeconds ? Latest.Observed() : -1.0f;
        if (PartialOutput && PartialOutput->GetFloat() != PartialMs)
        {
            PartialOutput->Set(PartialMs, EConsoleVariableFlags(ECVF_SetByCode | ECVF_Set_NoSinkCall_Unsafe));
        }
        if (Output && Output->GetFloat() != Value)
        {
            Output->Set(Value, EConsoleVariableFlags(ECVF_SetByCode | ECVF_Set_NoSinkCall_Unsafe));
        }
    }

    void OnEndFrame()
    {
        const bool bAudit = IsAudit();
        if (Pending.IsCompleted())
        {
            if (Pending.IsValid())
            {
                const FQuery& Query = Pending.GetResult();
                NextFrame = FMath::Max(NextFrame, Query.Through + 1);
                if (Query.SampleTime > 0.0 && Query.Sample.Frame > Latest.Frame)
                {
                    Latest = Query.Sample;
                    LatestTime = Query.SampleTime;
                }
                if (bAudit)
                {
                    Audit.Record(Query, ReadGI());
                }
            }
            Pending = GStatsPipe.Launch(UE_SOURCE_LOCATION, [First = NextFrame, bAudit]
            {
                return QueryGPU(First, bAudit);
            });
        }
        Publish(ReadGI());
    }

    void SetCollecting(bool bEnable)
    {
        if (bEnable == EndFrameHandle.IsValid())
        {
            return;
        }
        if (bEnable)
        {
            NextFrame = UE::Stats::FStats::GameThreadStatsFrame.Load();
            PartialOutput = IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumaFluxGI.Stats.GIPartialMs"));
            Output = IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumaFluxGI.Stats.GIms"));
            EndFrameHandle = FCoreDelegates::OnEndFrame.AddStatic(&OnEndFrame);
        }
        else
        {
            FCoreDelegates::OnEndFrame.Remove(EndFrameHandle);
            EndFrameHandle.Reset();
            Pending.Wait(); // Drain only our own query before module unload.
            Pending = {};
            Latest = {};
            LatestTime = 0.0;
            Audit = {};
            Publish(-1.0f);
            Output = nullptr;
            PartialOutput = nullptr;
        }
        if (IsAudit())
        {
            UE_LOG(LogTemp, Display, TEXT("LF METRICS collecting=%d next=%lld output=%d"),
                int32(bEnable), NextFrame, int32(Output != nullptr));
        }
    }

    IConsoleVariable* FindDiagnostics()
    {
        return IConsoleManager::Get().FindConsoleVariable(TEXT("r.LumaFluxGI.Diagnostics"));
    }

    void OnDiagnosticsChanged(IConsoleVariable* Variable)
    {
        SetCollecting(Variable->GetInt() != 0 && FThreadStats::WillEverCollectData()
            && FPlatformProcess::SupportsMultithreading());
    }
}

void Start()
{
    if (!DiagnosticsHandle.IsValid())
    {
        IConsoleVariable* Variable = FindDiagnostics();
        if (IsAudit())
        {
            UE_LOG(LogTemp, Display, TEXT("LF METRICS start diagnostics=%d statsAvailable=%d threaded=%d"),
                Variable ? Variable->GetInt() : -1, int32(FThreadStats::WillEverCollectData()),
                int32(FPlatformProcess::SupportsMultithreading()));
        }
        if (Variable)
        {
            DiagnosticsHandle = Variable->OnChangedDelegate().AddStatic(&OnDiagnosticsChanged);
            OnDiagnosticsChanged(Variable);
        }
    }
}

void Stop()
{
    if (DiagnosticsHandle.IsValid())
    {
        if (IConsoleVariable* Variable = FindDiagnostics())
        {
            Variable->OnChangedDelegate().Remove(DiagnosticsHandle);
        }
        DiagnosticsHandle.Reset();
    }
    SetCollecting(false);
}

float ReadGI()
{
    return EndFrameHandle.IsValid() && FPlatformTime::Seconds() - LatestTime <= MaxAgeSeconds
        && Latest.Mask() == All ? Latest.Observed() : -1.0f;
}
#else
void Start()
{
    if (IsAudit())
    {
        UE_LOG(LogTemp, Display, TEXT("LF METRICS unavailable STATS=%d HAS_GPU_STATS=%d"), int32(STATS), int32(HAS_GPU_STATS));
    }
}
void Stop() {}
float ReadGI() { return -1.0f; }
#endif
}
